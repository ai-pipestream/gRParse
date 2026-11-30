// Kernels for a query-based detector (the layout model): the sampling of its
// deformable attention, the selection of its queries, and the reductions
// around them.  Built after graph_kernels.cl in the same module: nd_t and
// nd_offsets come from there, `real`, RLOAD and RSTORE from kernels_real.h.
// Indices are whole numbers held in `real`, which the runtime only allows in
// the float module (IrGraph::integers).
//
// Sums here are taken as ONNX Runtime's CPU kernels take them, one product
// and one sum at a time: a contracted multiply-add would round differently.
#pragma OPENCL FP_CONTRACT OFF

typedef struct {
  int n, c, ih, iw, oh, ow;
} grid_t;

// GridSample, bilinear, zero padding, align_corners 0.  in [n][c][ih][iw],
// grid [n][oh][ow][2] of (x, y) in [-1, 1], out [n][c][oh][ow].  A work item
// takes one output position of one image and every channel of it: the four
// neighbours and their weights are the same for all channels.
__kernel void grid_sample(__global const real* in, __global const real* grid, __global real* out, grid_t p) {
  const int positions = p.oh * p.ow;
  const int at = get_global_id(0);
  if (at >= p.n * positions) return;
  const int image = at / positions, q = at - image * positions;
  const float gx = RLOAD(grid, (size_t)at * 2), gy = RLOAD(grid, (size_t)at * 2 + 1);
  const float x = ((gx + 1.0f) * (float)p.iw - 1.0f) / 2.0f;
  const float y = ((gy + 1.0f) * (float)p.ih - 1.0f) / 2.0f;
  const float x1 = floor(x), y1 = floor(y), x2 = x1 + 1.0f, y2 = y1 + 1.0f;
  const float dx2 = x2 - x, dx1 = x - x1, dy2 = y2 - y, dy1 = y - y1;
  const int ix1 = (int)x1, iy1 = (int)y1, ix2 = ix1 + 1, iy2 = iy1 + 1;
  const int in_x1 = ix1 >= 0 && ix1 < p.iw, in_x2 = ix2 >= 0 && ix2 < p.iw;
  const int in_y1 = iy1 >= 0 && iy1 < p.ih, in_y2 = iy2 >= 0 && iy2 < p.ih;
  const size_t plane = (size_t)p.ih * p.iw;
  __global const real* src = in + (size_t)image * p.c * plane;
  __global real* dst = out + (size_t)image * p.c * positions + q;
  for (int c = 0; c < p.c; ++c, src += plane, dst += positions) {
    const float p11 = in_y1 && in_x1 ? RLOAD(src, iy1 * p.iw + ix1) : 0.0f;
    const float p12 = in_y1 && in_x2 ? RLOAD(src, iy1 * p.iw + ix2) : 0.0f;
    const float p21 = in_y2 && in_x1 ? RLOAD(src, iy2 * p.iw + ix1) : 0.0f;
    const float p22 = in_y2 && in_x2 ? RLOAD(src, iy2 * p.iw + ix2) : 0.0f;
    RSTORE(dst, 0, dy2 * (dx2 * p11 + dx1 * p12) + dy1 * (dx2 * p21 + dx1 * p22));
  }
}

// The k largest of each row of n values, largest first, the earlier of two
// equal values first: an element's place is the number of elements that come
// before it, so each work item places one element and none of them sorts.
// out [rows][k] holds the values, or with want_index their columns.
__kernel void topk_rows(__global const real* in, __global real* out, int n, int k, int want_index) {
  const int i = get_global_id(0);
  if (i >= n) return;
  // One row a group along the second dimension: the group's id, so the row is known to be shared.
  __global const real* row = in + (size_t)get_group_id(1) * n;
  const float v = RLOAD(row, i);
  int before = 0, j = 0;
#ifndef GRAPH_FP16
  // Sixteen of the row at a time, one load the work items share.
  int16 counted = (int16)(0);
  for (; j + 16 <= n; j += 16) {
    const float16 u = vload16(0, row + j);
    const int16 at = (int16)(j) + (int16)(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    counted -= (u > (float16)(v)) | ((u == (float16)(v)) & (at < (int16)(i)));
  }
  const int8 eight = counted.lo + counted.hi;
  const int4 four = eight.lo + eight.hi;
  before = four.s0 + four.s1 + four.s2 + four.s3;
#endif
  for (; j < n; ++j) {
    const float u = RLOAD(row, j);
    before += u > v || (u == v && j < i);
  }
  if (before < k) RSTORE(out, (size_t)get_group_id(1) * k + before, want_index ? (float)i : v);
}

// GatherElements: out[i] = data[the same place as i, but indices[i] along
// the axis].  s.a holds data's strides per output axis, zero at the axis;
// axis_stride and axis_size are data's along it.
__kernel void gather_elements(__global const real* data, __global const real* indices, __global real* out, nd_t s,
                              int count, int axis_stride, int axis_size) {
  const int index = get_global_id(0);
  if (index >= count) return;
  int ia, ib;
  nd_offsets(&s, index, &ia, &ib);
  int along = (int)RLOAD(indices, index);
  if (along < 0) along += axis_size;
  out[index] = data[ia + clamp(along, 0, axis_size - 1) * axis_stride];
}

// Each row of `cols` values to one: op 0 their mean, 1 their sum, 2 their
// largest, taken in order.  One work item a row, for the short rows a
// detector reduces (a query's sampling points, an anchor's class scores).
__kernel void row_reduce(__global const real* in, __global real* out, int rows, int cols, int op) {
  const int r = get_global_id(0);
  if (r >= rows) return;
  __global const real* row = in + (size_t)r * cols;
  float acc = RLOAD(row, 0);
  for (int c = 1; c < cols; ++c) {
    const float v = RLOAD(row, c);
    acc = op == 2 ? fmax(acc, v) : acc + v;
  }
  RSTORE(out, r, op == 0 ? acc / (float)cols : acc);
}
