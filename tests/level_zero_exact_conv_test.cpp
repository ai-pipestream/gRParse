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
// have to be refused by name.  Needs an Intel GPU and no model file (skip
// 77 without the GPU).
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
  };
  return all;
}

// Every one of them has to be refused by name. Returns the failures.
int refuse_misfits(lz::Device& device) {
  using lz::graph::IrOp;
  int failures = 0;
  for (const Misfit& misfit : misfits()) {
    lz::graph::IrGraph graph;
    // The input, a single number, constant scales, the output, two starts, two ends or sizes, a constant matrix.
    graph.values.resize(7);
    graph.values[2] = {.constant = true, .shape = {4}};
    graph.values[3].name = "last";
    graph.values[4] = {.constant = true, .host = true, .shape = {2}, .ints = {0, 0}};
    graph.values[5] = {.constant = true, .host = true, .shape = {2}, .ints = {1, 1}};
    graph.values[6] = {.constant = true, .shape = {1, 4, 4}};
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
  if (failures != 0) {
    std::println(stderr, "level-zero-exact-conv-test: {} failures in {} runs", failures, runs);
    return EXIT_FAILURE;
  }
  std::println("level-zero-exact-conv-test: {} runs right", runs);
  return EXIT_SUCCESS;
}
