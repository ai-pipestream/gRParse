// The graph runtime's operations for a query-based detector (the layout
// model), recorded into a plan like the rest (graph_record.cpp): parts of a
// Split and a Gather of one index, Expand and Tile, TopK, GatherElements,
// GridSample, and the short reductions (kernels_query.cl); and the dense
// convolutions and linear layers of GraphOptions::split_sums (kernels_split.cl).
#include <algorithm>
#include <format>
#include <stdexcept>

#include "levelzero/graph_runtime_internal.h"

namespace grparse::levelzero::graph {

void GraphModel::give_back_arena() {
  const std::unique_lock lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock() || arena_ == nullptr) return;
  drop_plans();  // they hold its address
  zeMemFree(device_.context(), arena_);
  arena_ = nullptr;
  arena_elements_ = 0;
}

void GraphModel::record_more(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  const auto operand = [&](size_t i) -> Value& { return r.values.at(size_t(node.inputs.at(i))); };
  Value& out = r.values[size_t(node.output)];
  Value& a = operand(0);
  const auto fail = [&](const std::string& why) {
    throw std::invalid_argument(std::format("graph node {} ({}): {}", node.name, node.onnx_op, why));
  };
  if (a.host) fail("an operation on device values got host integers");
  const size_t rank = a.shape.size();
  if (rank == 0 || rank > 6) fail("one to six dimensions, got " + shown(a.shape));
  const auto axis_of = [&](int64_t axis) {
    const int64_t wrapped = axis < 0 ? axis + int64_t(rank) : axis;
    if (wrapped < 0 || wrapped >= int64_t(rank)) fail(std::format("axis {} of {}", axis, shown(a.shape)));
    return size_t(wrapped);
  };
  Shape strides(rank, 1);
  for (size_t d = rank; d-- > 1;) strides[d - 1] = strides[d] * a.shape[d];
  // out[i] = a[start + sum over axes of i_d * stride_d]: `nd` holds out's
  // dimensions and a's stride along each, 0 where a is repeated.
  const auto gather = [&](NdArgs nd, int64_t start, Shape shape) {
    out.shape = std::move(shape);
    r.place(out);
    nd.b[0] = int(start);
    const int count = int(numel(out.shape));
    r.launches.emplace_back(index, [=, this, &a_ref = a, &o_ref = out](char* arena) {
      const char* src = address(a_ref, arena);
      char* dst = address(o_ref, arena);
      set_arguments(kernels_->gather_nd, {argument(src), argument(dst), argument(nd), argument(count)});
      append_launch(kernels_->gather_nd, {groups_for(size_t(count), 256), 1, 1});
    });
  };
  // `size` elements from `begin` along `axis`; all of them is a view.
  const auto slice = [&](size_t axis, int64_t begin, int64_t size, bool keep_axis) {
    const int64_t have = a.shape[axis];
    if (begin < 0) begin += have;
    if (begin < 0 || size < 0 || begin + size > have) {
      fail(std::format("elements {} to {} of axis {} of {}", begin, begin + size, axis, shown(a.shape)));
    }
    Shape kept = a.shape;
    kept[axis] = size;
    Shape shape = kept;
    if (!keep_axis) shape.erase(shape.begin() + std::ptrdiff_t(axis));
    if (size == have) {
      r.view(out, a, shape);
      return;
    }
    NdArgs nd{.rank = int(rank)};
    for (size_t d = 0; d < rank; ++d) {
      nd.dims[d] = int(kept[d]);
      nd.a[d] = int(strides[d]);
    }
    gather(nd, begin * strides[axis], shape);
  };
  // `a` repeated along its axes of size 1 up to `shape`, which may be longer.
  const auto broadcast = [&](const Shape& shape) {
    if (shape == a.shape) {
      r.view(out, a, shape);
      return;
    }
    if (shape.size() > 6) fail("more than six dimensions");
    const size_t lead = shape.size() - rank;
    NdArgs nd{.rank = int(shape.size())};
    for (size_t d = 0; d < shape.size(); ++d) {
      nd.dims[d] = int(shape[d]);
      nd.a[d] = d < lead || a.shape[d - lead] == 1 ? 0 : int(strides[d - lead]);
    }
    gather(nd, 0, shape);
  };
  const auto host_ints = [&](size_t i) -> const std::vector<int64_t>& {
    if (i >= node.inputs.size() || node.inputs[i] < 0 || !operand(i).host) fail("an input is not a host integer");
    return operand(i).ints;
  };

  if (node.op == IrOp::kSlice) {
    slice(axis_of(node.ints.at(0)), node.ints.at(1), node.ints.at(2), node.keepdims);
  } else if (node.op == IrOp::kHost && node.onnx_op == "Gather") {
    const auto& indices = host_ints(1);
    if (indices.size() != 1) fail("a Gather of one index from device values");
    slice(axis_of(node.axis), indices[0], 1, !operand(1).shape.empty());
  } else if (node.op == IrOp::kHost && node.onnx_op == "Expand") {
    const auto& target = host_ints(1);
    const size_t out_rank = std::max(rank, target.size());
    Shape shape(out_rank);
    for (size_t d = 0; d < out_rank; ++d) {
      const int64_t have = d + rank < out_rank ? 1 : a.shape[d + rank - out_rank];
      const int64_t want = d + target.size() < out_rank ? 1 : target[d + target.size() - out_rank];
      if (have != want && have != 1 && want != 1) fail("an Expand of " + shown(a.shape) + " to " + shown(target));
      shape[d] = repeated(have, want);
    }
    broadcast(shape);
  } else if (node.op == IrOp::kHost && node.onnx_op == "Tile") {
    const auto& repeats = host_ints(1);
    if (repeats.size() != rank) fail("a repeat count for each axis of " + shown(a.shape));
    Shape shape = a.shape;
    for (size_t d = 0; d < rank; ++d) {
      // Repeating an axis of one element is a broadcast; a longer one would need a modulus.
      if (repeats[d] != 1 && a.shape[d] != 1) fail("a Tile along an axis of one element, got " + shown(a.shape));
      shape[d] *= repeats[d];
    }
    broadcast(shape);
  } else if (node.op == IrOp::kTopK) {
    if (axis_of(node.axis) != rank - 1) fail("a TopK over the last axis");
    const int n = int(a.shape.back()), k = node.k, want_index = node.n;
    if (k < 1 || k > n) fail(std::format("the {} largest of {}", k, n));
    const uint32_t rows = uint32_t(numel(a.shape) / size_t(n));
    out.shape = a.shape;
    out.shape.back() = k;
    r.place(out);
    r.launches.emplace_back(index, [=, this, &a_ref = a, &o_ref = out](char* arena) {
      const char* src = address(a_ref, arena);
      char* dst = address(o_ref, arena);
      set_arguments(more_->topk_rows, {argument(src), argument(dst), argument(n), argument(k), argument(want_index)});
      append_launch(more_->topk_rows, {groups_for(size_t(n), 256), rows, 1});
    });
  } else if (node.op == IrOp::kGatherElements) {
    Value& indices = operand(1);
    const size_t axis = axis_of(node.axis);
    if (indices.host || indices.shape.size() != rank) fail("indices of the data's rank on the device");
    NdArgs nd{.rank = int(rank)};
    for (size_t d = 0; d < rank; ++d) {
      if (d != axis && indices.shape[d] != a.shape[d]) {
        fail("indices " + shown(indices.shape) + " for data " + shown(a.shape));
      }
      nd.dims[d] = int(indices.shape[d]);
      nd.a[d] = d == axis ? 0 : int(strides[d]);
    }
    out.shape = indices.shape;
    r.place(out);
    const int count = int(numel(out.shape)), axis_stride = int(strides[axis]), axis_size = int(a.shape[axis]);
    r.launches.emplace_back(index, [=, this, &a_ref = a, &i_ref = indices, &o_ref = out](char* arena) {
      const char* src = address(a_ref, arena);
      const char* idx = address(i_ref, arena);
      char* dst = address(o_ref, arena);
      set_arguments(more_->gather_elements, {argument(src), argument(idx), argument(dst), argument(nd), argument(count),
                                             argument(axis_stride), argument(axis_size)});
      append_launch(more_->gather_elements, {groups_for(size_t(count), 256), 1, 1});
    });
  } else if (node.op == IrOp::kGridSample) {
    Value& grid = operand(1);
    if (rank != 4 || grid.host || grid.shape.size() != 4 || grid.shape[0] != a.shape[0] || grid.shape[3] != 2) {
      fail("a 4-D input and its [N, H, W, 2] grid, got " + shown(a.shape) + " and " + shown(grid.shape));
    }
    struct GridArgs {
      int n, c, ih, iw, oh, ow;
    };
    const GridArgs g{int(a.shape[0]), int(a.shape[1]), int(a.shape[2]), int(a.shape[3]), int(grid.shape[1]),
                     int(grid.shape[2])};
    out.shape = {a.shape[0], a.shape[1], grid.shape[1], grid.shape[2]};
    r.place(out);
    r.launches.emplace_back(index, [=, this, &a_ref = a, &g_ref = grid, &o_ref = out](char* arena) {
      const char* src = address(a_ref, arena);
      const char* at = address(g_ref, arena);
      char* dst = address(o_ref, arena);
      set_arguments(more_->grid_sample, {argument(src), argument(at), argument(dst), argument(g)});
      append_launch(more_->grid_sample, {groups_for(size_t(g.n) * size_t(g.oh) * size_t(g.ow), 256), 1, 1});
    });
  } else if (node.op == IrOp::kReduce) {
    if (node.ints.size() != 1 || axis_of(node.ints[0]) != rank - 1) fail("a reduction over the last axis");
    if (!has_rows(a.shape)) fail("rows of a last axis, got " + shown(a.shape));
    const int cols = int(a.shape.back()), rows = int(numel(a.shape) / size_t(a.shape.back())), op = int(node.reduce);
    out.shape = a.shape;
    if (node.keepdims) {
      out.shape.back() = 1;
    } else {
      out.shape.pop_back();
    }
    r.place(out);
    r.launches.emplace_back(index, [=, this, &a_ref = a, &o_ref = out](char* arena) {
      const char* src = address(a_ref, arena);
      char* dst = address(o_ref, arena);
      set_arguments(more_->row_reduce, {argument(src), argument(dst), argument(rows), argument(cols), argument(op)});
      append_launch(more_->row_reduce, {groups_for(size_t(rows), 256), 1, 1});
    });
  } else {
    fail("an operation the runtime does not run");
  }
}

namespace {

// How many segments a layer's terms are cut into: enough that its
// sub-groups fill about `slots` of the GPU's threads, each left with terms
// worth a sub-group.  Measured on an Arc Pro B70: more segments than that
// slow a layer down again.
int segments_for(size_t sub_groups, size_t terms, size_t most, size_t slots) {
  constexpr size_t kTerms = 32, kMostSegments = 32;
  const size_t wanted = std::min({slots / std::max<size_t>(sub_groups, 1), terms / kTerms, most});
  return int(std::clamp<size_t>(wanted, 1, kMostSegments));
}
constexpr size_t kConvolutionSlots = 2048, kMatMulSlots = 1024;

int tile_index(size_t tile) { return tile == 16 ? 0 : tile == 32 ? 1 : 2; }

}  // namespace

// The weights of every dense convolution conv_planes or conv_rows2 runs (one
// that keeps its input's size at stride 1, or has a horizontal stride of 2)
// as they read them: [ci][tap][co padded to the node's tile], zero filled, so
// the weights one term contributes to a tile of outputs are one run.
void GraphModel::build_split_weights() {
  std::vector<float> packed;
  split_offsets_.assign(ir_.nodes.size(), SIZE_MAX);
  for (size_t index = 0; index < ir_.nodes.size(); ++index) {
    const IrNode& node = ir_.nodes[index];
    const bool same_size = node.stride_h == 1 && node.stride_w == 1 && 2 * node.pad_h == node.kernel_h - 1 &&
                           2 * node.pad_w == node.kernel_w - 1 && node.pad_h_end == node.pad_h &&
                           node.pad_w_end == node.pad_w;
    if (node.op != IrOp::kConv || node.groups != 1 || (!same_size && node.stride_w != 2)) continue;
    const size_t taps = size_t(node.kernel_h) * size_t(node.kernel_w), ci = size_t(node.k) / taps;
    const size_t co = size_t(node.out_channels), tile = pointwise_tile(node.out_channels);
    const size_t cop = (co + tile - 1) / tile * tile;
    split_offsets_[index] = packed.size();
    packed.resize(packed.size() + ci * taps * cop, 0.0F);
    float* wt = packed.data() + split_offsets_[index];
    for (size_t o = 0; o < co; ++o) {
      for (size_t i = 0; i < ci; ++i) {
        for (size_t t = 0; t < taps; ++t) wt[(i * taps + t) * cop + o] = ir_.weights[node.weights + (o * ci + i) * taps + t];
      }
    }
  }
  split_ = static_cast<float*>(device_.allocate(std::max<size_t>(packed.size(), 64) * sizeof(float)));
  device_.upload(split_, packed.data(), packed.size() * sizeof(float));
}

std::function<void(char*)> GraphModel::record_split_convolution(Recording& r, size_t index, const ConvArgs& c, Value& in,
                                                                Value& out) {
  const bool rows = c.sw == 2;  // conv_rows2: 16 outputs of one row; conv_planes: 16 of the plane in a run
  const size_t tile = pointwise_tile(c.co), pixels = size_t(c.oh) * size_t(c.ow);
  const size_t pixel_groups = rows ? size_t(c.oh) * ((size_t(c.ow) + 15) / 16) : (pixels + 15) / 16;
  const size_t tiles = (size_t(c.co) + tile - 1) / tile;
  const int segments =
      segments_for(pixel_groups * tiles * size_t(c.n), size_t(c.ci) * size_t(c.kh) * size_t(c.kw), size_t(c.ci),
                   kConvolutionSlots);
  size_t partial_at = 0;
  if (segments > 1) {
    Value partial;
    partial.shape = {int64_t(segments) * c.n * c.co * int64_t(pixels)};
    r.place(partial);
    partial_at = partial.offset;
    r.release(partial);  // free again after the node
  }
  const float* wt = split_ + split_offsets_[index];
  const float* bias = weights_ + ir_.nodes[index].bias;
  const int cop = int(tiles * tile), sum_pixels = int(pixels);
  const ze_kernel_handle_t kernel = (rows ? more_->conv_rows2 : more_->conv_planes)[tile_index(tile)];
  return [=, this, &in_ref = in, &out_ref = out](char* arena) {
    const char* src = address(in_ref, arena);
    char* dst = address(out_ref, arena);
    char* partial = arena + partial_at * esize_;
    char* sums = segments > 1 ? partial : dst;
    set_arguments(kernel, {argument(src), argument(sums), argument(wt), argument(bias), argument(c), argument(cop),
                           argument(segments)});
    append_launch(kernel, {uint32_t(pixel_groups), uint32_t(tiles), uint32_t(c.n * segments)});
    if (segments == 1) return;
    set_arguments(more_->conv_segments_sum, {argument(partial), argument(dst), argument(bias), argument(c),
                                             argument(sum_pixels), argument(segments)});
    append_launch(more_->conv_segments_sum, {groups_for(pixels, 16), uint32_t(c.co), uint32_t(c.n)});
  };
}

std::function<void(char*)> GraphModel::record_split_matmul(Recording& r, size_t index, int tokens, Value& in, Value& out) {
  const IrNode& node = ir_.nodes[index];
  struct TokenArgs {  // tokens_t of kernels_split.cl
    int tokens, k, n, segments, act;
    float alpha, beta;
  };
  const size_t tile = pointwise_tile(node.n), tiles = (size_t(node.n) + tile - 1) / tile;
  const size_t token_groups = (size_t(tokens) + 15) / 16;
  TokenArgs p{tokens, node.k, node.n, 1, int(node.activation), node.alpha, node.beta};
  p.segments = segments_for(token_groups * tiles, size_t(node.k), size_t(node.k), kMatMulSlots);
  size_t partial_at = 0;
  if (p.segments > 1) {
    Value partial;
    partial.shape = {int64_t(p.segments) * tokens * node.n};
    r.place(partial);
    partial_at = partial.offset;
    r.release(partial);
  }
  const float* w = weights_ + node.weights;
  const float* bias = weights_ + node.bias;
  const ze_kernel_handle_t kernel = more_->matmul_tokens[tile_index(tile)];
  return [=, this, &in_ref = in, &out_ref = out](char* arena) {
    const char* src = address(in_ref, arena);
    char* dst = address(out_ref, arena);
    char* partial = arena + partial_at * esize_;
    char* sums = p.segments > 1 ? partial : dst;
    set_arguments(kernel, {argument(src), argument(sums), argument(w), argument(bias), argument(p)});
    append_launch(kernel, {uint32_t(token_groups), uint32_t(tiles), uint32_t(p.segments)});
    if (p.segments == 1) return;
    set_arguments(more_->matmul_segments_sum, {argument(partial), argument(dst), argument(bias), argument(p)});
    append_launch(more_->matmul_segments_sum, {groups_for(size_t(tokens) * size_t(node.n), 256), 1, 1});
  };
}

}  // namespace grparse::levelzero::graph
