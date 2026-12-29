// The operations without weights of their own, or with a few: over rows, over
// elements, over planes, and the moves of data (graph_kernels.cl,
// kernels_detector.cl, kernels_mobile.cl), recorded into a plan.
#include <algorithm>
#include <utility>

#include "levelzero/graph_runtime_internal.h"

namespace grparse::levelzero::graph {
namespace {

struct MergeArgs {
  int c, c_total, c_off, oh, ow, xh, xw, fx, yh, yw, fy, has_s, has_y;
};
constexpr size_t kGapChunk = 4096;  // GAP_CHUNK of kernels_detector.cl

}  // namespace

// Over each row: a layer norm, a mean, a softmax.
std::function<void(char*)> GraphModel::record_rows(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  Value& out = r.values[size_t(node.output)];
  Value& a = r.operand(node, 0);
  if (!has_rows(a.shape)) refuse(node, "rows of a last axis, got " + shown(a.shape));
  const int cols = int(a.shape.back());
  if (node.op == IrOp::kLayerNorm && node.n != cols) {
    refuse(node, std::format("a scale of {} for rows of {}", node.n, cols));
  }
  const int rows = int(numel(a.shape) / size_t(cols));
  const auto last = [&](int64_t axis) { return axis_in(axis, a.shape.size()) == a.shape.size() - 1; };
  if (node.op == IrOp::kSoftmax) {
    if (!last(node.axis)) refuse(node, "a softmax over the last axis");
  } else if (node.ints.size() != 1 || !last(node.ints[0])) {
    refuse(node, node.op == IrOp::kLayerNorm ? "a layer norm over the last axis" : "a ReduceMean over the last axis");
  }
  out.shape = a.shape;
  if (node.op == IrOp::kReduceMean) out.shape.back() = 1;
  r.place(out);
  const IrOp op = node.op;
  const size_t w = node.weights, b = node.bias;
  const float eps = node.alpha;
  return [=, this, &a_ref = a, &o_ref = out](char* arena) {
    const char* src = address(a_ref, arena);
    char* dst = address(o_ref, arena);
    if (op == IrOp::kSoftmax) {
      set_arguments(kernels_->softmax_rows, {argument(src), argument(dst), argument(cols)});
      append_launch(kernels_->softmax_rows, {uint32_t(rows), 1, 1});
    } else if (op == IrOp::kLayerNorm) {
      const float* gp = weights_ + w;
      const float* bp = weights_ + b;
      set_arguments(kernels_->layer_norm, {argument(src), argument(dst), argument(gp), argument(bp), argument(rows),
                                           argument(cols), argument(eps)});
      append_launch(kernels_->layer_norm, {groups_for(size_t(rows), 16), 1, 1});
    } else {
      set_arguments(kernels_->row_mean, {argument(src), argument(dst), argument(rows), argument(cols)});
      append_launch(kernels_->row_mean, {groups_for(size_t(rows), 16), 1, 1});
    }
  };
}

// Two operands, element by element, one repeated where it is shorter.
std::function<void(char*)> GraphModel::record_binary(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  Value& out = r.values[size_t(node.output)];
  Value& a = r.operand(node, 0);
  const Value& bv = r.operand(node, 1);
  const size_t rank = std::max(a.shape.size(), bv.shape.size());
  if (rank > 6) refuse(node, "more than six dimensions");
  const auto shape = broadcast_shape(a.shape, bv.shape);
  if (!shape) refuse(node, "broadcast of " + shown(a.shape) + " with " + shown(bv.shape));
  NdArgs nd{.rank = int(rank)};
  const auto aligned = [&](const Shape& s, size_t d) {
    return d + s.size() >= rank ? s[d + s.size() - rank] : int64_t{1};
  };
  int64_t sa = 1, sb = 1;
  for (int d = int(rank) - 1; d >= 0; --d) {
    nd.dims[d] = int((*shape)[size_t(d)]);
    const int64_t x = aligned(a.shape, size_t(d)), y = aligned(bv.shape, size_t(d));
    nd.a[d] = x == 1 ? 0 : int(sa);
    nd.b[d] = y == 1 ? 0 : int(sb);
    sa *= x;
    sb *= y;
  }
  out.shape = *shape;
  r.place(out);
  const int count = int(numel(*shape)), op = int(node.binary);
  // The two shapes the mobile blocks are made of get their own
  // kernels: a residual add, and a per-channel gate on a feature map.
  const bool add_or_mul = node.binary == BinaryOp::kAdd || node.binary == BinaryOp::kMul;
  const bool same = add_or_mul && a.shape == bv.shape;
  const bool gate = node.binary == BinaryOp::kMul && a.shape.size() == 4 && bv.shape.size() == 4 &&
                    bv.shape[0] == a.shape[0] && bv.shape[1] == a.shape[1] && bv.shape[2] == 1 && bv.shape[3] == 1;
  const int planes = gate ? int(a.shape[0] * a.shape[1]) : 0, hw = gate ? int(a.shape[2] * a.shape[3]) : 0;
  return [=, this, &a_ref = a, &b_ref = bv, &o_ref = out](char* arena) {
    const char* x = address(a_ref, arena);
    const char* y = address(b_ref, arena);
    char* dst = address(o_ref, arena);
    if (same) {
      set_arguments(kernels_->binary_same, {argument(x), argument(y), argument(dst), argument(count), argument(op)});
      append_launch(kernels_->binary_same, {groups_for(size_t(count), 256), 1, 1});
      return;
    }
    if (gate) {
      set_arguments(kernels_->channel_scale, {argument(x), argument(y), argument(dst), argument(planes), argument(hw)});
      append_launch(kernels_->channel_scale, {groups_for(size_t(hw), 16), groups_for(size_t(planes), 16), 1});
      return;
    }
    set_arguments(kernels_->binary,
                  {argument(x), argument(y), argument(dst), argument(nd), argument(count), argument(op)});
    append_launch(kernels_->binary, {groups_for(size_t(count), 256), 1, 1});
  };
}

// One operand, element by element.
std::function<void(char*)> GraphModel::record_unary(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  Value& out = r.values[size_t(node.output)];
  Value& a = r.operand(node, 0);
  out.shape = a.shape;
  r.place(out);
  const int count = int(numel(a.shape)), op = int(node.unary);
  const float alpha = node.alpha, beta = node.beta;
  return [=, this, &a_ref = a, &o_ref = out](char* arena) {
    const char* x = address(a_ref, arena);
    char* dst = address(o_ref, arena);
    set_arguments(kernels_->unary,
                  {argument(x), argument(dst), argument(count), argument(op), argument(alpha), argument(beta)});
    append_launch(kernels_->unary, {groups_for(size_t(count), 256), 1, 1});
  };
}

// The mean of each plane.
std::function<void(char*)> GraphModel::record_global_average_pool(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  Value& out = r.values[size_t(node.output)];
  Value& a = r.operand(node, 0);
  if (a.shape.size() != 4) refuse(node, "a 4-D input, got " + shown(a.shape));
  out.shape = {a.shape[0], a.shape[1], 1, 1};
  r.place(out);
  const int planes = int(a.shape[0] * a.shape[1]), hw = int(a.shape[2] * a.shape[3]);
  // A chunk of a plane per sub-group, then the chunk sums per plane.
  // The chunk sums are floats in an arena block of either precision.
  const int chunks = int((size_t(hw) + kGapChunk - 1) / kGapChunk);
  Value sums;
  sums.shape = {int64_t(planes) * chunks * int64_t(sizeof(float) / esize_)};
  r.place(sums);
  r.release(sums);
  const size_t sums_at = sums.offset;
  return [=, this, &a_ref = a, &o_ref = out](char* arena) {
    const char* x = address(a_ref, arena);
    char* dst = address(o_ref, arena);
    const char* partial = arena + sums_at * esize_;
    set_arguments(kernels_->gap_partial,
                  {argument(x), argument(partial), argument(dst), argument(planes), argument(hw), argument(chunks)});
    append_launch(kernels_->gap_partial, {groups_for(size_t(planes) * size_t(chunks), 16), 1, 1});
    if (chunks == 1) return;
    set_arguments(kernels_->gap_finish,
                  {argument(partial), argument(dst), argument(planes), argument(hw), argument(chunks)});
    append_launch(kernels_->gap_finish, {groups_for(size_t(planes), 16), 1, 1});
  };
}

// The nearest pixel of a larger or smaller image.
std::function<void(char*)> GraphModel::record_resize(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  Value& out = r.values[size_t(node.output)];
  Value& a = r.operand(node, 0);
  if (a.shape.size() != 4) refuse(node, "a 4-D input, got " + shown(a.shape));
  float scale_h = 0, scale_w = 0;
  int oh = 0, ow = 0;
  const int ih = int(a.shape[2]), iw = int(a.shape[3]);
  if (node.inputs.size() > 3 && node.inputs[3] >= 0 && r.operand(node, 3).host && !r.operand(node, 3).ints.empty()) {
    const std::vector<int64_t>& sizes = r.operand(node, 3).ints;
    if (sizes.size() != 4) refuse(node, std::format("a resize to four sizes, got {}", sizes.size()));
    oh = int(sizes[2]);
    ow = int(sizes[3]);
    scale_h = float(oh) / float(ih);
    scale_w = float(ow) / float(iw);
  } else {
    const int at = node.inputs.at(2);
    if (at < 0) refuse(node, "a resize by constant scales");
    const IrValue& scales = ir_.values[size_t(at)];
    if (!scales.constant || scales.host || scales.shape != Shape{4}) refuse(node, "a resize by constant scales");
    scale_h = ir_.weights[scales.weights + 2];
    scale_w = ir_.weights[scales.weights + 3];
    oh = int(float(ih) * scale_h);
    ow = int(float(iw) * scale_w);
  }
  out.shape = {a.shape[0], a.shape[1], oh, ow};
  r.place(out);
  const uint32_t planes = uint32_t(a.shape[0] * a.shape[1]);
  return [=, this, &a_ref = a, &o_ref = out](char* arena) {
    const char* x = address(a_ref, arena);
    char* dst = address(o_ref, arena);
    set_arguments(kernels_->resize_nearest, {argument(x), argument(dst), argument(ih), argument(iw), argument(oh),
                                             argument(ow), argument(scale_h), argument(scale_w)});
    append_launch(kernels_->resize_nearest, {groups_for(size_t(ow), 16), groups_for(size_t(oh), 4), planes});
  };
}

// Feature maps scaled to one size, gated, and added or set side by side.
std::function<void(char*)> GraphModel::record_scale_merge(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  Value& out = r.values[size_t(node.output)];
  Value& a = r.operand(node, 0);
  // Parts of (x, gate, up factor); a merge is one part plus an upsampled addend.
  const bool merge = node.op == IrOp::kScaleMerge;
  const size_t parts = merge ? 1 : node.inputs.size() / 2;
  const Value* addend = merge && node.inputs[2] >= 0 ? &r.operand(node, 2) : nullptr;
  for (const int id : node.inputs) {
    if (id >= 0 && r.values[size_t(id)].shape.size() != 4) {
      refuse(node, "a 4-D input, got " + shown(r.values[size_t(id)].shape));
    }
  }
  // One value for each plane is repeated over the other term, as if made larger by a factor beyond every size.
  constexpr int kRepeat = 1 << 30;
  const auto single = [](const Value& v, int64_t factor) { return v.shape[2] * factor == 1 && v.shape[3] * factor == 1; };
  const bool over_addend = addend != nullptr && single(a, node.ints[0]);
  const Value& map = over_addend ? *addend : a;
  const int64_t up = node.ints[over_addend ? 1 : 0];
  MergeArgs m{};
  m.oh = int(map.shape[2] * up);
  m.ow = int(map.shape[3] * up);
  for (size_t part = 0; part < parts; ++part) m.c_total += int(r.operand(node, 2 * part).shape.at(1));
  out.shape = {a.shape[0], m.c_total, m.oh, m.ow};
  r.place(out);
  std::vector<std::function<void(char*)>> bodies;
  for (size_t part = 0; part < parts; ++part) {
    const Value& x = r.operand(node, 2 * part);
    const Value* gate = node.inputs[2 * part + 1] >= 0 ? &r.operand(node, 2 * part + 1) : nullptr;
    MergeArgs q = m;
    q.c = int(x.shape.at(1));
    q.xh = int(x.shape[2]);
    q.xw = int(x.shape[3]);
    q.fx = over_addend ? kRepeat : int(node.ints[part]);
    if (x.shape[0] != a.shape[0] || (!over_addend && (q.xh * q.fx != m.oh || q.xw * q.fx != m.ow))) {
      refuse(node,
             "parts of one size, got " + shown(x.shape) + " x" + std::to_string(q.fx) + " in " + shown(out.shape));
    }
    if (gate != nullptr && gate->shape != Shape{x.shape[0], x.shape[1], 1, 1}) {
      refuse(node, "a per-channel gate, got " + shown(gate->shape) + " for " + shown(x.shape));
    }
    q.has_s = gate != nullptr;
    if (addend != nullptr) {
      q.yh = int(addend->shape.at(2));
      q.yw = int(addend->shape.at(3));
      q.fy = single(*addend, node.ints[1]) ? kRepeat : int(node.ints[1]);
      q.has_y = 1;
      if (addend->shape[0] != x.shape[0] || addend->shape[1] != x.shape[1] ||
          (q.fy != kRepeat && (q.yh * q.fy != m.oh || q.yw * q.fy != m.ow))) {
        refuse(node, "an addend of " + shown(addend->shape) + " x" + std::to_string(node.ints[1]) + " for " +
                         shown(out.shape));
      }
    }
    const uint32_t planes = uint32_t(x.shape[0] * q.c);
    bodies.push_back([=, this, &x_ref = x, &o_ref = out](char* arena) {
      const char* xp = address(x_ref, arena);
      const char* sp = gate != nullptr ? address(*gate, arena) : xp;
      const char* yp = addend != nullptr ? address(*addend, arena) : xp;
      char* dst = address(o_ref, arena);
      set_arguments(kernels_->scale_merge, {argument(xp), argument(sp), argument(yp), argument(dst), argument(q)});
      append_launch(kernels_->scale_merge, {groups_for(size_t(q.ow), 16), groups_for(size_t(q.oh), 4), planes});
    });
    m.c_off += q.c;
  }
  return [bodies = std::move(bodies)](char* arena) {
    for (const auto& part : bodies) part(arena);
  };
}

// The axes in another order.
std::function<void(char*)> GraphModel::record_transpose(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  Value& out = r.values[size_t(node.output)];
  Value& a = r.operand(node, 0);
  const Shape& dims = a.shape;
  Shape perm = node.ints;
  if (perm.empty()) {
    for (size_t d = dims.size(); d-- > 0;) perm.push_back(int64_t(d));
  }
  if (!orders_axes(perm, dims.size()) || dims.size() > 6) {
    refuse(node, "a transpose of " + shown(dims) + " in the order " + shown(perm));
  }
  Shape in_strides(dims.size(), 1);
  for (int d = int(dims.size()) - 2; d >= 0; --d)
    in_strides[size_t(d)] = in_strides[size_t(d) + 1] * dims[size_t(d) + 1];
  Shape shape(dims.size());
  NdArgs nd{.rank = int(dims.size())};
  for (size_t d = 0; d < dims.size(); ++d) {
    shape[d] = dims[size_t(perm[d])];
    nd.dims[d] = int(shape[d]);
    nd.a[d] = int(in_strides[size_t(perm[d])]);
  }
  out.shape = shape;
  r.place(out);
  const int count = int(numel(shape));
  return [=, this, &a_ref = a, &o_ref = out](char* arena) {
    const char* x = address(a_ref, arena);
    char* dst = address(o_ref, arena);
    set_arguments(kernels_->gather_nd, {argument(x), argument(dst), argument(nd), argument(count)});
    append_launch(kernels_->gather_nd, {groups_for(size_t(count), 256), 1, 1});
  };
}

}  // namespace grparse::levelzero::graph
