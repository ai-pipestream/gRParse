// Dense convolutions and linear layers in float for the large vision models
// (the layout detector, the figure classifier), GraphOptions::split_sums.
// Built after graph_kernels.cl: conv_t and activate() come from there.
//
// conv_planes: stride 1, output the size of the input, any kernel size, a
// pointwise one included.  As in kernels_pointwise.cl, a sub-group takes 16 neighbouring pixels of
// one image, a lane each, and a tile of output channels, and reads the input
// where it lies: for a kernel tap, the pixels the 16 outputs read are 16
// neighbours too (the same run, moved by the tap's offset), so one block
// read gives every lane its term.  A lane whose tap falls outside the image,
// where the moved run wraps to the next row or leaves the plane, adds zero.
// The weights come as wt[ci][tap][co padded to the tile], one run per term
// that the whole sub-group shares.
//
// What bounds a layer here is not the arithmetic but how long one sub-group
// takes to walk its terms one after another: 2048 input channels are 2048
// reads in a row while most of the GPU idles.  So the terms are cut into
// `segments` runs of input channels, each summed by a sub-group of its own
// into a partial plane, and conv_segments_sum adds a pixel's partial sums,
// the bias and the activation.  With one segment the kernel finishes the
// output itself.  The sum is taken in another order than ONNX Runtime's, as
// any blocked sum is; it stays a float sum of float products.
//
// A moved run reads up to 15 elements before or after its plane (another
// plane, another image, or the arena's slack) into lanes that add zero.
#ifndef GRAPH_FP16
__attribute__((overloadable)) uint intel_sub_group_block_read(const __global uint* p);
__attribute__((overloadable)) void intel_sub_group_block_write(__global uint* p, uint v);

#define CONV_PLANES(NAME, TILE)                                                                  \
  __kernel __attribute__((intel_reqd_sub_group_size(16)))                                        \
  void NAME(__global const float* in, __global float* out, __global const float* wt,             \
            __global const float* bias, conv_t p, int cop, int segments) {                       \
    const int lane = get_sub_group_local_id();                                                   \
    const int first = get_group_id(0) * 16, pixel = first + lane;                                \
    const int o0 = get_group_id(1) * (TILE);                                                     \
    const int image = get_group_id(2) / segments, segment = get_group_id(2) % segments;          \
    const int pixels = p.ih * p.iw, taps = p.kh * p.kw;                                          \
    const int c0 = (int)((long)p.ci * segment / segments);                                       \
    const int c1 = (int)((long)p.ci * (segment + 1) / segments);                                 \
    const int y = pixel / p.iw, x = pixel - y * p.iw;                                            \
    in += (size_t)image * p.ci * pixels + first;                                                 \
    out += ((size_t)get_group_id(2) * p.co + o0) * pixels + first;                               \
    wt += o0;                                                                                    \
    float16 acc[(TILE) / 16];                                                                    \
    __attribute__((opencl_unroll_hint)) for (int j = 0; j < (TILE) / 16; ++j) acc[j] = (float16)(0.0f); \
    for (int tap = 0; tap < taps; ++tap) {                                                       \
      const int dy = tap / p.kw - p.ph, dx = tap % p.kw - p.pw;                                  \
      const int inside = pixel < pixels && y + dy >= 0 && y + dy < p.ih && x + dx >= 0 && x + dx < p.iw; \
      if (!sub_group_any(inside)) continue;                                                      \
      __global const float* from = in + dy * p.iw + dx;                                          \
      __global const float* w = wt + (size_t)tap * cop;                                          \
      for (int ci = c0; ci < c1; ++ci) {                                                         \
        const float read = as_float(intel_sub_group_block_read((__global const uint*)(from + (size_t)ci * pixels))); \
        const float term = inside ? read : 0.0f;                                                 \
        __attribute__((opencl_unroll_hint)) for (int j = 0; j < (TILE) / 16; ++j)                \
            acc[j] = fma(vload16(j, w + (size_t)ci * taps * cop), (float16)(term), acc[j]);      \
      }                                                                                          \
    }                                                                                            \
    float sums[TILE];                                                                            \
    __attribute__((opencl_unroll_hint)) for (int j = 0; j < (TILE) / 16; ++j) vstore16(acc[j], j, sums); \
    const bool whole = first + 16 <= pixels;                                                     \
    for (int j = 0; j < (TILE) && o0 + j < p.co; ++j) {                                          \
      const float v = segments > 1 ? sums[j] : activate(sums[j] + bias[o0 + j], p.act, p.alpha, p.beta); \
      __global float* to = out + (size_t)j * pixels;                                             \
      if (whole) {                                                                               \
        intel_sub_group_block_write((__global uint*)to, as_uint(v));                             \
      } else if (pixel < pixels) {                                                               \
        to[lane] = v;                                                                            \
      }                                                                                          \
    }                                                                                            \
  }

CONV_PLANES(conv_planes_16, 16)
CONV_PLANES(conv_planes_32, 32)
CONV_PLANES(conv_planes_64, 64)

// conv_rows2: the same at a horizontal stride of 2 (any vertical one, any
// padding).  The 16 outputs of a sub-group lie in one output row, and for a
// tap they read every second input of a row: each lane loads its own, a
// lane outside the image the row's nearest and adds zero.  A row's last
// sub-group may hold fewer than 16 outputs.
#define CONV_ROWS2(NAME, TILE)                                                                   \
  __kernel __attribute__((intel_reqd_sub_group_size(16)))                                        \
  void NAME(__global const float* in, __global float* out, __global const float* wt,             \
            __global const float* bias, conv_t p, int cop, int segments) {                       \
    const int lane = get_sub_group_local_id();                                                   \
    const int runs = (p.ow + 15) / 16;                                                           \
    const int oy = get_group_id(0) / runs, ox0 = (get_group_id(0) - oy * runs) * 16, ox = ox0 + lane; \
    const int o0 = get_group_id(1) * (TILE);                                                     \
    const int image = get_group_id(2) / segments, segment = get_group_id(2) % segments;          \
    const int in_pixels = p.ih * p.iw, out_pixels = p.oh * p.ow, taps = p.kh * p.kw;             \
    const int c0 = (int)((long)p.ci * segment / segments);                                       \
    const int c1 = (int)((long)p.ci * (segment + 1) / segments);                                 \
    in += (size_t)image * p.ci * in_pixels;                                                      \
    out += ((size_t)get_group_id(2) * p.co + o0) * out_pixels + (size_t)oy * p.ow + ox0;         \
    wt += o0;                                                                                    \
    float16 acc[(TILE) / 16];                                                                    \
    __attribute__((opencl_unroll_hint)) for (int j = 0; j < (TILE) / 16; ++j) acc[j] = (float16)(0.0f); \
    for (int tap = 0; tap < taps; ++tap) {                                                       \
      const int sy = oy * p.sh - p.ph + tap / p.kw;                                              \
      const int sx0 = ox0 * 2 - p.pw + tap % p.kw, sx = sx0 + 2 * lane;                          \
      const int inside = ox < p.ow && sx >= 0 && sx < p.iw;                                      \
      if (sy < 0 || sy >= p.ih || !sub_group_any(inside)) continue;                              \
      __global const float* from = in + (size_t)sy * p.iw + clamp(sx, 0, p.iw - 1);              \
      __global const float* w = wt + (size_t)tap * cop;                                          \
      for (int ci = c0; ci < c1; ++ci) {                                                         \
        const float term = inside ? from[(size_t)ci * in_pixels] : 0.0f;                         \
        __attribute__((opencl_unroll_hint)) for (int j = 0; j < (TILE) / 16; ++j)                \
            acc[j] = fma(vload16(j, w + (size_t)ci * taps * cop), (float16)(term), acc[j]);      \
      }                                                                                          \
    }                                                                                            \
    float sums[TILE];                                                                            \
    __attribute__((opencl_unroll_hint)) for (int j = 0; j < (TILE) / 16; ++j) vstore16(acc[j], j, sums); \
    const bool whole = ox0 + 16 <= p.ow;                                                         \
    for (int j = 0; j < (TILE) && o0 + j < p.co; ++j) {                                          \
      const float v = segments > 1 ? sums[j] : activate(sums[j] + bias[o0 + j], p.act, p.alpha, p.beta); \
      __global float* to = out + (size_t)j * out_pixels;                                         \
      if (whole) {                                                                               \
        intel_sub_group_block_write((__global uint*)to, as_uint(v));                             \
      } else if (ox < p.ow) {                                                                    \
        to[lane] = v;                                                                            \
      }                                                                                          \
    }                                                                                            \
  }

CONV_ROWS2(conv_rows2_16, 16)
CONV_ROWS2(conv_rows2_32, 32)
CONV_ROWS2(conv_rows2_64, 64)

// out[image][co][pixel] = activation(bias[co] + the sum over segments of
// partial[image][segment][co][pixel]), 16 pixels a sub-group.
__kernel __attribute__((intel_reqd_sub_group_size(16)))
void conv_segments_sum(__global const float* partial, __global float* out, __global const float* bias, conv_t p,
                       int pixels, int segments) {
  const int lane = get_sub_group_local_id();
  const int first = get_group_id(0) * 16, co = get_group_id(1), image = get_group_id(2);
  __global const float* from = partial + ((size_t)image * segments * p.co + co) * pixels + first;
  float acc = 0.0f;
  for (int s = 0; s < segments; ++s) {
    acc += as_float(intel_sub_group_block_read((__global const uint*)(from + (size_t)s * p.co * pixels)));
  }
  const float v = activate(acc + bias[co], p.act, p.alpha, p.beta);
  __global float* to = out + ((size_t)image * p.co + co) * pixels + first;
  if (first + 16 <= pixels) {
    intel_sub_group_block_write((__global uint*)to, as_uint(v));
  } else if (first + lane < pixels) {
    to[lane] = v;
  }
}

// matmul_tokens: C[t][n] = activation(sum over k of X[t][k] W[k][n] +
// bias[n]) for a constant W, the linear layers of a transformer.  A
// sub-group takes 16 neighbouring tokens, a lane each, and a tile of
// outputs; a term's weights for the tile are one run of W as the model
// stores it.  The terms are cut into segments as a convolution's are, the
// partial sums [segment][t][n].  The last tile reads up to 63 floats past a
// row of W, into the next row or the weight block's slack.
typedef struct {
  int tokens, k, n, segments, act;
  float alpha, beta;
} tokens_t;

#define MATMUL_TOKENS(NAME, TILE)                                                                \
  __kernel __attribute__((intel_reqd_sub_group_size(16)))                                        \
  void NAME(__global const float* x, __global float* out, __global const float* w,               \
            __global const float* bias, tokens_t p) {                                            \
    const int token = get_group_id(0) * 16 + get_sub_group_local_id();                           \
    const int o0 = get_group_id(1) * (TILE), segment = get_group_id(2);                          \
    const int k0 = (int)((long)p.k * segment / p.segments);                                      \
    const int k1 = (int)((long)p.k * (segment + 1) / p.segments);                                \
    __global const float* row = x + (size_t)min(token, p.tokens - 1) * p.k;                      \
    w += o0;                                                                                     \
    float16 acc[(TILE) / 16];                                                                    \
    __attribute__((opencl_unroll_hint)) for (int j = 0; j < (TILE) / 16; ++j) acc[j] = (float16)(0.0f); \
    for (int k = k0; k < k1; ++k) {                                                              \
      const float term = row[k];                                                                 \
      __attribute__((opencl_unroll_hint)) for (int j = 0; j < (TILE) / 16; ++j)                  \
          acc[j] = fma(vload16(j, w + (size_t)k * p.n), (float16)(term), acc[j]);                \
    }                                                                                            \
    if (token >= p.tokens) return;                                                               \
    float sums[TILE];                                                                            \
    __attribute__((opencl_unroll_hint)) for (int j = 0; j < (TILE) / 16; ++j) vstore16(acc[j], j, sums); \
    __global float* to = out + ((size_t)segment * p.tokens + token) * p.n + o0;                  \
    for (int j = 0; j < (TILE) && o0 + j < p.n; ++j) {                                           \
      to[j] = p.segments > 1 ? sums[j] : activate(sums[j] + bias[o0 + j], p.act, p.alpha, p.beta); \
    }                                                                                            \
  }

MATMUL_TOKENS(matmul_tokens_16, 16)
MATMUL_TOKENS(matmul_tokens_32, 32)
MATMUL_TOKENS(matmul_tokens_64, 64)

// out[t][n] = activation(bias[n] + the sum over segments of partial[segment][t][n]).
__kernel void matmul_segments_sum(__global const float* partial, __global float* out, __global const float* bias,
                                  tokens_t p) {
  const int index = get_global_id(0), count = p.tokens * p.n;
  if (index >= count) return;
  float acc = 0.0f;
  for (int s = 0; s < p.segments; ++s) acc += partial[(size_t)s * count + index];
  out[index] = activate(acc + bias[index % p.n], p.act, p.alpha, p.beta);
}
#endif
