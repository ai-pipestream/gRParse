#include "levelzero/graph_runtime.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <stdexcept>
#include <utility>

#include "grparse_inference_model.h"
#include "levelzero/graph_runtime_internal.h"

namespace grparse::levelzero {
// graph_kernels.cl as SPIR-V, generated at build time (cmake/LevelZero.cmake).
extern const unsigned char kGraphKernelsSpirv[];
extern const size_t kGraphKernelsSpirvSize;
extern const unsigned char kGraphKernelsFp16Spirv[];
extern const size_t kGraphKernelsFp16SpirvSize;
}  // namespace grparse::levelzero

namespace grparse::levelzero::graph {
namespace {

// Input shapes whose recorded launches a model keeps.
constexpr size_t kPlans = 32;

}  // namespace

GraphModel::GraphModel(Device& device, const std::filesystem::path& model, GraphOptions options)
    : GraphModel(device, lower_onnx(model), model.string(), options) {}

GraphModel::GraphModel(Device& device, IrGraph graph, const std::string& what, const GraphOptions& options)
    : device_(device), ir_(std::move(graph)), fp16_(options.fp16), reduce_rows_(options.reduce_rows),
      poison_arena_(options.poison_arena), split_sums_(options.split_sums && !options.fp16),
      esize_(options.fp16 ? 2 : 4) {
  if (fp16_ && ir_.integers) {
    throw std::runtime_error(what + ": holds indices as floats, which half cannot: it runs in float");
  }
  last_use_.assign(ir_.values.size(), 0);
  for (size_t index = 0; index < ir_.nodes.size(); ++index) {
    for (int input : ir_.nodes[index].inputs) {
      if (input >= 0) last_use_[size_t(input)] = index;
    }
  }
  for (int output : ir_.outputs) last_use_[size_t(output)] = SIZE_MAX;
  ze_module_handle_t module = fp16_ ? device_.module(kGraphKernelsFp16Spirv, kGraphKernelsFp16SpirvSize, "graph FP16")
                                    : device_.module(kGraphKernelsSpirv, kGraphKernelsSpirvSize, "graph");
  const auto k = [&](const char* name, uint32_t x, uint32_t y) { return device_.kernel(module, name, x, y, 1); };
  kernels_ = std::make_unique<Kernels>(Kernels{
      k("gemm", 256, 1), k("conv_gemm", 256, 1), k("conv_depthwise", 16, 4), k("conv_direct", 16, 4), k("conv_transpose", 16, 4),
      k("pool2d", 16, 4), k("row_mean", 256, 1), k("layer_norm", 256, 1), k("softmax_rows", 256, 1),
      k("binary", 256, 1), k("unary", 256, 1), k("gather_nd", 256, 1), k("copy_blocks", 256, 1),
      k("resize_nearest", 16, 4), k("global_average_pool", 256, 1), k("to_real", 256, 1), k("from_real", 256, 1),
      fp16_ ? k("gemm_xmx", 64, 1) : nullptr, fp16_ ? k("pack_patches", 16, 16) : nullptr,
      fp16_ ? k("pack_tokens", 16, 16) : nullptr, k("gap_partial", 256, 1), k("gap_finish", 256, 1),
      k("scale_merge", 16, 4), k("conv_transpose2_8", 16, 4), k("conv_transpose2_1", 16, 4),
      fp16_ ? k("conv_planes_xmx", 64, 1) : nullptr, fp16_ ? k("shift_copy", 256, 1) : nullptr,
      k("conv_few_terms", 16, 4), k("image_to_real", 256, 1), fp16_ ? nullptr : k("conv_pointwise_16", 16, 1), fp16_ ? nullptr : k("conv_pointwise_32", 16, 1),
      fp16_ ? nullptr : k("conv_pointwise_64", 16, 1),
      k("channel_scale", 16, 16), k("binary_same", 256, 1), k("reduce_rows", 256, 1)});
  more_ = std::make_unique<MoreKernels>(MoreKernels{
      k("grid_sample", 256, 1), k("topk_rows", 256, 1), k("gather_elements", 256, 1), k("row_reduce", 256, 1),
      {}, {}, nullptr, {}, nullptr});
  if (!fp16_) {
    const char* const tiles[3] = {"16", "32", "64"};
    for (int t = 0; t < 3; ++t) {
      more_->conv_planes[t] = k((std::string("conv_planes_") + tiles[t]).c_str(), 16, 1);
      more_->conv_rows2[t] = k((std::string("conv_rows2_") + tiles[t]).c_str(), 16, 1);
      more_->matmul_tokens[t] = k((std::string("matmul_tokens_") + tiles[t]).c_str(), 16, 1);
    }
    more_->conv_segments_sum = k("conv_segments_sum", 16, 1);
    more_->matmul_segments_sum = k("matmul_segments_sum", 256, 1);
  }
  // With room after the last weight: matmul_tokens reads a tile past a row's end.
  weights_ = static_cast<float*>(device_.allocate((std::max<size_t>(ir_.weights.size(), 16) + 64) * sizeof(float)));
  device_.upload(weights_, ir_.weights.data(), ir_.weights.size() * sizeof(float));
  if (fp16_) build_fp16_weights();
  if (fp16_) build_plane_weights();
  if (split_sums_) build_split_weights();
  if (!fp16_ && !split_sums_) build_pointwise_weights();
  auto queue_desc = ze_desc<ze_command_queue_desc_t>(ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC);
  queue_desc.mode = ZE_COMMAND_QUEUE_MODE_ASYNCHRONOUS;
  ze_check(zeCommandQueueCreate(device_.context(), device_.device(), &queue_desc, &queue_), "command queue");
  auto fence_desc = ze_desc<ze_fence_desc_t>(ZE_STRUCTURE_TYPE_FENCE_DESC);
  ze_check(zeFenceCreate(queue_, &fence_desc, &fence_), "fence");
  device_.reclaimers().add(this, [this] { give_back_arena(); });
}

// Everything the model created on the device goes with it: its plans, its
// kernels (the module they came from stays with the device), its weights,
// arena and staging memory.  A process that builds models one after another
// (a session rebuilt after a device failure, a test of many graphs) would
// otherwise fill the device.
GraphModel::~GraphModel() {
  device_.reclaimers().remove(this);
  if (fence_ != nullptr) zeFenceDestroy(fence_);
  drop_plans();
  for (ze_event_handle_t event : profile_events_) zeEventDestroy(event);
  if (profile_pool_ != nullptr) zeEventPoolDestroy(profile_pool_);
  if (queue_ != nullptr) zeCommandQueueDestroy(queue_);
  if (kernels_ != nullptr) {
    // Kernels holds kernel handles and nothing else.
    static_assert(sizeof(Kernels) % sizeof(ze_kernel_handle_t) == 0);
    auto* handles = reinterpret_cast<ze_kernel_handle_t*>(kernels_.get());
    for (size_t i = 0; i < sizeof(Kernels) / sizeof(ze_kernel_handle_t); ++i) {
      if (handles[i] != nullptr) zeKernelDestroy(handles[i]);
    }
  }
  if (more_ != nullptr) {
    // MoreKernels likewise.
    static_assert(sizeof(MoreKernels) % sizeof(ze_kernel_handle_t) == 0);
    auto* handles = reinterpret_cast<ze_kernel_handle_t*>(more_.get());
    for (size_t i = 0; i < sizeof(MoreKernels) / sizeof(ze_kernel_handle_t); ++i) {
      if (handles[i] != nullptr) zeKernelDestroy(handles[i]);
    }
  }
  for (void* memory : {static_cast<void*>(weights_), weights_real_, static_cast<void*>(xmx_), static_cast<void*>(planes_),
                       static_cast<void*>(pointwise_), static_cast<void*>(split_), static_cast<void*>(arena_),
                       static_cast<void*>(io_in_), static_cast<void*>(io_out_)}) {
    if (memory != nullptr) zeMemFree(device_.context(), memory);
  }
}

std::vector<HostTensor> GraphModel::run(const float* input, const std::vector<int64_t>& shape) {
  std::lock_guard lock(mutex_);
  const Plan& plan = plan_for(shape);
  try {
    return execute(plan, input);
  } catch (...) {
    drop_plans();  // nothing recorded before a failed run is trusted again
    throw;
  }
}

std::vector<HostTensor> GraphModel::run_image(const uint8_t* pixels, int count, int height, int width,
                                              const float mean[3], const float norm[3],
                                              std::span<const int> valid_widths) {
  if (!valid_widths.empty() && valid_widths.size() != size_t(count)) {
    throw std::invalid_argument(std::format("{} valid widths for {} images", valid_widths.size(), count));
  }
  for (const int valid : valid_widths) {
    if (valid < 0 || valid > width) {
      throw std::invalid_argument(std::format("a valid width of {} in images {} wide", valid, width));
    }
  }
  std::lock_guard lock(mutex_);
  const ImageScale scale{{mean[0], mean[1], mean[2]}, {norm[0], norm[1], norm[2]}};
  const Plan& plan = plan_for({count, 3, height, width}, scale);
  try {
    return execute(plan, pixels, valid_widths);
  } catch (...) {
    drop_plans();
    throw;
  }
}

std::vector<HostTensor> GraphModel::run_profiled(const float* input, const std::vector<int64_t>& shape,
                                                 std::vector<double>* node_microseconds) {
  std::lock_guard lock(mutex_);
  // A list of its own, never kept: its launches signal timestamp events.
  Plan plan;
  profiling_ = true;
  profile_nodes_.clear();
  std::vector<HostTensor> outputs;
  try {
    record(shape, &plan);
    profiling_ = false;
    outputs = execute(plan, input);
  } catch (...) {
    profiling_ = false;
    if (plan.list != nullptr) zeCommandListDestroy(plan.list);
    throw;
  }
  zeCommandListDestroy(plan.list);
  auto properties = ze_desc<ze_device_properties_t>(ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES);
  ze_check(zeDeviceGetProperties(device_.device(), &properties), "device properties");
  node_microseconds->assign(ir_.nodes.size(), 0.0);
  for (size_t i = 0; i < profile_nodes_.size(); ++i) {
    ze_kernel_timestamp_result_t stamp{};
    ze_check(zeEventQueryKernelTimestamp(profile_events_[i], &stamp), "timestamp");
    (*node_microseconds)[profile_nodes_[i]] +=
        double(stamp.context.kernelEnd - stamp.context.kernelStart) * double(properties.timerResolution) / 1000.0;
    ze_check(zeEventHostReset(profile_events_[i]), "event reset");
  }
  return outputs;
}

GraphModel::Plan& GraphModel::plan_for(const std::vector<int64_t>& shape, const std::optional<ImageScale>& image) {
  for (Plan& plan : plans_) {
    if (plan.shape == shape && plan.image == image) {
      plan.used = ++plan_clock_;
      return plan;
    }
  }
  // Past the bound the least recently used shape gives up its list, which
  // is reset and recorded over.  Recording may drop every kept plan: a
  // buffer that grows moves the addresses they hold.
  Plan plan;
  plan.image = image;
  if (plans_.size() >= kPlans) {
    const auto oldest = std::min_element(plans_.begin(), plans_.end(),
                                         [](const Plan& a, const Plan& b) { return a.used < b.used; });
    plan.list = oldest->list;
    plans_.erase(oldest);
  }
  try {
    record(shape, &plan);
  } catch (...) {
    if (plan.list != nullptr) zeCommandListDestroy(plan.list);
    throw;
  }
  plan.used = ++plan_clock_;
  return plans_.emplace_back(std::move(plan));
}

void GraphModel::drop_plans() {
  for (Plan& plan : plans_) zeCommandListDestroy(plan.list);
  plans_.clear();
}

// The input into its staging buffer, the plan's launches, the outputs out
// of theirs.  The staging buffers are host memory the kernels read and
// write directly, so the one list submitted is the plan's.
std::vector<HostTensor> GraphModel::execute(const Plan& plan, const void* input,
                                            std::span<const int> valid_widths) {
  const auto step = [&](ze_result_t result, const char* what) {
    if (result != ZE_RESULT_SUCCESS) {
      throw InferenceDeviceError(std::format("{}: {} failed ({})", device_.description(), what, ze_name(result)));
    }
  };
  std::memcpy(io_in_, input, numel(plan.shape) * (plan.image ? sizeof(uint8_t) : sizeof(float)));
  if (plan.image) {
    // The valid widths follow the bytes in the staging buffer, which is
    // sized for floats and so three quarters empty on an image call.
    int* valid = reinterpret_cast<int*>(io_in_ + image_widths_at(plan.shape));
    for (size_t i = 0; i < size_t(plan.shape[0]); ++i) {
      valid[i] = valid_widths.empty() ? int(plan.shape[3]) : valid_widths[i];
    }
  }
  ze_command_list_handle_t list = plan.list;
  step(device_.submit(queue_, list, fence_, this), "graph submission");
  step(zeFenceHostSynchronize(fence_, UINT64_MAX), "graph run");
  step(zeFenceReset(fence_), "fence reset");
  std::vector<HostTensor> outputs(plan.output_shapes.size());
  for (size_t i = 0; i < outputs.size(); ++i) {
    outputs[i].shape = plan.output_shapes[i];
    outputs[i].bytes.resize(numel(outputs[i].shape) * sizeof(float));
    std::memcpy(outputs[i].bytes.data(), io_out_ + plan.output_floats[i] * sizeof(float), outputs[i].bytes.size());
  }
  return outputs;
}

// One launch into the list being recorded, with a barrier after it; under
// run_profiled it also signals a timestamp event of its own.
void GraphModel::append_launch(ze_kernel_handle_t kernel, ze_group_count_t groups) {
  ze_event_handle_t signal = nullptr;
  if (profiling_) {
    const size_t at = profile_nodes_.size();
    if (at == profile_events_.size()) {
      if (profile_pool_ == nullptr) {
        auto pool = ze_desc<ze_event_pool_desc_t>(ZE_STRUCTURE_TYPE_EVENT_POOL_DESC);
        pool.flags = ZE_EVENT_POOL_FLAG_KERNEL_TIMESTAMP | ZE_EVENT_POOL_FLAG_HOST_VISIBLE;
        pool.count = 4096;
        ze_device_handle_t device = device_.device();
        ze_check(zeEventPoolCreate(device_.context(), &pool, 1, &device, &profile_pool_), "event pool");
      }
      auto desc = ze_desc<ze_event_desc_t>(ZE_STRUCTURE_TYPE_EVENT_DESC);
      desc.index = uint32_t(at);
      desc.signal = ZE_EVENT_SCOPE_FLAG_HOST;
      ze_event_handle_t event = nullptr;
      ze_check(zeEventCreate(profile_pool_, &desc, &event), "event");
      profile_events_.push_back(event);
    }
    signal = profile_events_[at];
    profile_nodes_.push_back(current_node_);
  }
  ze_check(zeCommandListAppendLaunchKernel(list_, kernel, &groups, signal, 0, nullptr), "graph launch");
  ze_check(zeCommandListAppendBarrier(list_, nullptr, 0, nullptr), "graph barrier");
}

char* GraphModel::address(const Value& v, char* arena) const {
  char* base = arena;
  if (v.in_weights) base = fp16_ ? static_cast<char*>(weights_real_) : reinterpret_cast<char*>(weights_);
  return base + v.offset * esize_;
}

}  // namespace grparse::levelzero::graph
