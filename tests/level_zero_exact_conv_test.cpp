// Every convolution kernel of the Level Zero graph runtime on convolutions
// whose answer has one right value in every bit: single-Conv models with
// weights in -1..1, biases in -4..4 and inputs in -2..2, so each sum is a
// small integer, exact in float and in half whatever order a kernel adds
// in, and the output must equal a plain loop's.  A tolerance hides a kernel
// that reads a neighbouring element or a stale one; this does not, which is
// how the block read's even-element and pitch rules were found
// (src/levelzero/kernels_detector.cl).  The cases cover what the dispatch
// tells apart: dense 1x1, 3x3 and 5x5, the few-term first layer, strides,
// depthwise, planes that are and are not multiples of 8 and of 32, odd
// planes, channel counts that are not multiples of 32, batches.  Each model
// runs in float and in half with poison_arena on.  A second set puts each
// activation the lowering fuses into a convolution (Relu, HardSigmoid,
// Sigmoid, the HardSwish operator, the HardSwish and Swish patterns) after
// each kind of convolution, so every kernel's epilogue is held to the
// activation's definition; those compare within rounding, the sums under
// them still being exact.  Last, operations on shapes they do not take
// have to be refused by name, and rare ones they do take (no elements, a
// single number, a window over the edge) to give the right shape and
// values.  Needs an Intel GPU and no model file (skip 77 without the GPU).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

#include "levelzero/device.h"
#include "levelzero/graph_runtime.h"
#include "support/onnx_bytes.h"

namespace {

namespace fs = std::filesystem;
namespace lz = grparse::levelzero;
namespace onnx = grparse_test::onnx;

struct Case {
  int ci, co, kernel, height, width, stride = 1, groups = 1;
};

const Case kCases[] = {
    // Dense, stride 1, size-keeping: the plane path where the plane is a multiple of 8 (FP16), packed otherwise.
    {96, 24, 3, 40, 52},  {96, 24, 3, 64, 80},  {24, 24, 3, 8, 12},  {40, 16, 1, 16, 30},  {33, 9, 3, 32, 31},
    {64, 70, 5, 16, 18},  {96, 24, 3, 216, 168}, {8, 8, 3, 2, 16},    {120, 64, 1, 6, 602}, {64, 48, 1, 3, 602},
    {96, 24, 3, 6, 602},  {40, 16, 3, 5, 22},   {48, 40, 1, 3, 301}, {24, 8, 3, 7, 10},    {200, 72, 1, 12, 301},
    {32, 16, 1, 4, 6},    {32, 16, 1, 16, 3},   {32, 16, 1, 16, 5},  {64, 16, 3, 16, 6},   {32, 16, 1, 2, 4},
    {32, 16, 1, 2, 2},    {120, 64, 1, 6, 604}, {96, 24, 3, 6, 604}, {40, 24, 3, 9, 8},
    // First-layer shapes and strides.
    {3, 8, 3, 64, 48, 2},  {3, 16, 3, 61, 31, 2}, {16, 24, 3, 31, 61, 2}, {64, 32, 1, 61, 31}, {40, 24, 1, 31, 31, 2},
    // Depthwise, even and odd planes.
    {40, 40, 3, 61, 31, 1, 40},  {40, 40, 5, 61, 31, 2, 40}, {72, 72, 5, 31, 61, 2, 72}, {24, 24, 3, 48, 40, 2, 24},
    {96, 96, 5, 16, 30, 1, 96},  {120, 120, 3, 7, 9, 1, 120}, {16, 16, 3, 122, 122, 2, 16}, {8, 8, 5, 5, 5, 1, 8},
    // Grouped: 2, 4, 12 and 8 outputs a group, and two for each channel.
    {8, 4, 3, 9, 7, 1, 2}, {6, 12, 3, 18, 5, 2, 3}, {4, 24, 1, 5, 17, 1, 2}, {16, 32, 3, 10, 12, 1, 4},
    {24, 48, 3, 11, 6, 1, 24},
};

// One of each kind of convolution the dispatch tells apart, small enough
// that the sums stay where the activations are not flat.
const Case kActivated[] = {
    {16, 16, 3, 12, 10, 1, 16}, {24, 24, 5, 17, 13, 2, 24}, {32, 16, 1, 8, 12}, {24, 8, 1, 5, 7},
    {32, 16, 3, 8, 8},          {3, 8, 3, 16, 12, 2},       {40, 8, 3, 5, 7},
};

enum class Activation { kNone, kRelu, kHardSigmoid, kSigmoid, kHardSwishOp, kHardSwishPattern, kSwishPattern };
const Activation kActivations[] = {Activation::kRelu,        Activation::kHardSigmoid,      Activation::kSigmoid,
                                   Activation::kHardSwishOp, Activation::kHardSwishPattern, Activation::kSwishPattern};
const char* name_of(Activation a) {
  const char* names[] = {"none", "Relu", "HardSigmoid", "Sigmoid", "HardSwish", "HardSwish pattern", "Swish pattern"};
  return names[static_cast<int>(a)];
}

double activated(double x, Activation a) {
  switch (a) {
    case Activation::kRelu: return std::max(x, 0.0);
    case Activation::kHardSigmoid: return std::clamp(0.2 * x + 0.5, 0.0, 1.0);
    case Activation::kSigmoid: return 1.0 / (1.0 + std::exp(-x));
    case Activation::kHardSwishOp:
    case Activation::kHardSwishPattern: return x * std::clamp(x + 3.0, 0.0, 6.0) / 6.0;
    case Activation::kSwishPattern: return x / (1.0 + std::exp(-x));
    default: return x;
  }
}

struct Conv {
  Case shape;
  std::vector<float> weights, bias;  // [co][ci / groups][k][k], [co]
  Activation activation = Activation::kNone;
};

int out_extent(int size, const Case& c) { return (size + 2 * (c.kernel / 2) - c.kernel) / c.stride + 1; }

// The convolution as ONNX defines it, in integers.
std::vector<float> reference(const Conv& conv, const std::vector<float>& input, int batch) {
  const Case& c = conv.shape;
  const int oh = out_extent(c.height, c), ow = out_extent(c.width, c), pad = c.kernel / 2;
  const int cig = c.ci / c.groups, cog = c.co / c.groups;
  std::vector<float> out(static_cast<size_t>(batch) * c.co * oh * ow);
  for (int n = 0; n < batch; ++n) {
    for (int o = 0; o < c.co; ++o) {
      const int group = o / cog;
      for (int y = 0; y < oh; ++y) {
        for (int x = 0; x < ow; ++x) {
          long sum = static_cast<long>(conv.bias[static_cast<size_t>(o)]);
          for (int i = 0; i < cig; ++i) {
            const float* plane = input.data() + (static_cast<size_t>(n) * c.ci + group * cig + i) * c.height * c.width;
            const float* taps = conv.weights.data() + (static_cast<size_t>(o) * cig + i) * c.kernel * c.kernel;
            for (int ky = 0; ky < c.kernel; ++ky) {
              const int sy = y * c.stride - pad + ky;
              if (sy < 0 || sy >= c.height) continue;
              for (int kx = 0; kx < c.kernel; ++kx) {
                const int sx = x * c.stride - pad + kx;
                if (sx < 0 || sx >= c.width) continue;
                sum += static_cast<long>(taps[ky * c.kernel + kx]) * static_cast<long>(plane[sy * c.width + sx]);
              }
            }
          }
          out[((static_cast<size_t>(n) * c.co + o) * oh + y) * ow + x] =
              static_cast<float>(activated(static_cast<double>(sum), conv.activation));
        }
      }
    }
  }
  return out;
}

fs::path write_model(const Conv& conv) {
  const Case& c = conv.shape;
  const int64_t k = c.kernel, pad = c.kernel / 2;
  // The convolution writes "c"; the activation's nodes, as Paddle exports them, turn it into "y".
  std::vector<std::string> nodes{onnx::node("Conv", {"x", "w", "b"}, conv.activation == Activation::kNone ? "y" : "c",
                                            {onnx::ints_attribute("kernel_shape", {k, k}),
                                             onnx::ints_attribute("pads", {pad, pad, pad, pad}),
                                             onnx::ints_attribute("strides", {c.stride, c.stride}),
                                             onnx::int_attribute("group", c.groups)})};
  std::vector<std::string> tensors{onnx::float_tensor("w", {c.co, c.ci / c.groups, k, k}, conv.weights),
                                   onnx::float_tensor("b", {c.co}, conv.bias)};
  const auto scalar = [&tensors](const std::string& name, float value) {
    tensors.push_back(onnx::float_tensor(name, {}, {value}));
    return name;
  };
  switch (conv.activation) {
    case Activation::kNone: break;
    case Activation::kRelu: nodes.push_back(onnx::node("Relu", {"c"}, "y")); break;
    case Activation::kSigmoid: nodes.push_back(onnx::node("Sigmoid", {"c"}, "y")); break;
    case Activation::kHardSwishOp: nodes.push_back(onnx::node("HardSwish", {"c"}, "y")); break;
    case Activation::kHardSigmoid:
      nodes.push_back(onnx::node("HardSigmoid", {"c"}, "y",
                                 {onnx::float_attribute("alpha", 0.2F), onnx::float_attribute("beta", 0.5F)}));
      break;
    case Activation::kHardSwishPattern:
      nodes.push_back(onnx::node("Add", {"c", scalar("three", 3.0F)}, "shifted"));
      nodes.push_back(onnx::node("Clip", {"shifted", scalar("zero", 0.0F), scalar("six", 6.0F)}, "clipped"));
      nodes.push_back(onnx::node("Mul", {"c", "clipped"}, "scaled"));
      nodes.push_back(onnx::node("Div", {"scaled", scalar("sixth", 6.0F)}, "y"));
      break;
    case Activation::kSwishPattern:
      nodes.push_back(onnx::node("Mul", {"c", scalar("one", 1.0F)}, "same"));
      nodes.push_back(onnx::node("Sigmoid", {"same"}, "gate"));
      nodes.push_back(onnx::node("Mul", {"c", "gate"}, "y"));
      break;
  }
  const std::string bytes = onnx::model(nodes, tensors, {"x"}, {"y"});
  const fs::path path = fs::temp_directory_path() / std::format("grparse-exact-conv-{}.onnx", ::getpid());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  out.close();
  if (!out.good()) throw std::runtime_error("cannot write " + path.string());
  return path;
}

std::string named(const Conv& conv, int batch, bool fp16) {
  const Case& c = conv.shape;
  return std::format("ci {} co {} kernel {} stride {} groups {} on {}x{}, activation {}, {}{}", c.ci, c.co, c.kernel,
                     c.stride, c.groups, c.height, c.width, name_of(conv.activation),
                     batch > 0 ? std::format("batch {}, ", batch) : "", fp16 ? "half" : "float");
}

// Whether `got` is `want`: the same value where no activation follows (so
// -0 is 0 and NaN is nothing), within the store's rounding where one does.
bool matches(float got, float want, const Conv& conv, bool fp16) {
  if (conv.activation == Activation::kNone) return got == want;
  const float tolerance = fp16 ? 1e-3F : 2e-6F;
  return std::abs(got - want) <= tolerance * std::max(1.0F, std::abs(want));
}

// An operation on a shape it does not take, and what is said about it. `number` squeezes the input to a single
// number first.
struct Misfit {
  std::string_view refusal;
  std::vector<int64_t> input;
  lz::graph::IrNode node;
  bool number = false;
  bool reduce_rows = false;
};

const std::vector<Misfit>& misfits() {
  using lz::graph::IrOp;
  using enum lz::graph::Padding;
  static const std::vector<Misfit> all = {
      {"a MatMul of [] by []", {1, 1}, {.op = IrOp::kMatMulConst, .inputs = {1}, .k = 1, .n = 4}, true},
      {"a MatMul of [] by []", {1, 1}, {.op = IrOp::kMatMul, .inputs = {1, 1}}, true},
      {"rows of a last axis, got []", {1, 1}, {.op = IrOp::kSoftmax, .inputs = {1}, .axis = -1}, true},
      {"rows of a last axis, got []", {1, 1}, {.op = IrOp::kLayerNorm, .inputs = {1}}, true},
      {"rows of a last axis, got []", {1, 1}, {.op = IrOp::kReduceMean, .inputs = {1}, .ints = {-1}}, true},
      {"a Concat along an axis of []", {1, 1}, {.op = IrOp::kHost, .onnx_op = "Concat", .inputs = {1, 1}}, true},
      {"rows of a last axis, got []", {1, 1}, {.op = IrOp::kUnary, .inputs = {1}}, true, true},
      {"a MatMul of [33] by [33]", {33}, {.op = IrOp::kMatMul, .inputs = {0, 0}}},
      {"rows of a last axis, got [2,0]", {2, 0}, {.op = IrOp::kSoftmax, .inputs = {0}, .axis = -1}},
      {"rows of a last axis, got [2,0]", {2, 0}, {.op = IrOp::kReduce, .inputs = {0}, .ints = {-1}}},
      {"a 4-D input, got [2,3,4]", {2, 3, 4}, {.op = IrOp::kGlobalAveragePool, .inputs = {0}}},
      {"a 4-D input, got [2,3,4]", {2, 3, 4}, {.op = IrOp::kResize, .inputs = {0, -1, 2}}},
      {"a resize to four sizes, got 2", {1, 2, 4, 4}, {.op = IrOp::kResize, .inputs = {0, -1, -1, 5}}},
      {"a resize by constant scales", {1, 2, 4, 4}, {.op = IrOp::kResize, .inputs = {0, -1, -1}}},
      {"a MatMul of [2,4,4] by [1,4,4]", {2, 4, 4}, {.op = IrOp::kMatMul, .inputs = {0, 6}}},
      {"more than six dimensions",
       {4, 1, 1, 2, 1, 1, 4},
       {.op = IrOp::kHost, .onnx_op = "Slice", .inputs = {0, 4, 5}}},
      {"axis 1 of [33]", {33}, {.op = IrOp::kHost, .onnx_op = "Slice", .inputs = {0, 4, 5}}},
      {"a start, an end, an axis and a step for each cut", {2, 4},
       {.op = IrOp::kHost, .onnx_op = "Slice", .inputs = {0, 4, 7}}},
      {"a start, an end, an axis and a step for each cut", {2, 4},
       {.op = IrOp::kHost, .onnx_op = "Slice", .inputs = {0, 4, 5, 7}}},
      {"a start, an end, an axis and a step for each cut", {2, 4},
       {.op = IrOp::kHost, .onnx_op = "Slice", .inputs = {0, 4, 5, -1, 9}}},
      {"reshape of [4] to [-2,-2]", {4}, {.op = IrOp::kHost, .onnx_op = "Reshape", .inputs = {0, 10}}},
      {"reshape of [2] to [0,0]", {2}, {.op = IrOp::kHost, .onnx_op = "Reshape", .inputs = {0, 4}}},
      {"reshape of [2,2] to [0,0]", {2, 2}, {.op = IrOp::kHost, .onnx_op = "Reshape", .inputs = {0, 4}, .n = 1}},
      {"elements [1,1] of 1", {2}, {.op = IrOp::kHost, .onnx_op = "Gather", .inputs = {7, 5}}},
      {"elements [-2,-2] of 1", {2}, {.op = IrOp::kHost, .onnx_op = "Gather", .inputs = {7, 10}}},
      {"parts of 4 elements in all for axis 1 of [2,8]", {2, 8},
       {.op = IrOp::kSlice, .inputs = {0}, .ints = {1, 2, 2, 4}}},
      {"axes [5] of [2,4]", {2, 4}, {.op = IrOp::kHost, .onnx_op = "Squeeze", .inputs = {0}, .ints = {5}}},
      {"axes [-3] of [1,4]", {1, 4}, {.op = IrOp::kHost, .onnx_op = "Squeeze", .inputs = {0}, .ints = {-3}}},
      {"axes [0] of [2,4]", {2, 4}, {.op = IrOp::kHost, .onnx_op = "Squeeze", .inputs = {0}, .ints = {0}}},
      {"axes [4] of [2,4]", {2, 4}, {.op = IrOp::kHost, .onnx_op = "Unsqueeze", .inputs = {0}, .ints = {4}}},
      {"a transpose of [2,4] in the order [0,2]", {2, 4}, {.op = IrOp::kTranspose, .inputs = {0}, .ints = {0, 2}}},
      {"a transpose of [2,4] in the order [1,1]", {2, 4}, {.op = IrOp::kTranspose, .inputs = {0}, .ints = {1, 1}}},
      {"an Expand of [2,1] to [-1]", {2, 1}, {.op = IrOp::kHost, .onnx_op = "Expand", .inputs = {0, 7}}},
      {"a Tile of [1] by [-1]", {1}, {.op = IrOp::kHost, .onnx_op = "Tile", .inputs = {0, 7}}},
      {"a Concat of [1,2,3] and [1,4,4]", {1, 2, 3}, {.op = IrOp::kHost, .onnx_op = "Concat", .inputs = {0, 6}}},
      {"a Concat of device values got host integers", {2}, {.op = IrOp::kHost, .onnx_op = "Concat", .inputs = {0, 4}}},
      {"an addend of [1,1,4,4] x1 for [2,1,4,4]", {2, 1, 4, 4},
       {.op = IrOp::kScaleMerge, .inputs = {0, -1, 8}, .ints = {1, 1}}},
      {"an addend of [1,1,1,1] x2 for [1,1,4,4]", {1, 1, 1, 1},
       {.op = IrOp::kScaleMerge, .inputs = {8, -1, 0}, .ints = {1, 2}}},
      {"a 4-D input, got [1,4,4]", {1, 4, 4, 4}, {.op = IrOp::kScaleMerge, .inputs = {0, -1, 6}, .ints = {1, 1}}},
      {"a 4-D input, got [1,4,4]", {1, 4, 4, 4},
       {.op = IrOp::kConcatScaled, .inputs = {0, -1, 6, -1}, .ints = {1, 1}}},
      {"an input of 1 channels, got [1,2,2,4]", {1, 2, 2, 4},
       {.op = IrOp::kConv, .inputs = {0}, .out_channels = 1, .k = 1}},
      {"an input of 4 channels, got [1,2,2,4]", {1, 2, 2, 4},
       {.op = IrOp::kConv, .inputs = {0}, .groups = 2, .out_channels = 2, .k = 2}},
      {"an input of 3 channels, got [1,2,2,4]", {1, 2, 2, 4},
       {.op = IrOp::kConvTranspose, .inputs = {0}, .kernel_h = 2, .kernel_w = 2, .stride_h = 2, .stride_w = 2,
        .out_channels = 1, .k = 12}},
      {"an output_shape of [2,5] for [2,4]", {1, 1, 1, 2},
       {.op = IrOp::kConvTranspose, .inputs = {0}, .kernel_h = 2, .kernel_w = 2, .stride_h = 2, .stride_w = 2,
        .out_channels = 1, .k = 4, .ints = {2, 5}}},
      {"a layer norm over the last axis", {1, 4, 2}, {.op = IrOp::kLayerNorm, .inputs = {0}, .n = 2, .ints = {1}}},
      {"a ReduceMean over the last axis", {1, 4, 2}, {.op = IrOp::kReduceMean, .inputs = {0}, .ints = {1}}},
      {"a softmax over the last axis", {1, 4, 2}, {.op = IrOp::kSoftmax, .inputs = {0}, .axis = 1}},
      {"a scale of 1 for rows of 4", {2, 4}, {.op = IrOp::kLayerNorm, .inputs = {0}, .n = 1}},
      {"a scale of 8 for rows of 4", {2, 4}, {.op = IrOp::kLayerNorm, .inputs = {0}, .n = 8}},
      {"axis 1 of []", {1, 1}, {.op = IrOp::kView, .onnx_op = "Flatten", .inputs = {1}, .axis = 1}, true},
      {"axis -1 of []", {1, 1}, {.op = IrOp::kView, .onnx_op = "Flatten", .inputs = {1}, .axis = -1}, true},
      {"axis 3 of [2,4]", {2, 4}, {.op = IrOp::kView, .onnx_op = "Flatten", .inputs = {0}, .axis = 3}},
      {"axis -3 of [2,4]", {2, 4}, {.op = IrOp::kView, .onnx_op = "Flatten", .inputs = {0}, .axis = -3}},
      {"a window of 3 over 2", {1, 1, 2, 4},
       {.op = IrOp::kMaxPool, .inputs = {0}, .kernel_h = 3, .kernel_w = 3, .stride_h = 2, .stride_w = 2}},
      {"a window of 7 over 6", {1, 1, 2, 4},
       {.op = IrOp::kAveragePool, .inputs = {0}, .kernel_w = 7, .pad_w = 1, .pad_w_end = 1}},
      {"a window of 4 over 2", {1, 1, 2, 4},
       {.op = IrOp::kMaxPool, .inputs = {0}, .kernel_h = 4, .stride_h = 2, .ceil_mode = true}},
      {"a window of 5 over 4", {1, 1, 2, 4},
       {.op = IrOp::kConv, .inputs = {0}, .kernel_w = 5, .out_channels = 1, .k = 5}},
      {"an auto_pad that pads or cuts [1,1,3,4]", {1, 1, 3, 4},
       {.op = IrOp::kMaxPool, .inputs = {0}, .kernel_h = 2, .kernel_w = 2, .stride_h = 2, .stride_w = 2,
        .padding = kSameUpper}},
      {"an auto_pad that pads or cuts [1,1,2,3]", {1, 1, 2, 3},
       {.op = IrOp::kConv, .inputs = {0}, .kernel_w = 3, .padding = kSameUpper, .out_channels = 1, .k = 3}},
      // ONNX Runtime starts these at the second row or column.
      {"an auto_pad that pads or cuts [1,1,4,4]", {1, 1, 4, 4},
       {.op = IrOp::kConv, .inputs = {0}, .stride_h = 4, .padding = kSameUpper, .out_channels = 1, .k = 1}},
      {"an auto_pad that pads or cuts [1,1,1,5]", {1, 1, 1, 5},
       {.op = IrOp::kConv, .inputs = {0}, .stride_w = 5, .padding = kSameLower, .out_channels = 1, .k = 1}},
      {"an auto_pad that pads or cuts [1,1,2,3]", {1, 1, 2, 3},
       {.op = IrOp::kAveragePool, .inputs = {0}, .stride_w = 3, .padding = kSameUpper}},
      // One row, and one column: ONNX Runtime refuses this maximum, and this mean before version 19 of the operator.
      {"an auto_pad that pads or cuts [1,1,2,4]", {1, 1, 2, 4},
       {.op = IrOp::kMaxPool, .inputs = {0}, .stride_h = 3, .stride_w = 3, .padding = kSameUpper}},
      {"an auto_pad that pads or cuts [1,1,2,4]", {1, 1, 2, 4},
       {.op = IrOp::kAveragePool, .inputs = {0}, .stride_w = 2, .padding = kSameUpper}},
      {"a window of 2 over nothing but padding", {1, 1, 0, 4},
       {.op = IrOp::kMaxPool, .inputs = {0}, .kernel_h = 2, .pad_h = 1, .pad_h_end = 1}},
  };
  return all;
}

// Every one of them has to be refused by name. Returns the failures.
int refuse_misfits(lz::Device& device) {
  using lz::graph::IrOp;
  int failures = 0;
  for (const Misfit& misfit : misfits()) {
    lz::graph::IrGraph graph;
    // The input, a single number, constant scales, the output, two starts, two ends or sizes, a constant matrix, a
    // size of -1, a constant feature map, one step, two sizes of -2.
    graph.values.resize(11);
    graph.values[2] = {.constant = true, .shape = {4}};
    graph.values[3].name = "last";
    graph.values[4] = {.constant = true, .host = true, .shape = {2}, .ints = {0, 0}};
    graph.values[5] = {.constant = true, .host = true, .shape = {2}, .ints = {1, 1}};
    graph.values[6] = {.constant = true, .shape = {1, 4, 4}};
    graph.values[7] = {.constant = true, .host = true, .shape = {1}, .ints = {-1}};
    graph.values[8] = {.constant = true, .shape = {1, 1, 4, 4}};
    graph.values[9] = {.constant = true, .host = true, .shape = {1}, .ints = {1}};
    graph.values[10] = {.constant = true, .host = true, .shape = {2}, .ints = {-2, -2}};
    graph.weights.assign(16, 1.0F);
    graph.input = 0;
    if (misfit.number) {
      graph.nodes.push_back({.op = IrOp::kHost, .onnx_op = "Squeeze", .inputs = {0}, .output = 1, .ints = {0, 1},
                             .name = "number"});
    }
    graph.nodes.push_back(misfit.node);
    graph.nodes.back().output = 3;
    graph.nodes.back().name = "last";
    graph.outputs = {3};
    const int op = static_cast<int>(misfit.node.op);
    std::println("operation {} is refused: {}", op, misfit.refusal);
    std::fflush(stdout);
    const std::vector<float> input(33, 1.0F);
    std::string said = "nothing";
    try {
      lz::graph::GraphModel(device, std::move(graph), "a misfit", {.reduce_rows = misfit.reduce_rows})
          .run(input.data(), misfit.input);
    } catch (const std::invalid_argument& error) {
      said = error.what();
    }
    const bool named = said.starts_with("graph node last ") || said.starts_with("graph output last: ");
    if (named && said.ends_with(misfit.refusal)) continue;
    ++failures;
    std::println(stderr, "FAIL operation {}, expected \"{}\", got: {}", op, misfit.refusal, said);
  }
  return failures;
}

// A small graph on a shape few models meet, and what each of its outputs has to be. Value 0 is the input and value 1
// one element, 10; the nodes write value 2 and those after it.
struct Rare {
  std::string_view name;
  std::vector<int64_t> input;  // filled with 1, 2, 3 and so on
  std::vector<lz::graph::IrNode> nodes;
  std::vector<int> outputs;
  std::vector<std::vector<int64_t>> shapes;
  std::vector<std::vector<float>> want;
};

const std::vector<Rare>& rare_shapes() {
  using lz::graph::BinaryOp;
  using lz::graph::IrOp;
  using lz::graph::UnaryOp;
  using enum lz::graph::Padding;
  const auto flatten = [](std::vector<int> from, int to, int axis) {
    return lz::graph::IrNode{.op = IrOp::kView, .onnx_op = "Flatten", .inputs = std::move(from), .output = to, .axis = axis};
  };
  const auto expand = [](int to, int target) {
    return lz::graph::IrNode{.op = IrOp::kHost, .onnx_op = "Expand", .inputs = {0, target}, .output = to};
  };
  const auto binary = [](std::vector<int> from, int to, BinaryOp op) {
    return lz::graph::IrNode{.op = IrOp::kBinary, .inputs = std::move(from), .output = to, .binary = op};
  };
  static const std::vector<Rare> all = {
      {"no elements and one", {2, 0}, {binary({0, 1}, 2, BinaryOp::kAdd)}, {2}, {{2, 0}}, {{}}},
      {"one and no elements", {2, 0}, {binary({1, 0}, 2, BinaryOp::kSub)}, {2}, {{2, 0}}, {{}}},
      {"four elements and one", {2, 2}, {binary({0, 1}, 2, BinaryOp::kAdd)}, {2}, {{2, 2}}, {{11, 12, 13, 14}}},
      {"one element expanded to none", {1}, {expand(2, 8)}, {2}, {{0}}, {{}}},
      {"one element expanded to three", {1}, {expand(2, 9)}, {2}, {{3}}, {{1, 1, 1}}},
      {"a single number flattened", {1, 1},
       {{.op = IrOp::kHost, .onnx_op = "Squeeze", .inputs = {0}, .output = 2, .ints = {0, 1}}, flatten({2}, 3, 0)},
       {3}, {{1, 1}}, {{1}}},
      {"flattened at each end and between", {2, 2}, {flatten({0}, 2, 0), flatten({0}, 3, 2), flatten({0}, 4, -1)},
       {2, 3, 4}, {{1, 4}, {4, 1}, {2, 2}}, {{1, 2, 3, 4}, {1, 2, 3, 4}, {1, 2, 3, 4}}},
      {"a window over the edge", {1, 1, 2, 2},
       {{.op = IrOp::kMaxPool, .inputs = {0}, .output = 2, .kernel_h = 3, .kernel_w = 3, .stride_h = 2, .stride_w = 2,
         .ceil_mode = true}},
       {2}, {{1, 1, 1, 1}}, {{4}}},
      {"no window behind the input", {1, 1, 3, 3},
       {{.op = IrOp::kMaxPool, .inputs = {0}, .output = 2, .kernel_h = 2, .kernel_w = 2, .stride_h = 2, .stride_w = 2,
         .pad_h = 1, .pad_w = 1, .pad_h_end = 1, .pad_w_end = 1, .ceil_mode = true},
        {.op = IrOp::kAveragePool, .inputs = {0}, .output = 3, .stride_h = 4, .stride_w = 4, .ceil_mode = true},
        // The last one starts at the third element, the fourth place with the padding before it.
        {.op = IrOp::kMaxPool, .inputs = {0}, .output = 4, .kernel_h = 2, .kernel_w = 2, .stride_h = 3, .stride_w = 3,
         .pad_h = 1, .pad_w = 1, .pad_h_end = 1, .pad_w_end = 1, .ceil_mode = true}},
       {2, 3, 4}, {{1, 1, 2, 2}, {1, 1, 1, 1}, {1, 1, 2, 2}}, {{1, 3, 7, 9}, {1}, {1, 3, 7, 9}}},
      // As ONNX Runtime does it: the padding counts, what is behind it does not.
      {"a mean over padding and over the edge", {1, 1, 3, 3},
       {{.op = IrOp::kAveragePool, .inputs = {0}, .output = 2, .kernel_h = 2, .kernel_w = 2, .stride_h = 2, .stride_w = 2,
         .ceil_mode = true, .count_include_pad = true},
        {.op = IrOp::kAveragePool, .inputs = {0}, .output = 3, .kernel_h = 4, .kernel_w = 4, .stride_h = 3, .stride_w = 3,
         .pad_h = 1, .pad_w = 1, .pad_h_end = 1, .pad_w_end = 1, .ceil_mode = true, .count_include_pad = true}},
       {2, 3}, {{1, 1, 2, 2}, {1, 1, 2, 2}}, {{3, 4.5F, 7.5F, 9}, {2.8125F, 2.25F, 3, 2.25F}}},
      {"padding that is to be the same, where that is none", {1, 1, 2, 4},
       {{.op = IrOp::kMaxPool, .inputs = {0}, .output = 2, .kernel_h = 2, .kernel_w = 2, .stride_h = 2, .stride_w = 2,
         .padding = kSameUpper},
        {.op = IrOp::kAveragePool, .inputs = {0}, .output = 3, .kernel_h = 2, .kernel_w = 2, .stride_h = 2, .stride_w = 2,
         .padding = kSameUpper},
        {.op = IrOp::kMaxPool, .inputs = {0}, .output = 4, .stride_w = 3, .padding = kSameUpper}},
       {2, 3, 4}, {{1, 1, 1, 2}, {1, 1, 1, 2}, {1, 1, 2, 2}}, {{6, 8}, {3.5F, 5.5F}, {1, 4, 5, 8}}},
      // ONNX Runtime starts at the first element with up to two left behind for SAME_UPPER, and three for SAME_LOWER.
      {"rows and columns behind the last window", {1, 2, 3, 4},
       {{.op = IrOp::kConv, .inputs = {0}, .output = 2, .stride_h = 3, .stride_w = 2, .groups = 2,
         .padding = kSameUpper, .out_channels = 4, .weights = 16, .bias = 32, .k = 1},
        {.op = IrOp::kConv, .inputs = {0}, .output = 3, .stride_h = 3, .stride_w = 4, .groups = 2,
         .padding = kSameLower, .out_channels = 4, .weights = 16, .bias = 32, .k = 1}},
       {2, 3}, {{1, 4, 1, 2}, {1, 4, 1, 1}}, {{1, 3, 2, 6, 39, 45, 52, 60}, {1, 2, 39, 52}}},
      {"the means of planes added to a map", {1, 2, 1, 2},
       {{.op = IrOp::kGlobalAveragePool, .inputs = {0}, .output = 2},
        {.op = IrOp::kScaleMerge, .inputs = {2, -1, 0}, .output = 3, .ints = {1, 2}},
        {.op = IrOp::kScaleMerge, .inputs = {2, 2, 0}, .output = 4, .ints = {1, 1}},
        {.op = IrOp::kScaleMerge, .inputs = {0, -1, 2}, .output = 5, .ints = {1, 1}}},
       {3, 4, 5}, {{1, 2, 2, 4}, {1, 2, 1, 2}, {1, 2, 1, 2}},
       {{2.5F, 2.5F, 3.5F, 3.5F, 2.5F, 2.5F, 3.5F, 3.5F, 6.5F, 6.5F, 7.5F, 7.5F, 6.5F, 6.5F, 7.5F, 7.5F},
        {4.75F, 5.75F, 18.75F, 19.75F}, {2.5F, 3.5F, 6.5F, 7.5F}}},
      {"a mean and a map of one column", {1, 1, 2, 1},
       {{.op = IrOp::kGlobalAveragePool, .inputs = {0}, .output = 2},
        {.op = IrOp::kScaleMerge, .inputs = {2, -1, 0}, .output = 3, .ints = {1, 1}},
        {.op = IrOp::kScaleMerge, .inputs = {0, -1, 2}, .output = 4, .ints = {1, 1}}},
       {3, 4}, {{1, 1, 2, 1}, {1, 1, 2, 1}}, {{2.5F, 3.5F}, {2.5F, 3.5F}}},
      {"a window as wide as the input", {1, 1, 2, 2},
       {{.op = IrOp::kAveragePool, .inputs = {0}, .output = 2, .kernel_h = 2, .kernel_w = 2, .stride_h = 2, .stride_w = 2}},
       {2}, {{1, 1, 1, 1}}, {{2.5F}}},
      {"a window behind the input without ceil_mode", {1, 2, 1, 1},
       {{.op = IrOp::kConv, .inputs = {0}, .output = 2, .pad_w = 1, .groups = 2, .pad_w_end = 1, .out_channels = 4,
         .weights = 16, .bias = 32, .k = 1}},
       {2}, {{1, 4, 1, 3}}, {{0, 1, 0, 0, 2, 0, 0, 6, 0, 0, 8, 0}}},
      {"transposed by a kernel that is not two by two", {1, 2, 1, 1},
       {{.op = IrOp::kConvTranspose, .inputs = {0}, .output = 2, .kernel_w = 2, .stride_w = 2, .out_channels = 2,
         .weights = 16, .bias = 32, .k = 4},
        {.op = IrOp::kConvTranspose, .inputs = {0}, .output = 3, .kernel_w = 2, .stride_w = 2, .out_channels = 2,
         .weights = 16, .bias = 32, .k = 4, .ints = {1, 2}}},
       {2, 3}, {{1, 2, 1, 2}, {1, 2, 1, 2}}, {{11, 14, 17, 20}, {11, 14, 17, 20}}},
      {"an empty axis asked for", {2, 0},
       {{.op = IrOp::kHost, .onnx_op = "Reshape", .inputs = {0, 11}, .output = 2, .n = 1}}, {2}, {{0, 3}}, {{}}},
      {"every second row of none", {1, 2, 0, 4},
       {{.op = IrOp::kAveragePool, .inputs = {0}, .output = 2, .stride_h = 2, .stride_w = 2}},
       {2}, {{1, 2, 0, 2}}, {{}}},
      {"a window of three over none", {1, 2, 0, 4},
       {{.op = IrOp::kMaxPool, .inputs = {0}, .output = 2, .kernel_h = 3, .kernel_w = 3},
        {.op = IrOp::kAveragePool, .inputs = {0}, .output = 3, .kernel_h = 3, .kernel_w = 3, .stride_h = 2,
         .stride_w = 2, .ceil_mode = true},
        {.op = IrOp::kConv, .inputs = {0}, .output = 4, .kernel_h = 3, .kernel_w = 3, .out_channels = 1, .k = 18}},
       {2, 3, 4}, {{1, 2, 0, 2}, {1, 2, 0, 2}, {1, 1, 0, 2}}, {{}, {}, {}}},
      // Mean 0 and variance 1, so the rows are only scaled by 1, 2, 3 and 4 and moved by 5, 6, 7 and 8.
      {"a scale for each column", {1, 4},
       {binary({0, 7}, 2, BinaryOp::kAdd),
        {.op = IrOp::kUnary, .inputs = {2}, .output = 3, .unary = UnaryOp::kSign},
        {.op = IrOp::kLayerNorm, .inputs = {3}, .output = 4, .weights = 16, .bias = 20, .n = 4, .ints = {-1}}},
       {4}, {{1, 4}}, {{6, 4, 10, 4}}},
      // Nothing is placed where the next value goes too. Both ends of that place are counted: value 4 is still
      // read after value 2, which has no elements, and value 3, which it is a view of, are done.
      {"a value beside one of no elements", {2, 4},
       {{.op = IrOp::kSlice, .inputs = {0}, .output = 2, .ints = {1, 0, 0, 4}},
        {.op = IrOp::kUnary, .inputs = {0}, .output = 3, .unary = UnaryOp::kRelu},
        binary({2, 2}, 5, BinaryOp::kAdd),
        {.op = IrOp::kView, .onnx_op = "Identity", .inputs = {3}, .output = 4},
        {.op = IrOp::kUnary, .inputs = {0}, .output = 6, .unary = UnaryOp::kSign},
        binary({4, 6}, 10, BinaryOp::kMul)},
       {10, 5}, {{2, 4}, {2, 0}}, {{1, 2, 3, 4, 5, 6, 7, 8}, {}}},
  };
  return all;
}

// Each of them in float and in half, with poison_arena on: a value that nothing wrote is no number. Returns the
// failures.
int run_rare_shapes(lz::Device& device) {
  int failures = 0;
  for (const Rare& rare : rare_shapes()) {
    for (const bool fp16 : {false, true}) {
      std::println("{} {}", rare.name, fp16 ? "fp16" : "fp32");
      std::fflush(stdout);
      lz::graph::IrGraph graph;
      graph.values.resize(12);
      for (size_t id = 0; id < graph.values.size(); ++id) graph.values[id].name = std::to_string(id);
      graph.values[1] = {.name = "ten", .constant = true, .weights = 0, .shape = {1}};
      graph.values[7] = {.name = "shifts", .constant = true, .weights = 24, .shape = {4}};
      graph.values[8] = {.name = "none", .constant = true, .host = true, .shape = {1}, .ints = {0}};
      graph.values[9] = {.name = "three", .constant = true, .host = true, .shape = {1}, .ints = {3}};
      graph.values[11] = {.name = "none by three", .constant = true, .host = true, .shape = {2}, .ints = {0, 3}};
      graph.weights.assign(48, 0.0F);
      graph.weights[0] = 10;
      for (size_t i = 0; i < 8; ++i) graph.weights[16 + i] = float(i + 1);
      graph.weights[25] = -3;
      graph.weights[27] = -5;
      graph.input = 0;
      graph.nodes = rare.nodes;
      graph.outputs = rare.outputs;
      std::string said;
      try {
        std::vector<float> input(33);
        for (size_t i = 0; i < input.size(); ++i) input[i] = float(i + 1);
        lz::graph::GraphModel model(device, std::move(graph), "a rare shape", {.fp16 = fp16, .poison_arena = true});
        const auto got = model.run(input.data(), rare.input);
        for (size_t i = 0; i < rare.want.size(); ++i) {
          const std::vector<float> values(got.at(i).floats(), got.at(i).floats() + got.at(i).count());
          if (got.at(i).shape == rare.shapes[i] && values == rare.want[i]) continue;
          said += std::format(" output {} is {} of shape {}", i, values, got.at(i).shape);
        }
      } catch (const std::exception& error) {
        said = std::format(" {}", error.what());
      }
      if (said.empty()) continue;
      ++failures;
      std::println(stderr, "FAIL {} {}:{}", rare.name, fp16 ? "fp16" : "fp32", said);
    }
  }
  return failures;
}

}  // namespace

int main() {
  lz::Device* device = nullptr;
  try {
    device = &lz::Device::shared(0);
  } catch (const std::exception& error) {
    std::println("level-zero-exact-conv-test: skipped, no Level Zero GPU ({})", error.what());
    return 77;
  }
  std::mt19937 rng(1);
  const auto integers = [&rng](size_t count, int low, int high) {
    std::vector<float> values(count);
    for (float& value : values) value = static_cast<float>(low + static_cast<int>(rng() % static_cast<unsigned>(high - low + 1)));
    return values;
  };
  int runs = 0, failures = 0;
  const auto check = [&](const Case& c, Activation activation) {
    Conv conv{c, integers(static_cast<size_t>(c.co) * (c.ci / c.groups) * c.kernel * c.kernel, -1, 1),
              integers(static_cast<size_t>(c.co), -4, 4), activation};
    const fs::path path = write_model(conv);
    for (const bool fp16 : {false, true}) {
      // Named before it runs: a kernel that kills the process leaves its case as the log's last line.
      std::println("{}", named(conv, 0, fp16));
      std::fflush(stdout);
      try {
        lz::graph::GraphModel model(*device, path, lz::graph::GraphOptions{.fp16 = fp16, .poison_arena = true});
        for (const int batch : {1, 2, 16}) {
          if (batch == 16 && c.height * c.width >= 4000) continue;
          const std::vector<float> input = integers(static_cast<size_t>(batch) * c.ci * c.height * c.width, -2, 2);
          const std::vector<float> want = reference(conv, input, batch);
          const auto got = model.run(input.data(), {batch, c.ci, c.height, c.width});
          ++runs;
          size_t differing = 0, first = 0;
          const bool sized = got.size() == 1 && got[0].count() == want.size();
          for (size_t i = 0; sized && i < want.size(); ++i) {
            if (matches(got[0].floats()[i], want[i], conv, fp16)) continue;
            if (differing++ == 0) first = i;
          }
          if (sized && differing == 0) continue;
          ++failures;
          if (!sized) {
            std::println(stderr, "FAIL {}: {} outputs, expected {}", named(conv, batch, fp16),
                         got.empty() ? 0 : got[0].count(), want.size());
          } else {
            std::println(stderr, "FAIL {}: {} of {} outputs differ, first at {}: got {}, want {}",
                         named(conv, batch, fp16), differing, want.size(), first, got[0].floats()[first], want[first]);
          }
        }
      } catch (const std::exception& error) {
        ++failures;
        std::println(stderr, "FAIL {}: {}", named(conv, 0, fp16), error.what());
      }
    }
    fs::remove(path);
  };
  for (const Case& c : kCases) check(c, Activation::kNone);
  for (const Case& c : kActivated) {
    for (const Activation activation : kActivations) check(c, activation);
  }
  failures += refuse_misfits(*device);
  failures += run_rare_shapes(*device);
  if (failures != 0) {
    std::println(stderr, "level-zero-exact-conv-test: {} failures in {} runs", failures, runs);
    return EXIT_FAILURE;
  }
  std::println("level-zero-exact-conv-test: {} runs right", runs);
  return EXIT_SUCCESS;
}
