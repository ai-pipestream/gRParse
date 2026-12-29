// Records a plan: every value's place in the arena, one operation after another,
// then the launches into a command list with the arena's final address.  What
// each operation needs is in graph_record_*.cpp and graph_runtime_more.cpp.
#include <algorithm>
#include <functional>
#include <map>
#include <stdexcept>
#include <utility>

#include "levelzero/graph_runtime_internal.h"

namespace grparse::levelzero::graph {
namespace {

// Blocks are placed on 64-byte boundaries, which the XMX kernels' block reads need.
constexpr size_t kBlock = 32;

}  // namespace

std::function<void(char*)> GraphModel::record_operation(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  switch (node.op) {
    case IrOp::kConv:
    case IrOp::kConvTranspose:
    case IrOp::kAveragePool:
    case IrOp::kMaxPool:
      return record_convolution(r, index);
    case IrOp::kMatMulConst:
    case IrOp::kMatMul:
      return record_matmul(r, index);
    case IrOp::kLayerNorm:
    case IrOp::kReduceMean:
    case IrOp::kSoftmax:
      return record_rows(r, index);
    case IrOp::kBinary:
      return record_binary(r, index);
    case IrOp::kUnary:
      return record_unary(r, index);
    case IrOp::kGlobalAveragePool:
      return record_global_average_pool(r, index);
    case IrOp::kResize:
      return record_resize(r, index);
    case IrOp::kScaleMerge:
    case IrOp::kConcatScaled:
      return record_scale_merge(r, index);
    case IrOp::kTranspose:
      return record_transpose(r, index);
    default:
      refuse(node, "an operation the runtime does not run");
  }
}

void GraphModel::record(const std::vector<int64_t>& input_shape, Plan* plan) {
  std::vector<Value> values(ir_.values.size());
  for (size_t id = 0; id < ir_.values.size(); ++id) {
    const IrValue& v = ir_.values[id];
    if (!v.constant) continue;
    values[id].shape = v.shape;
    values[id].host = v.host;
    values[id].ints = v.ints;
    values[id].in_weights = !v.host;
    values[id].offset = v.weights;
  }
  // Arena placement: first fit over freed blocks, freed after the last read.
  std::map<size_t, size_t> free_blocks;  // offset -> floats
  std::map<size_t, int> holders;         // offset -> values (a tensor and its views) holding it
  size_t arena_end = kArenaSlack;
  // Elements past the last block that conv_planes_xmx's 32-plane reads may touch.
  size_t arena_tail = 0;
  // A value of no elements has a block too: `holders` tells values apart by their place.
  const auto room = [](const Value& v) { return (std::max<size_t>(numel(v.shape), 1) + kBlock - 1) / kBlock * kBlock; };
  const auto place = [&](Value& v) {
    const size_t want = room(v);
    for (auto it = free_blocks.begin(); it != free_blocks.end(); ++it) {
      if (it->second < want) continue;
      v.offset = it->first;
      if (it->second > want) free_blocks[it->first + want] = it->second - want;
      free_blocks.erase(it);
      v.live = true;
      holders[v.offset] = 1;
      return;
    }
    v.offset = arena_end;
    arena_end += want;
    v.live = true;
    holders[v.offset] = 1;
  };
  const auto release = [&](Value& v) {
    if (!v.live) return;
    v.live = false;
    if (--holders[v.offset] == 0) free_blocks[v.offset] = room(v);
  };
  std::vector<std::pair<size_t, std::function<void(char*)>>> launches;
  const auto ptr = [this](const Value& v, char* arena) { return address(v, arena); };
  const auto args = set_arguments;
  const auto launch = [this](ze_kernel_handle_t kernel, ze_group_count_t groups) { append_launch(kernel, groups); };
  const auto P = [](const auto& value) { return argument(value); };

  // A view holds its source's block too: it is free once both are released.
  const auto alias = [&](Value& out, Value& source, Shape shape) {
    out.shape = std::move(shape);
    out.in_weights = source.in_weights;
    out.offset = source.offset;
    out.host = source.host;
    out.ints = source.ints;
    if (!source.in_weights && !source.host && source.live) {
      out.live = true;
      ++holders[source.offset];
    }
  };
  Recording more{values, place, release, alias, launches, arena_tail};
  Value& in = values[size_t(ir_.input)];
  in.shape = input_shape;
  place(in);
  const size_t input_offset = in.offset;
  for (size_t index = 0; index < ir_.nodes.size(); ++index) {
    const IrNode& node = ir_.nodes[index];
    const auto operand = [&](size_t i) -> Value& { return values[size_t(node.inputs[i])]; };
    Value& out = values[size_t(node.output)];
    const auto view = [&](Value& source, Shape shape) { alias(out, source, std::move(shape)); };
    switch (node.op) {
      case IrOp::kSlice:
      case IrOp::kGridSample:
      case IrOp::kTopK:
      case IrOp::kGatherElements:
      case IrOp::kReduce:
        record_more(more, index);  // graph_runtime_more.cpp
        break;
      case IrOp::kHost:
        record_host(more, index);  // graph_record_host.cpp
        break;
      case IrOp::kView: {
        Value& a = operand(0);
        if (node.onnx_op == "Flatten") {
          const int rank = int(a.shape.size()), axis = node.axis < 0 ? node.axis + rank : node.axis;
          if (axis < 0 || axis > rank) refuse(node, std::format("axis {} of {}", node.axis, shown(a.shape)));
          view(a, {int64_t(numel(Shape(a.shape.begin(), a.shape.begin() + axis))),
                   int64_t(numel(Shape(a.shape.begin() + axis, a.shape.end())))});
        } else {
          view(a, a.shape);
        }
        break;
      }
      default:
        // Device operations write a fresh output buffer.
        if (operand(0).host) refuse(node, "a device operation on a host value");
        launches.emplace_back(index, record_operation(more, index));
        break;
    }
    for (int input : node.inputs) {
      if (input >= 0 && last_use_[size_t(input)] == index) release(values[size_t(input)]);
    }
  }
  // Grow the arena and the float staging buffers to this shape's peak, then
  // record.  A buffer that grows moves, and the kept plans hold its old
  // address: they are dropped before it is freed, and the member is cleared
  // before the new allocation, so an allocation that throws leaves no plan
  // to replay against freed memory and no freed address for ~GraphModel.
  const auto grow = [&](char** memory, size_t* have, size_t want, size_t element, bool host) {
    if (want <= *have) return;
    if (*memory != nullptr) {
      drop_plans();
      zeMemFree(device_.context(), *memory);
      *memory = nullptr;
      *have = 0;
    }
    const size_t grown = want + want / 2;
    if (host) {
      *memory = static_cast<char*>(device_.allocate_host(grown * element));
      *have = grown;
    } else {
      const Device::Block block = device_.allocate(want * element, grown * element, this);
      *memory = static_cast<char*>(block.memory);
      *have = block.bytes / element;
    }
  };
  size_t output_floats = 0;
  for (int id : ir_.outputs) {
    const Shape& shape = values[size_t(id)].shape;
    if (reduce_rows_ && !has_rows(shape)) {
      throw std::invalid_argument(std::format("graph output {}: rows of a last axis, got {}", ir_.values[size_t(id)].name,
                                              shown(shape)));
    }
    output_floats += ((reduce_rows_ ? numel(shape) / size_t(shape.back()) * 4 : numel(shape)) + 15) / 16 * 16;
  }
  grow(&arena_, &arena_elements_, arena_end + kArenaSlack + arena_tail, esize_, false);
  grow(&io_in_, &io_in_floats_, numel(input_shape), sizeof(float), true);
  grow(&io_out_, &io_out_floats_, output_floats, sizeof(float), true);
  if (plan->list == nullptr) {
    auto list_desc = ze_desc<ze_command_list_desc_t>(ZE_STRUCTURE_TYPE_COMMAND_LIST_DESC);
    ze_check(zeCommandListCreate(device_.context(), device_.device(), &list_desc, &plan->list), "command list");
  } else {
    ze_check(zeCommandListReset(plan->list), "command list reset");
  }
  list_ = plan->list;
  if (poison_arena_) {
    const uint32_t nan = fp16_ ? 0x7E007E00U : 0x7FC00000U;  // a quiet NaN in each element
    ze_check(zeCommandListAppendMemoryFill(list_, arena_, &nan, sizeof(nan), arena_elements_ * esize_ / 4 * 4, nullptr, 0,
                                           nullptr),
             "arena poison");
    ze_check(zeCommandListAppendBarrier(list_, nullptr, 0, nullptr), "graph barrier");
  }
  plan->shape = input_shape;
  plan->output_shapes.clear();
  plan->output_floats.clear();
  {
    const char* src = io_in_;
    char* dst = arena_ + input_offset * esize_;
    const int count = int(numel(input_shape));
    current_node_ = 0;
    if (plan->image) {
      if (input_shape.size() != 4 || input_shape[1] != 3) {
        throw std::invalid_argument("an image input is [count, 3, height, width], got " + shown(input_shape));
      }
      const int images = int(input_shape[0]), pixels = int(input_shape[2] * input_shape[3]);
      const ImageScale scale = *plan->image;
      const char* valid = io_in_ + image_widths_at(input_shape);
      const int width = int(input_shape[3]);
      args(kernels_->image_to_real, {P(src), P(dst), P(images), P(pixels), P(scale), P(valid), P(width)});
      launch(kernels_->image_to_real, {groups_for(size_t(images) * size_t(pixels), 256), 1, 1});
    } else {
      args(kernels_->to_real, {P(src), P(dst), P(count)});
      launch(kernels_->to_real, {groups_for(size_t(count), 256), 1, 1});
    }
  }
  for (const auto& [node_index, body] : launches) {
    current_node_ = node_index;
    body(arena_);
  }
  size_t out_at = 0;
  for (int id : ir_.outputs) {
    const Value& v = values[size_t(id)];
    const char* src = ptr(v, arena_);
    char* dst = io_out_ + out_at * sizeof(float);
    Shape shape = v.shape;
    if (reduce_rows_) {
      const int cols = int(v.shape.back());
      const size_t rows = numel(v.shape) / size_t(cols);
      shape.back() = 4;
      args(kernels_->reduce_rows, {P(src), P(dst), P(cols)});
      launch(kernels_->reduce_rows, {uint32_t(rows), 1, 1});
    } else {
      const int count = int(numel(v.shape));
      args(kernels_->from_real, {P(src), P(dst), P(count)});
      launch(kernels_->from_real, {groups_for(size_t(count), 256), 1, 1});
    }
    plan->output_floats.push_back(out_at);
    out_at += (numel(shape) + 15) / 16 * 16;
    plan->output_shapes.push_back(std::move(shape));
  }
  ze_check(zeCommandListClose(list_), "command list close");
}

}  // namespace grparse::levelzero::graph
