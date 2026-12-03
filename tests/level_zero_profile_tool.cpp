// Development utility for the Level Zero graph runtime: a model's time per
// call on the GPU and where it goes, per kind of operation and per node.
//
//   grparse-graph-profile <model.onnx> <n,c,h,w> [calls [nodes listed]]
//
// The input is noise.  A model with the query detector's second input has it
// bound as the server binds it (src/level_zero_model.cpp).
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <format>
#include <map>
#include <print>
#include <random>
#include <string>
#include <vector>

#include "levelzero/device.h"
#include "levelzero/graph_runtime.h"

namespace {

namespace lz = grparse::levelzero;

double milliseconds_since(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::println(stderr, "usage: grparse-graph-profile <model.onnx> <n,c,h,w> [calls [nodes]]");
    return EXIT_FAILURE;
  }
  std::vector<int64_t> shape;
  for (const char* at = argv[2]; *at != '\0';) {
    char* end = nullptr;
    shape.push_back(std::strtoll(at, &end, 10));
    at = *end == ',' ? end + 1 : end;
  }
  const int calls = argc > 3 ? std::atoi(argv[3]) : 20;
  try {
    lz::OnnxGraph onnx = lz::read_onnx_graph(argv[1]);
    lz::graph::LowerOptions lower;
    if (std::ranges::find(onnx.inputs, "orig_target_sizes") != onnx.inputs.end()) {
      lz::OnnxTensor one_page;
      one_page.dims = {1, 2};
      one_page.data_type = 7;
      one_page.ints = {1, 1};
      lower.bound["orig_target_sizes"] = one_page;
    }
    // GRPARSE_PROFILE_SPLIT=0 runs the default convolution kernels, for comparison.
    const char* split = std::getenv("GRPARSE_PROFILE_SPLIT");
    lz::graph::GraphModel model(lz::Device::shared(0), lz::graph::lower_onnx_graph(std::move(onnx), argv[1], lower),
                                argv[1], {.split_sums = split == nullptr || std::string(split) != "0"});
    size_t count = 1;
    for (const int64_t dim : shape) count *= size_t(dim);
    std::vector<float> input(count);
    std::mt19937 random(7);
    std::uniform_real_distribution<float> pixel(0.0F, 1.0F);
    for (float& value : input) value = pixel(random);
    auto start = std::chrono::steady_clock::now();
    (void)model.run(input.data(), shape);
    std::println("first call (records the plan): {:.1f} ms", milliseconds_since(start));
    std::vector<double> times;
    for (int call = 0; call < calls; ++call) {
      start = std::chrono::steady_clock::now();
      (void)model.run(input.data(), shape);
      times.push_back(milliseconds_since(start));
    }
    std::ranges::sort(times);
    std::println("{} calls: median {:.2f} ms, fastest {:.2f}, slowest {:.2f}", calls, times[times.size() / 2],
                 times.front(), times.back());
    std::vector<double> micros;
    (void)model.run_profiled(input.data(), shape, &micros);
    std::map<std::string, std::pair<double, int>> by_kind;
    std::vector<std::pair<double, size_t>> nodes;
    double total = 0.0;
    for (size_t index = 0; index < micros.size(); ++index) {
      const lz::graph::IrNode& node = model.ir().nodes[index];
      auto& [time, launches] = by_kind[node.onnx_op];
      time += micros[index];
      launches += 1;
      total += micros[index];
      nodes.emplace_back(micros[index], index);
    }
    std::println("GPU time in kernels: {:.2f} ms", total / 1000.0);
    std::vector<std::pair<double, std::string>> kinds;
    for (const auto& [kind, entry] : by_kind) kinds.emplace_back(entry.first, std::format("{} x{}", kind, entry.second));
    std::ranges::sort(kinds, std::greater<>());
    for (const auto& [time, kind] : kinds) std::println("  {:9.3f} ms  {}", time / 1000.0, kind);
    std::ranges::sort(nodes, std::greater<>());
    std::println("slowest nodes:");
    for (size_t at = 0; at < std::min<size_t>(nodes.size(), argc > 4 ? size_t(std::atoi(argv[4])) : 25); ++at) {
      const lz::graph::IrNode& node = model.ir().nodes[nodes[at].second];
      std::println("  {:9.3f} ms  {} {} k={}x{} s={} g={} co={}", nodes[at].first / 1000.0, node.onnx_op, node.name,
                   node.kernel_h, node.kernel_w, node.stride_h, node.groups, node.out_channels);
    }
  } catch (const std::exception& error) {
    std::println(stderr, "grparse-graph-profile: {}", error.what());
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
