// The operations with weights or matrices, recorded into a plan: convolutions
// and pools, and matrix products.  Which kernel an operation gets is decided here.
#include <algorithm>

#include "levelzero/graph_runtime_internal.h"

namespace grparse::levelzero::graph {
namespace {

struct GemmArgs {
  int m, n, k, a_g, a_m, a_k, b_g, b_k, b_n, c_g, c_m, c_n, bias_on, act;
  float alpha, beta;
};
struct XmxArgs {
  int m, cols, k, mp, kp, colsp, c_m, c_n, c_image, per_image, act;
  float alpha, beta;
};
struct PackArgs {
  int n, ci, ih, iw, oh, ow, kh, kw, sh, sw, ph, pw, k, kp, cols, colsp;
};

}  // namespace

// A convolution, a transposed one, or an average or maximum pool.
std::function<void(char*)> GraphModel::record_convolution(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  Value& out = r.values[size_t(node.output)];
  Value& a = r.operand(node, 0);
  if (a.shape.size() != 4) refuse(node, "a 4-D input, got " + shown(a.shape));
  ConvArgs c{};
  c.n = int(a.shape[0]);
  c.ci = int(a.shape[1]);
  c.ih = int(a.shape[2]);
  c.iw = int(a.shape[3]);
  c.kh = node.kernel_h;
  c.kw = node.kernel_w;
  c.sh = node.stride_h;
  c.sw = node.stride_w;
  c.ph = node.pad_h;
  c.pw = node.pad_w;
  c.groups = node.groups;
  c.act = int(node.activation);
  c.alpha = node.alpha;
  c.beta = node.beta;
  const bool pool = node.op == IrOp::kAveragePool || node.op == IrOp::kMaxPool;
  c.co = pool ? c.ci : node.out_channels;
  if (!pool) {
    const int takes = node.k / (c.kh * c.kw) * c.groups;
    if (takes != c.ci) refuse(node, std::format("an input of {} channels, got {}", takes, shown(a.shape)));
  }
  if (node.op == IrOp::kConvTranspose) {
    c.oh = c.ih * c.sh;
    c.ow = c.iw * c.sw;
    const Shape given{c.oh, c.ow};
    if (!node.ints.empty() && node.ints != given) {
      refuse(node, "an output_shape of " + shown(node.ints) + " for " + shown(given));
    }
  } else {
    // SAME gives a window to each s elements of the input, begun ones too, and pads where the last one reaches over
    // the edge.  Where that one leaves elements behind it, ONNX Runtime refuses a maximum, and a mean before version 19
    // of the operator, which is not kept here.  It starts a convolution at the first element with up to two of them
    // for SAME_UPPER and up to three for SAME_LOWER, and later with more.  A transposed convolution as wide as its
    // stride has no padding.
    const int least = pool ? 0 : node.padding == Padding::kSameUpper ? -2 : -3;
    const auto moves = [least](int size, int k, int s) {
      const int over = (size + s - 1) / s * s - s + k - size;
      return over > 0 || over < least;
    };
    if (node.padding != Padding::kWritten && (moves(c.ih, c.kh, c.sh) || moves(c.iw, c.kw, c.sw))) {
      refuse(node, "an auto_pad that pads or cuts " + shown(a.shape));
    }
    // How many windows of k fit, s apart; with ceil_mode the last one may reach over the edge, but not start behind
    // the input.  None is an empty output for an empty input, and an error for any other.
    const auto extent = [&](int size, int k, int s, int before, int after) {
      const int pads = before + after;
      int windows = std::max(size + pads - k + s + (node.ceil_mode ? s - 1 : 0), 0) / s;
      if (node.ceil_mode && windows > 0 && (windows - 1) * s >= size + before) --windows;
      if (size == 0 && windows > 0) refuse(node, std::format("a window of {} over nothing but padding", k));
      if (size != 0 && windows == 0) refuse(node, std::format("a window of {} over {}", k, size + pads));
      return windows;
    };
    c.oh = extent(c.ih, c.kh, c.sh, c.ph, node.pad_h_end);
    c.ow = extent(c.iw, c.kw, c.sw, c.pw, node.pad_w_end);
  }
  out.shape = {c.n, c.co, c.oh, c.ow};
  r.place(out);
  const size_t w = node.weights, b = node.bias;
  // The large models' dense convolutions: their terms in parallel segments (graph_runtime_more.cpp).
  if (split_sums_ && split_offsets_[index] != SIZE_MAX && !a.in_weights) {
    return record_split_convolution(r, index, c, a, out);
  }
  const bool pointwise = node.op == IrOp::kConv && c.kh == 1 && c.kw == 1 && c.sh == 1 && c.sw == 1 && c.ph == 0 &&
                         c.pw == 0 && node.pad_h_end == 0 && node.pad_w_end == 0 && c.groups == 1;
  const bool depthwise = node.op == IrOp::kConv && c.groups == c.ci && c.groups == c.co;
  // In float a pointwise convolution reads its input planes and its transposed weights in place.
  const size_t direct = !fp16_ && !split_sums_ && pointwise && !a.in_weights ? pointwise_offsets_[index] : SIZE_MAX;
  const int max_pool = node.op == IrOp::kMaxPool, include_pad = node.count_include_pad;
  // A size-keeping dense convolution over whole runs reads its input planes in place.
  const size_t planes = fp16_ && node.op == IrOp::kConv && !a.in_weights && c.oh == c.ih && c.ow == c.iw &&
                                node.pad_h_end == c.ph && node.pad_w_end == c.pw && (c.ih * c.iw) % 8 == 0
                            ? planes_offsets_[index]
                            : SIZE_MAX;
  // Its last read spans 32 planes from the last whole block of 32 channels.
  if (planes != SIZE_MAX && c.ci % 32 != 0) {
    r.arena_tail = std::max(r.arena_tail, size_t(32 - c.ci % 32) * size_t(c.ih) * size_t(c.iw));
  }
  // A dense kxk convolution with few terms an output reads them directly, in either precision.
  const bool few =
      node.op == IrOp::kConv && c.groups == 1 && planes == SIZE_MAX && c.kh * c.kw > 1 && c.ci * c.kh * c.kw <= 32;
  const size_t xmx = fp16_ && node.op == IrOp::kConv && planes == SIZE_MAX && !few ? xmx_offsets_[index] : SIZE_MAX;
  // Its odd tap offsets read a copy of the input moved down one element, free again after the node.
  const bool shifted = planes != SIZE_MAX && (c.kw > 1 || (c.kh > 1 && c.iw % 2 == 1));
  size_t shifted_offset = 0;
  if (shifted) {
    Value copy;
    copy.shape = {int64_t(numel(a.shape) + 2 * kArenaSlack)};
    r.place(copy);
    shifted_offset = copy.offset + kArenaSlack;  // room for the elements before the first
    r.release(copy);
  }
  // The XMX path repacks the input into a [terms][columns] scratch block, free again after the node.
  PackArgs pack{};
  size_t scratch_offset = 0;
  if (xmx != SIZE_MAX) {
    const int terms = c.ci * c.kh * c.kw, cols = c.n * c.oh * c.ow;
    pack = {c.n, c.ci, c.ih, c.iw, c.oh, c.ow, c.kh, c.kw, c.sh, c.sw, c.ph, c.pw,
            terms, (terms + 31) / 32 * 32, cols, (cols + 63) / 64 * 64};
    Value scratch;
    scratch.shape = {int64_t(pack.kp), int64_t(pack.colsp)};
    r.place(scratch);
    scratch_offset = scratch.offset;
    r.release(scratch);
  }
  return [=, this, &a_ref = a, &o_ref = out](char* arena) {
    const char* src = address(a_ref, arena);
    char* dst = address(o_ref, arena);
    const float* wp = weights_ + w;
    const float* bp = weights_ + b;
    const ze_group_count_t spatial{groups_for(size_t(c.ow), 16), groups_for(size_t(c.oh), 4), uint32_t(c.n * c.co)};
    if (pool) {
      set_arguments(kernels_->pool2d,
                    {argument(src), argument(dst), argument(c), argument(max_pool), argument(include_pad)});
      append_launch(kernels_->pool2d, spatial);
    } else if (few) {
      set_arguments(kernels_->conv_few_terms, {argument(src), argument(dst), argument(wp), argument(bp), argument(c)});
      append_launch(kernels_->conv_few_terms,
                    {groups_for(size_t(c.ow), 16), groups_for(size_t(c.oh), 4), uint32_t(c.n * ((c.co + 7) / 8))});
    } else if (planes != SIZE_MAX) {
      const uint16_t* wt = planes_ + planes;
      const int cip = (c.ci + 31) / 32 * 32, cop = (c.co + 15) / 16 * 16;
      const char* src1 = shifted ? arena + shifted_offset * esize_ : src;
      if (shifted) {
        const int count = c.n * c.ci * c.ih * c.iw;
        set_arguments(kernels_->shift_copy, {argument(src), argument(src1), argument(count)});
        append_launch(kernels_->shift_copy, {groups_for(size_t(count) + 32, 32 * 256), 1, 1});
      }
      set_arguments(kernels_->conv_planes_xmx, {argument(src), argument(src1), argument(dst), argument(wt),
                                                argument(bp), argument(c), argument(cip), argument(cop)});
      append_launch(kernels_->conv_planes_xmx,
                    {groups_for(size_t(c.ih) * size_t(c.iw), 128), groups_for(size_t(c.co), 16), uint32_t(c.n)});
    } else if (xmx != SIZE_MAX) {
      const uint16_t* a = xmx_ + xmx;
      const char* packed = arena + scratch_offset * esize_;
      set_arguments(kernels_->pack_patches, {argument(src), argument(packed), argument(pack)});
      append_launch(kernels_->pack_patches, {uint32_t(pack.colsp / 16), uint32_t(pack.kp / 16), 1});
      const int positions = c.oh * c.ow;
      const XmxArgs x{c.co, pack.cols, pack.k, (c.co + 63) / 64 * 64, pack.kp, pack.colsp, positions, 1,
                      (c.co - 1) * positions, positions, c.act, c.alpha, c.beta};
      set_arguments(kernels_->gemm_xmx, {argument(a), argument(packed), argument(dst), argument(bp), argument(x)});
      append_launch(kernels_->gemm_xmx, {uint32_t(pack.colsp / 64), groups_for(size_t(c.co), 64), 1});
    } else if (direct != SIZE_MAX) {
      const float* wt = pointwise_ + direct;
      const int tile = int(pointwise_tile(c.co)), cop = (c.co + tile - 1) / tile * tile;
      const ze_kernel_handle_t kernel = tile == 16   ? kernels_->conv_pointwise_16
                                        : tile == 32 ? kernels_->conv_pointwise_32
                                                     : kernels_->conv_pointwise_64;
      set_arguments(kernel, {argument(src), argument(dst), argument(wt), argument(bp), argument(c), argument(cop)});
      append_launch(kernel, {groups_for(size_t(c.ih) * size_t(c.iw), 16), groups_for(size_t(c.co), uint32_t(tile)),
                             uint32_t(c.n)});
    } else if (pointwise) {
      const int hw = c.ih * c.iw;
      GemmArgs g{c.co, hw, c.ci, 0, c.ci, 1, c.ci * hw, hw, 1, c.co * hw, hw, 1, 1, c.act, c.alpha, c.beta};
      set_arguments(kernels_->gemm, {argument(wp), argument(src), argument(dst), argument(bp), argument(g)});
      append_launch(kernels_->gemm, {groups_for(size_t(hw), 64), groups_for(size_t(c.co), 64), uint32_t(c.n)});
    } else if (depthwise) {
      set_arguments(kernels_->conv_depthwise, {argument(src), argument(dst), argument(wp), argument(bp), argument(c)});
      // Eight outputs of a row per work item (DW_R in kernels_mobile.cl).
      const size_t items = size_t(c.oh) * size_t((c.ow + 7) / 8);
      append_launch(kernels_->conv_depthwise, {groups_for(items, 16), groups_for(size_t(c.n * c.co), 4), 1});
    } else if (node.op == IrOp::kConvTranspose && c.kh == 2 && c.kw == 2 && c.sh == 2 && c.sw == 2) {
      const int tile = c.co >= 8 ? 8 : 1;
      ze_kernel_handle_t kernel = tile == 8 ? kernels_->conv_transpose2_8 : kernels_->conv_transpose2_1;
      set_arguments(kernel, {argument(src), argument(dst), argument(wp), argument(bp), argument(c)});
      append_launch(kernel, {groups_for(size_t(c.iw), 16), groups_for(size_t(c.ih), 4),
                             uint32_t(c.n * ((c.co + tile - 1) / tile))});
    } else if (node.op == IrOp::kConvTranspose) {
      set_arguments(kernels_->conv_transpose, {argument(src), argument(dst), argument(wp), argument(bp), argument(c)});
      append_launch(kernels_->conv_transpose, spatial);
    } else if (c.groups == 1) {
      set_arguments(kernels_->conv_gemm, {argument(src), argument(dst), argument(wp), argument(bp), argument(c)});
      append_launch(kernels_->conv_gemm,
                    {groups_for(size_t(c.oh) * size_t(c.ow), 64), groups_for(size_t(c.co), 64), uint32_t(c.n)});
    } else {
      set_arguments(kernels_->conv_direct, {argument(src), argument(dst), argument(wp), argument(bp), argument(c)});
      append_launch(kernels_->conv_direct,
                    {groups_for(size_t(c.ow), 16), groups_for(size_t(c.oh), 4), uint32_t(c.n * ((c.co + 7) / 8))});
    }
  };
}

// A matrix product, by a constant or by another value.
std::function<void(char*)> GraphModel::record_matmul(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  Value& out = r.values[size_t(node.output)];
  Value& a = r.operand(node, 0);
  const Value& bv = node.op == IrOp::kMatMul ? r.operand(node, 1) : a;
  if (a.shape.empty() || bv.shape.empty()) refuse(node, "a MatMul of " + shown(a.shape) + " by " + shown(bv.shape));
  const int k = int(a.shape.back());
  const int n = node.op == IrOp::kMatMulConst ? node.n : int(bv.shape.back());
  if (node.op == IrOp::kMatMulConst && k != node.k) refuse(node, "a MatMul over " + shown(a.shape));
  Shape shape = a.shape;
  shape.back() = n;
  out.shape = shape;
  r.place(out);
  const int m = int(a.shape.size() >= 2 ? a.shape[a.shape.size() - 2] : 1);
  int groups = 1;
  for (size_t d = 0; d + 2 < a.shape.size(); ++d) groups *= int(a.shape[d]);
  GemmArgs g{};
  if (node.op == IrOp::kMatMulConst) {
    g = {m * groups, n, k, 0, k, 1, 0, n, 1, 0, n, 1, 2, int(node.activation), node.alpha, node.beta};
    groups = 1;
  } else {
    if (bv.shape.size() < 2 || bv.shape.size() != a.shape.size() || bv.shape[bv.shape.size() - 2] != k ||
        !std::equal(a.shape.begin(), a.shape.end() - 2, bv.shape.begin())) {
      refuse(node, "a MatMul of " + shown(a.shape) + " by " + shown(bv.shape));
    }
    g = {m, n, k, m * k, k, 1, k * n, n, 1, m * n, n, 1, 0, 0, 0.0F, 0.0F};
  }
  const size_t w = node.weights, b = node.bias;
  const bool constant = node.op == IrOp::kMatMulConst;
  if (split_sums_ && constant && !a.in_weights) {
    return record_split_matmul(r, index, g.m, a, out);
  }
  const size_t xmx = fp16_ && constant ? xmx_offsets_[index] : SIZE_MAX;
  const int kp = (g.k + 31) / 32 * 32, colsp = (g.m + 63) / 64 * 64;
  size_t scratch_offset = 0;
  if (xmx != SIZE_MAX) {
    Value scratch;
    scratch.shape = {int64_t(kp), int64_t(colsp)};
    r.place(scratch);
    scratch_offset = scratch.offset;
    r.release(scratch);
  }
  return [=, this, &a_ref = a, &b_ref = bv, &o_ref = out](char* arena) {
    const char* left = address(a_ref, arena);
    const char* right = constant ? reinterpret_cast<const char*>(weights_ + w) : address(b_ref, arena);
    char* dst = address(o_ref, arena);
    const float* bp = weights_ + b;
    if (xmx != SIZE_MAX) {
      const uint16_t* a = xmx_ + xmx;
      const char* packed = arena + scratch_offset * esize_;
      set_arguments(kernels_->pack_tokens,
                    {argument(left), argument(packed), argument(g.m), argument(g.k), argument(kp), argument(colsp)});
      append_launch(kernels_->pack_tokens, {uint32_t(colsp / 16), uint32_t(kp / 16), 1});
      const XmxArgs x{g.n, g.m, g.k, (g.n + 63) / 64 * 64, kp, colsp, 1, g.n, 0, 1 << 30, g.act, g.alpha, g.beta};
      set_arguments(kernels_->gemm_xmx, {argument(a), argument(packed), argument(dst), argument(bp), argument(x)});
      append_launch(kernels_->gemm_xmx, {uint32_t(colsp / 64), groups_for(size_t(g.n), 64), 1});
      return;
    }
    set_arguments(kernels_->gemm, {argument(left), argument(right), argument(dst), argument(bp), argument(g)});
    append_launch(kernels_->gemm, {groups_for(size_t(g.n), 64), groups_for(size_t(g.m), 64), uint32_t(groups)});
  };
}

}  // namespace grparse::levelzero::graph
