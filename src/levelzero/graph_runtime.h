#pragma once

// An ONNX vision model run natively on an Intel GPU through Level Zero: the
// graph lowered by graph_ir.h, the kernels of graph_kernels.cl.  Shapes are
// worked out per call from the input's shape and handed to the kernels as
// arguments, so an input of any size runs without compiling anything; the
// launches go into one command list per call, executed and waited for once.

#include <level_zero/ze_api.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "levelzero/device.h"
#include "levelzero/graph_ir.h"

namespace grparse::levelzero::graph {

// A graph output on the host: floats, held as bytes so a caller that keeps
// its tensors as bytes takes them without a copy.
struct HostTensor {
  std::vector<int64_t> shape;
  std::vector<std::byte> bytes;
  const float* floats() const { return reinterpret_cast<const float*>(bytes.data()); }
  size_t count() const { return bytes.size() / sizeof(float); }
};

struct GraphOptions {
  // Activations stored as half and the GEMM-shaped layers run on the matrix
  // engines (XMX), F32 sums; otherwise everything is float.
  bool fp16 = false;
  // Each output comes back reduced over its last axis to four floats a row:
  // the best column and its value over every column, then over every column
  // but the last (graph_kernels.cl reduce_rows).  For a recognizer whose
  // caller only takes each time step's best class, it saves reading the
  // whole score tensor back.
  bool reduce_rows = false;
  // For tests: every call first fills the whole arena with NaN, so a kernel
  // that lets anything it was not given into a result (stale blocks, the
  // slack between them, the rows a block read takes past a tensor) returns
  // NaN, where the previous call's leftovers would have hidden it.
  bool poison_arena = false;
  // Float only, for the large models (the layout detector, the figure
  // classifier): a dense convolution that keeps its input's size
  // or halves its width, and a MatMul by a constant, has its terms cut into
  // segments summed side by side and added at the end (kernels_split.cl),
  // where one sub-group walking every term in turn
  // leaves most of the GPU idle.  The sum's order differs from the default
  // kernels', so a model checked against a reference with one setting is
  // checked again with the other.
  bool split_sums = false;
};

struct ConvArgs;  // graph_runtime_internal.h

class GraphModel {
 public:
  // Lowers the model and uploads its weights to `device`.  Throws naming the
  // cause (an op the lowering does not know, a kernel the driver will not
  // build).
  GraphModel(Device& device, const std::filesystem::path& model, GraphOptions options = {});
  // The same for a graph already lowered; `what` names it in errors.
  GraphModel(Device& device, IrGraph graph, const std::string& what, const GraphOptions& options = {});
  ~GraphModel();
  GraphModel(const GraphModel&) = delete;
  GraphModel& operator=(const GraphModel&) = delete;

  // Runs the graph on one float input of `shape`; returns every graph
  // output.  One call at a time per instance.  A device failure throws
  // InferenceDeviceError; a device still without memory for the run after
  // the wait of memory_wait.h, InferenceMemoryExhausted; a shape the graph
  // cannot take, std::invalid_argument.
  std::vector<HostTensor> run(const float* input, const std::vector<int64_t>& shape);

  // Runs the graph on images the device normalizes: `pixels` is `count`
  // images of height x width x 3 bytes, one after another, pixel by pixel,
  // and the graph's input is [count, 3, height, width] with
  // input[i][c][y][x] = pixel * norm[c] - mean[c] * norm[c] in float, the
  // expression RapidOCR computes on the host.  The bytes are a quarter of
  // the float tensor and no host pass touches the pixels.  With
  // `valid_widths`, one per image, columns from an image's valid width on
  // are padding whatever their bytes: the input holds 0.0 there.
  std::vector<HostTensor> run_image(const uint8_t* pixels, int count, int height, int width, const float mean[3],
                                    const float norm[3], std::span<const int> valid_widths = {});

  // The same, with each node's GPU time: per IR node, microseconds summed
  // over its launches.  For benchmarks.
  std::vector<HostTensor> run_profiled(const float* input, const std::vector<int64_t>& shape,
                                       std::vector<double>* node_microseconds);

  const IrGraph& ir() const { return ir_; }

 private:
  struct Kernels;
  struct MoreKernels;
  struct Value;
  struct Recording;

  // The launches of one input shape, recorded once into a closed command
  // list and executed again on every later call of that shape: kernel
  // arguments and arena addresses are fixed when a launch is appended, so a
  // repeated shape costs no host work beyond the input and output copies.
  // How an image call scales its bytes; part of what a plan is recorded for.
  struct ImageScale {
    float mean[3], norm[3];
    bool operator==(const ImageScale&) const = default;
  };
  struct Plan {
    std::vector<int64_t> shape;
    std::optional<ImageScale> image;  // set: the input is bytes, normalized by the plan's first launch
    ze_command_list_handle_t list = nullptr;
    std::vector<std::vector<int64_t>> output_shapes;
    std::vector<size_t> output_floats;  // each output's start in io_out_
    uint64_t used = 0;
  };

  Plan& plan_for(const std::vector<int64_t>& shape, const std::optional<ImageScale>& image = std::nullopt);
  void record(const std::vector<int64_t>& shape, Plan* plan);
  // The operation of node `index`, recorded into `recording`: at once where
  // it is about shapes and host integers, or is one of graph_runtime_more.cpp;
  // for the others, the launches to run later with the arena's address.
  void record_host(Recording& recording, size_t index);
  void record_more(Recording& recording, size_t index);
  std::function<void(char*)> record_operation(Recording& recording, size_t index);
  std::function<void(char*)> record_convolution(Recording& recording, size_t index);
  std::function<void(char*)> record_matmul(Recording& recording, size_t index);
  std::function<void(char*)> record_rows(Recording& recording, size_t index);
  std::function<void(char*)> record_binary(Recording& recording, size_t index);
  std::function<void(char*)> record_unary(Recording& recording, size_t index);
  std::function<void(char*)> record_global_average_pool(Recording& recording, size_t index);
  std::function<void(char*)> record_resize(Recording& recording, size_t index);
  std::function<void(char*)> record_scale_merge(Recording& recording, size_t index);
  std::function<void(char*)> record_transpose(Recording& recording, size_t index);
  void append_launch(ze_kernel_handle_t kernel, ze_group_count_t groups);
  // A value's device address: constants read as activations come from the
  // `real` copy of the weight block.
  char* address(const Value& value, char* arena) const;
  void drop_plans();
  // Frees the activation memory unless a run is using it; the next run
  // allocates it again.
  void give_back_arena();
  // `input` is the plan's floats, or its image's bytes with each image's
  // valid width (none given: every image is full width).
  std::vector<HostTensor> execute(const Plan& plan, const void* input, std::span<const int> valid_widths = {});
  void build_fp16_weights();
  void build_plane_weights();
  void build_pointwise_weights();
  void build_split_weights();
  // The launches of one such convolution, and of a MatMul of `tokens` rows by
  // a constant; `c` is the convolution's conv_t, `out` already placed.
  std::function<void(char*)> record_split_convolution(Recording& recording, size_t index, const ConvArgs& c, Value& in,
                                                      Value& out);
  std::function<void(char*)> record_split_matmul(Recording& recording, size_t index, int tokens, Value& in, Value& out);

  Device& device_;
  IrGraph ir_;
  std::vector<size_t> last_use_;  // per value, the last node index that reads it
  std::unique_ptr<Kernels> kernels_;
  std::unique_ptr<MoreKernels> more_;
  bool fp16_ = false;
  bool reduce_rows_ = false;
  bool poison_arena_ = false;
  bool split_sums_ = false;
  size_t esize_ = 4;               // bytes per activation element
  float* weights_ = nullptr;       // the IR's weight block, float
  void* weights_real_ = nullptr;   // FP16: the same block as half, index for index
  uint16_t* xmx_ = nullptr;        // FP16: GEMM weights laid out for gemm_xmx
  std::vector<size_t> xmx_offsets_;  // per node, halves into xmx_, or SIZE_MAX
  uint16_t* planes_ = nullptr;     // FP16: weights laid out for conv_planes_xmx
  std::vector<size_t> planes_offsets_;  // per node, halves into planes_, or SIZE_MAX
  float* pointwise_ = nullptr;     // FP32: pointwise weights laid out for conv_pointwise
  std::vector<size_t> pointwise_offsets_;  // per node, floats into pointwise_, or SIZE_MAX
  float* split_ = nullptr;         // split_sums: weights laid out for conv_planes
  std::vector<size_t> split_offsets_;      // per node, floats into split_, or SIZE_MAX
  char* arena_ = nullptr;
  size_t arena_elements_ = 0;
  char* io_in_ = nullptr;          // float staging for the input and the outputs, host memory
  size_t io_in_floats_ = 0;
  char* io_out_ = nullptr;
  size_t io_out_floats_ = 0;
  ze_command_queue_handle_t queue_ = nullptr;
  ze_command_list_handle_t list_ = nullptr;      // the list record() is appending to
  std::vector<Plan> plans_;                      // most recently used shapes, at most kPlans
  uint64_t plan_clock_ = 0;
  ze_fence_handle_t fence_ = nullptr;
  std::mutex mutex_;
  // Profiling: one timestamp event per launch, and the node each belongs to.
  ze_event_pool_handle_t profile_pool_ = nullptr;
  std::vector<ze_event_handle_t> profile_events_;
  std::vector<size_t> profile_nodes_;
  bool profiling_ = false;
  size_t current_node_ = 0;
};

}  // namespace grparse::levelzero::graph
