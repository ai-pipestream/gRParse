#pragma once

// What the files of the graph runtime share: a value during the recording of
// a plan, the recording's arena and launch list, and the helpers that set a
// kernel's arguments.
//
//   graph_runtime.cpp          the model on its device, its runs and its plans
//   graph_weights.cpp          the weights, laid out again for each kernel
//   graph_record.cpp           a plan from start to end
//   graph_record_host.cpp      its operations on shapes and other host integers
//   graph_record_layers.cpp    its convolutions, pools and matrix products
//   graph_record_elements.cpp  its operations over elements, rows and planes
//   graph_runtime_more.cpp     the operations of a query-based detector

#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <initializer_list>
#include <numeric>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "levelzero/graph_runtime.h"

namespace grparse::levelzero::graph {

using Shape = std::vector<int64_t>;

inline size_t numel(const Shape& shape) {
  return std::accumulate(shape.begin(), shape.end(), size_t{1}, [](size_t a, int64_t d) { return a * size_t(d); });
}

inline std::string shown(const Shape& shape) {
  std::string out = "[";
  for (size_t i = 0; i < shape.size(); ++i) out += (i ? "," : "") + std::to_string(shape[i]);
  return out + "]";
}

// The size of an axis over which one of two shapes repeats its one element, or both have the same: an empty axis
// stays empty beside a 1.
inline int64_t repeated(int64_t a, int64_t b) { return a == 1 ? b : a; }

// Whether the shape is rows along a last axis: not a single number, and the axis is not empty.
inline bool has_rows(const Shape& shape) { return !shape.empty() && shape.back() != 0; }

// Elements of slack before and after the arena, whose blocks are placed on
// 64-byte boundaries.
inline constexpr size_t kArenaSlack = 64;

// Where an image call's valid widths start in the input staging buffer:
// after the bytes, on a 4-byte boundary.
inline size_t image_widths_at(const Shape& shape) { return (numel(shape) + 3) / 4 * 4; }

[[noreturn]] inline void refuse(const IrNode& node, const std::string& why) {
  throw std::invalid_argument(std::format("graph node {} ({}): {}", node.name, node.onnx_op, why));
}

inline uint32_t groups_for(size_t count, uint32_t group) { return uint32_t((count + group - 1) / group); }

// nd_t of graph_kernels.cl: up to six dimensions, an operand's stride 0 along a broadcast axis.
struct NdArgs {
  int rank = 0;
  int dims[6] = {};
  int a[6] = {};
  int b[6] = {};
};

// conv_t of graph_kernels.cl.
struct ConvArgs {
  int n, ci, ih, iw, co, oh, ow, kh, kw, sh, sw, ph, pw, groups, act;
  float alpha, beta;
};

// The outputs a conv_pointwise or kernels_split.cl sub-group sums at once:
// the narrowest of its three tiles that holds them all, 64 for a wider layer.
inline size_t pointwise_tile(int outputs) { return outputs <= 16 ? 16 : outputs <= 32 ? 32 : 64; }

// A kernel's arguments in order, each by size and address.
template <typename T>
std::pair<size_t, const void*> argument(const T& value) {
  return {sizeof(value), &value};
}
inline void set_arguments(ze_kernel_handle_t kernel, std::initializer_list<std::pair<size_t, const void*>> list) {
  uint32_t index = 0;
  for (const auto& [size, value] : list) ze_check(zeKernelSetArgumentValue(kernel, index++, size, value), "kernel argument");
}

// A value during one call: its shape, and either host integers or a place
// in device memory (the weight block or the arena).
struct GraphModel::Value {
  Shape shape;
  bool host = false;
  std::vector<int64_t> ints;
  bool in_weights = false;
  size_t offset = 0;  // floats into the weight block or the arena
  bool live = false;
};

// Kernel handles and nothing else: ~GraphModel walks this struct, and
// MoreKernels below, as an array of handles to destroy them, null ones skipped.
struct GraphModel::Kernels {
  ze_kernel_handle_t gemm, conv_gemm, conv_depthwise, conv_direct, conv_transpose, pool2d, row_mean, layer_norm, softmax_rows,
      binary, unary, gather_nd, copy_blocks, resize_nearest, global_average_pool, to_real, from_real, gemm_xmx,
      pack_patches, pack_tokens;
  // kernels_detector.cl
  ze_kernel_handle_t gap_partial, gap_finish, scale_merge, conv_transpose2_8, conv_transpose2_1, conv_planes_xmx,
      shift_copy, conv_few_terms, image_to_real, conv_pointwise_16, conv_pointwise_32, conv_pointwise_64;
  // kernels_mobile.cl
  ze_kernel_handle_t channel_scale, binary_same;
  ze_kernel_handle_t reduce_rows;
};

// kernels_query.cl, then kernels_split.cl (float only): each of the latter by tile, 16, 32 and 64.
struct GraphModel::MoreKernels {
  ze_kernel_handle_t grid_sample, topk_rows, gather_elements, row_reduce;
  ze_kernel_handle_t conv_planes[3], conv_rows2[3], conv_segments_sum, matmul_tokens[3], matmul_segments_sum;
};

// The recording of one plan as record() builds it: every value, the arena's
// placement, and the launches in order, each run later with the arena's
// final address.
struct GraphModel::Recording {
  std::vector<Value>& values;
  std::function<void(Value&)> place;    // a fresh arena block for the value's shape
  std::function<void(Value&)> release;  // after the value's last read
  // `out` becomes `source`'s data under another shape.
  std::function<void(Value& out, Value& source, Shape shape)> view;
  std::vector<std::pair<size_t, std::function<void(char*)>>>& launches;
  size_t& arena_tail;  // elements past the last block that conv_planes_xmx's 32-plane reads may touch

  Value& operand(const IrNode& node, size_t i) const { return values[size_t(node.inputs[i])]; }
};

}  // namespace grparse::levelzero::graph
