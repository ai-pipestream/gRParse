#include "grparse/figure_classifier.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include <opencv2/imgproc.hpp>

#include "grparse_inference_model.h"
#include "grparse_session_ep.h"

namespace grparse {
namespace {

// Preprocessing mirrors the reference pipeline's figure classifier predictor,
// which this model is verified against: RGB order (unlike the OCR-family
// models, which keep loaded BGR), 224x224 resize, 1/255 scale, and the
// model's own normalization constants.
constexpr int kInputSize = 224;
constexpr std::array<float, 3> kMean = {0.485F, 0.456F, 0.406F};
constexpr std::array<float, 3> kStd = {0.47853944F, 0.4732864F, 0.47434163F};

}  // namespace

const std::vector<std::string>& FigureClassifierEngine::labels() {
  // id2label order of the model's own config; index == output index.
  static const std::vector<std::string> kLabels = {
      "logo",           "photograph",     "icon",
      "engineering_drawing", "line_chart", "bar_chart",
      "other",          "table",          "flow_chart",
      "screenshot_from_computer", "signature", "screenshot_from_manual",
      "geographical_map", "pie_chart",    "page_thumbnail",
      "stamp",          "music",          "calendar",
      "qr_code",        "bar_code",       "full_page_image",
      "scatter_plot",   "chemistry_structure", "topographical_map",
      "crossword_puzzle", "box_plot"};
  return kLabels;
}

class FigureClassifierEngine::Impl {
 public:
  explicit Impl(const std::filesystem::path& model_path)
      : env_(ORT_LOGGING_LEVEL_ERROR, "grparse-figure-classifier") {
    if (!std::filesystem::exists(model_path)) {
      throw std::runtime_error("Figure classifier model is missing: " + model_path.string());
    }
    // Same provider decision point as the other models. The graph has a
    // free batch dimension; TensorRT builds a profile covering 1 through
    // the OCR batch cap so a page's pictures run as one call.
    ModelShapePolicy shapes;
    const int64_t max_batch = static_cast<int64_t>(std::max<size_t>(1, ocr_batch_size()));
    shapes.profiles.push_back(ShapeProfile{{{ShapeRange{
        {1, 3, kInputSize, kInputSize},
        {max_batch, 3, kInputSize, kInputSize},
        {max_batch, 3, kInputSize, kInputSize}}}}});
    model_ = make_inference_model(ModelSpec{model_path, "figure classes",
                                            OrtPrecision::kProviderDefault, kIntraOpProcessDefault,
                                            std::move(shapes)});

    // The class count is checked on a startup inference, so a model file
    // that predates the current label set fails startup here rather than on
    // the first figure of the first document.
    const std::vector<float> zeros(static_cast<size_t>(3) * kInputSize * kInputSize, 0.0F);
    const TensorView probe{TensorElement::kFloat32, zeros.data(), {1, 3, kInputSize, kInputSize}};
    {
      const OvCompileGate compile_gate;
      const auto outputs = model_->run(std::span(&probe, 1));
      const auto& shape = outputs.front().shape;
      if (shape.empty() || shape.back() != static_cast<int64_t>(labels().size())) {
        throw std::runtime_error("Figure classifier " + model_path.string() + " predicts " +
                                 std::to_string(shape.empty() ? 0 : shape.back()) +
                                 " classes; this build expects " +
                                 std::to_string(labels().size()) + " (see models/README.md)");
      }
    }
    warmed_ = true;
  }

  std::vector<FigureClass> classify(const cv::Mat& crop) {
    const auto batch = classify(std::vector<cv::Mat>{crop});
    return batch.front();
  }

  std::vector<std::vector<FigureClass>> classify(const std::vector<cv::Mat>& crops) {
    std::vector<std::vector<FigureClass>> out;
    if (crops.empty()) return out;
    const size_t cap = std::max<size_t>(1, ocr_batch_size());
    out.reserve(crops.size());
    for (size_t offset = 0; offset < crops.size(); offset += cap) {
      const size_t count = std::min(cap, crops.size() - offset);
      auto chunk = classify_chunk(crops, offset, count);
      out.insert(out.end(), std::make_move_iterator(chunk.begin()),
                 std::make_move_iterator(chunk.end()));
    }
    return out;
  }

  std::vector<std::vector<FigureClass>> classify_chunk(const std::vector<cv::Mat>& crops,
                                                       size_t offset, size_t count) {
    // The first inference on a fresh session compiles the provider's kernels;
    // serialize it process-wide (see grparse_session_ep.h).
    std::optional<OvCompileGate> compile_gate;
    if (!warmed_) compile_gate.emplace();
    const size_t plane = static_cast<size_t>(kInputSize) * kInputSize;
    std::vector<float> tensor(count * 3 * plane);
    for (size_t index = 0; index < count; ++index) {
      const cv::Mat& crop = crops[offset + index];
      if (crop.empty() || crop.type() != CV_8UC3) {
        throw std::invalid_argument("Figure classification expects a non-empty BGR crop");
      }
      cv::Mat resized;
      cv::resize(crop, resized, cv::Size(kInputSize, kInputSize));
      float* row = tensor.data() + index * 3 * plane;
      for (int y = 0; y < kInputSize; ++y) {
        const cv::Vec3b* pixels = resized.ptr<cv::Vec3b>(y);
        for (int column = 0; column < kInputSize; ++column) {
          const size_t pixel = static_cast<size_t>(y) * kInputSize + column;
          for (int channel = 0; channel < 3; ++channel) {
            // BGR pixel -> RGB tensor channel.
            row[plane * static_cast<size_t>(channel) + pixel] =
                (static_cast<float>(pixels[column][2 - channel]) / 255.0F - kMean[channel]) /
                kStd[channel];
          }
        }
      }
    }

    const TensorView input{TensorElement::kFloat32, tensor.data(),
                           {static_cast<int64_t>(count), 3, kInputSize, kInputSize}};
    const std::vector<Tensor> outputs = model_->run(std::span(&input, 1));

    const auto& class_labels = labels();
    const auto& shape = outputs[0].shape;
    if (shape.empty() || shape.back() != static_cast<int64_t>(class_labels.size())) {
      throw std::runtime_error("Figure classifier output does not match the label set");
    }
    const size_t classes_n = class_labels.size();
    if (outputs[0].element_count() < count * classes_n) {
      throw std::runtime_error("Figure classifier output is shorter than the batch");
    }
    const float* logits = outputs[0].floats();
    std::vector<std::vector<FigureClass>> out;
    out.reserve(count);
    for (size_t row = 0; row < count; ++row) {
      const float* row_logits = logits + row * classes_n;
      float highest = row_logits[0];
      for (size_t index = 1; index < classes_n; ++index) {
        highest = std::max(highest, row_logits[index]);
      }
      float total = 0.0F;
      std::vector<FigureClass> classes;
      classes.reserve(classes_n);
      for (size_t index = 0; index < classes_n; ++index) {
        const float weight = std::exp(row_logits[index] - highest);
        total += weight;
        classes.push_back({class_labels[index], weight});
      }
      for (auto& entry : classes) entry.confidence /= total;
      std::ranges::sort(classes, [](const FigureClass& a, const FigureClass& b) {
        if (a.confidence != b.confidence) return a.confidence > b.confidence;
        return a.label < b.label;
      });
      out.push_back(std::move(classes));
    }
    warmed_ = true;
    return out;
  }

 private:
  Ort::Env env_;
  std::unique_ptr<InferenceModel> model_;
  // First inference compiles provider kernels; see the gate in classify().
  bool warmed_ = false;
};

FigureClassifierEngine::FigureClassifierEngine(const std::filesystem::path& model_path)
    : impl_(std::make_unique<Impl>(model_path)) {}

FigureClassifierEngine::~FigureClassifierEngine() = default;

std::vector<FigureClass> FigureClassifierEngine::classify(const cv::Mat& crop) {
  return impl_->classify(crop);
}

std::vector<std::vector<FigureClass>> FigureClassifierEngine::classify(
    const std::vector<cv::Mat>& crops) {
  return impl_->classify(crops);
}

FigureClassifierPool::FigureClassifierPool(const std::filesystem::path& model_path,
                                           size_t worker_count)
    : engines_(worker_count,
               [model_path] { return std::make_unique<FigureClassifierEngine>(model_path); }) {
  engines_.prime();
}

std::vector<FigureClass> FigureClassifierPool::classify(const cv::Mat& crop) {
  auto lease = engines_.acquire();
  try {
    return lease->classify(crop);
  } catch (...) {
    // Same policy as OCR: a session that throws mid-inference may be wedged.
    lease.discard();
    throw;
  }
}

std::vector<std::vector<FigureClass>> FigureClassifierPool::classify(
    const std::vector<cv::Mat>& crops) {
  auto lease = engines_.acquire();
  try {
    return lease->classify(crops);
  } catch (...) {
    lease.discard();
    throw;
  }
}

}  // namespace grparse
