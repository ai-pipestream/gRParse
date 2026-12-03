#include "level_zero_model.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <format>
#include <stdexcept>
#include <utility>
#include <vector>

#include "levelzero/device.h"
#include "levelzero/graph_runtime.h"

namespace grparse {
namespace {

constexpr const char* kPageSizeInput = "orig_target_sizes";
constexpr int kInt64 = 7;  // TensorProto.DataType

Tensor float_tensor(levelzero::graph::HostTensor output) {
  Tensor tensor;
  tensor.element = TensorElement::kFloat32;
  tensor.shape = std::move(output.shape);
  tensor.bytes = std::move(output.bytes);
  return tensor;
}

// A model of one float input.
class LevelZeroModel final : public InferenceModel {
 public:
  LevelZeroModel(levelzero::graph::IrGraph graph, const std::string& what, int gpu,
                 const levelzero::graph::GraphOptions& options)
      : graph_(levelzero::Device::shared(gpu), std::move(graph), what, options) {
    const auto& ir = graph_.ir();
    input_names_.push_back(ir.values[static_cast<size_t>(ir.input)].name);
    for (const int output : ir.outputs) output_names_.push_back(ir.values[static_cast<size_t>(output)].name);
  }

  std::vector<Tensor> run(std::span<const TensorView> inputs) override {
    if (inputs.size() != 1 || inputs[0].element != TensorElement::kFloat32) {
      throw std::invalid_argument("a Level Zero model takes one float input");
    }
    return tensors(graph_.run(static_cast<const float*>(inputs[0].data), inputs[0].shape));
  }

  // The device normalizes: the bytes are uploaded as they are.
  std::vector<Tensor> run_image(const uint8_t* pixels, int count, int height, int width, const float mean[3],
                                const float norm[3], std::span<const int> valid_widths) override {
    return tensors(graph_.run_image(pixels, count, height, width, mean, norm, valid_widths));
  }

  void prewarm(std::span<const std::vector<TensorSpec>>) override {}
  const std::vector<std::string>& input_names() const override { return input_names_; }
  const std::vector<std::string>& output_names() const override { return output_names_; }
  std::string_view backend_name() const override { return "LevelZero"; }

 private:
  static std::vector<Tensor> tensors(std::vector<levelzero::graph::HostTensor> outputs) {
    std::vector<Tensor> result;
    result.reserve(outputs.size());
    for (levelzero::graph::HostTensor& output : outputs) result.push_back(float_tensor(std::move(output)));
    return result;
  }

  levelzero::graph::GraphModel graph_;
  std::vector<std::string> input_names_;
  std::vector<std::string> output_names_;
};

// The query detector: see make_level_zero_model.
class LevelZeroQueryDetector final : public InferenceModel {
 public:
  LevelZeroQueryDetector(levelzero::graph::IrGraph graph, const std::string& what, int gpu,
                         const levelzero::graph::GraphOptions& options)
      : graph_(levelzero::Device::shared(gpu), std::move(graph), what, options) {
    const auto& ir = graph_.ir();
    input_names_ = {ir.values[static_cast<size_t>(ir.input)].name, kPageSizeInput};
    for (const int output : ir.outputs) output_names_.push_back(ir.values[static_cast<size_t>(output)].name);
    if (std::ranges::find(output_names_, "labels") == output_names_.end() ||
        std::ranges::find(output_names_, "boxes") == output_names_.end()) {
      throw std::runtime_error(what + ": a query detector without labels and boxes outputs");
    }
  }

  std::vector<Tensor> run(std::span<const TensorView> inputs) override {
    if (inputs.size() != 2 || inputs[0].element != TensorElement::kUInt8 || inputs[0].shape.size() != 4 ||
        inputs[0].shape[0] != 1 || inputs[1].element != TensorElement::kInt64 ||
        inputs[1].shape != std::vector<int64_t>{1, 2}) {
      throw std::invalid_argument("the Level Zero query detector takes one page of bytes and its [1, 2] size");
    }
    size_t count = 1;
    for (const int64_t dim : inputs[0].shape) count *= static_cast<size_t>(dim);
    const auto* bytes = static_cast<const uint8_t*>(inputs[0].data);
    const std::vector<float> pixels(bytes, bytes + count);  // the graph's own Cast; it divides by 255 itself
    const auto* size = static_cast<const int64_t*>(inputs[1].data);
    const float scale[4] = {static_cast<float>(size[0]), static_cast<float>(size[1]), static_cast<float>(size[0]),
                            static_cast<float>(size[1])};
    std::vector<levelzero::graph::HostTensor> outputs = graph_.run(pixels.data(), inputs[0].shape);
    std::vector<Tensor> result;
    result.reserve(outputs.size());
    for (size_t index = 0; index < outputs.size(); ++index) {
      levelzero::graph::HostTensor& output = outputs[index];
      if (output_names_[index] == "labels") {
        // Whole numbers the device holds as floats.
        Tensor labels;
        labels.element = TensorElement::kInt64;
        labels.shape = output.shape;
        labels.bytes.resize(output.count() * sizeof(int64_t));
        auto* to = reinterpret_cast<int64_t*>(labels.bytes.data());
        for (size_t i = 0; i < output.count(); ++i) to[i] = static_cast<int64_t>(output.floats()[i]);
        result.push_back(std::move(labels));
        continue;
      }
      if (output_names_[index] == "boxes") {
        auto* box = reinterpret_cast<float*>(output.bytes.data());
        for (size_t i = 0; i < output.count(); ++i) box[i] *= scale[i % 4];
      }
      result.push_back(float_tensor(std::move(output)));
    }
    return result;
  }

  void prewarm(std::span<const std::vector<TensorSpec>>) override {}
  const std::vector<std::string>& input_names() const override { return input_names_; }
  const std::vector<std::string>& output_names() const override { return output_names_; }
  std::string_view backend_name() const override { return "LevelZero"; }

 private:
  levelzero::graph::GraphModel graph_;
  std::vector<std::string> input_names_;
  std::vector<std::string> output_names_;
};

}  // namespace

DeviceIdentity level_zero_identity(int gpu) {
  const levelzero::Device& device = levelzero::Device::shared(gpu);
  return DeviceIdentity{device.name(), device.pci_address()};
}

int level_zero_gpu(const std::string& device) {
  if (device == "GPU") return 0;
  if (device.starts_with("GPU.") && device.size() > 4) return std::atoi(device.c_str() + 4);
  return -1;
}

std::unique_ptr<InferenceModel> make_level_zero_model(const std::filesystem::path& path, int gpu,
                                                      const LevelZeroModelOptions& options) {
  const levelzero::graph::GraphOptions graph_options{
      .fp16 = options.fp16, .reduce_rows = options.reduce_rows, .poison_arena = options.poison_arena,
      .split_sums = options.split_sums};
  levelzero::OnnxGraph onnx = levelzero::read_onnx_graph(path);
  const bool query_detector = std::ranges::find(onnx.inputs, kPageSizeInput) != onnx.inputs.end();
  levelzero::graph::LowerOptions lower;
  if (query_detector) {
    levelzero::OnnxTensor one_page;
    one_page.dims = {1, 2};
    one_page.data_type = kInt64;
    one_page.ints = {1, 1};
    lower.bound[kPageSizeInput] = std::move(one_page);
  }
  levelzero::graph::IrGraph graph = levelzero::graph::lower_onnx_graph(std::move(onnx), path.string(), lower);
  if (query_detector) return std::make_unique<LevelZeroQueryDetector>(std::move(graph), path.string(), gpu, graph_options);
  return std::make_unique<LevelZeroModel>(std::move(graph), path.string(), gpu, graph_options);
}

}  // namespace grparse
