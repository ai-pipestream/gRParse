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
// runs in float and in half with poison_arena on.  Needs an Intel GPU and
// no model file (skip 77 without the GPU).
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <random>
#include <string>
#include <unistd.h>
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

struct Conv {
  Case shape;
  std::vector<float> weights, bias;  // [co][ci / groups][k][k], [co]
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
          out[((static_cast<size_t>(n) * c.co + o) * oh + y) * ow + x] = static_cast<float>(sum);
        }
      }
    }
  }
  return out;
}

fs::path write_model(const Conv& conv) {
  const Case& c = conv.shape;
  const int64_t k = c.kernel, pad = c.kernel / 2;
  const std::string node = onnx::node("Conv", {"x", "w", "b"}, "y",
                                      {onnx::ints_attribute("kernel_shape", {k, k}),
                                       onnx::ints_attribute("pads", {pad, pad, pad, pad}),
                                       onnx::ints_attribute("strides", {c.stride, c.stride}),
                                       onnx::int_attribute("group", c.groups)});
  const std::string bytes = onnx::model(
      {node},
      {onnx::float_tensor("w", {c.co, c.ci / c.groups, k, k}, conv.weights), onnx::float_tensor("b", {c.co}, conv.bias)},
      {"x"}, {"y"});
  const fs::path path = fs::temp_directory_path() / std::format("grparse-exact-conv-{}.onnx", ::getpid());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  out.close();
  if (!out.good()) throw std::runtime_error("cannot write " + path.string());
  return path;
}

std::string named(const Case& c, int batch, bool fp16) {
  return std::format("ci {} co {} kernel {} stride {} groups {} on {}x{}, batch {}, {}", c.ci, c.co, c.kernel, c.stride,
                     c.groups, c.height, c.width, batch, fp16 ? "half" : "float");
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
  for (const Case& c : kCases) {
    Conv conv{c, integers(static_cast<size_t>(c.co) * (c.ci / c.groups) * c.kernel * c.kernel, -1, 1),
              integers(static_cast<size_t>(c.co), -4, 4)};
    const fs::path path = write_model(conv);
    for (const bool fp16 : {false, true}) {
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
            if (std::memcmp(&got[0].floats()[i], &want[i], sizeof(float)) == 0 || (got[0].floats()[i] == want[i])) continue;
            if (differing++ == 0) first = i;
          }
          if (sized && differing == 0) continue;
          ++failures;
          if (!sized) {
            std::println(stderr, "FAIL {}: {} outputs, expected {}", named(c, batch, fp16),
                         got.empty() ? 0 : got[0].count(), want.size());
          } else {
            std::println(stderr, "FAIL {}: {} of {} outputs differ, first at {}: got {}, want {}", named(c, batch, fp16),
                         differing, want.size(), first, got[0].floats()[first], want[first]);
          }
        }
      } catch (const std::exception& error) {
        ++failures;
        std::println(stderr, "FAIL {}: {}", named(c, 0, fp16), error.what());
      }
    }
    fs::remove(path);
  }
  if (failures != 0) {
    std::println(stderr, "level-zero-exact-conv-test: {} failures in {} runs", failures, runs);
    return EXIT_FAILURE;
  }
  std::println("level-zero-exact-conv-test: {} runs exact", runs);
  return EXIT_SUCCESS;
}
