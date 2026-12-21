#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "grparse/ocr_types.h"
#include "grparse/resource_pool.h"

namespace grparse {

// The scheduler talks to this interface so tests can classify figures
// without a model.  Returns every class with its probability, sorted by
// descending confidence.
class FigureClassifierBase {
 public:
  virtual ~FigureClassifierBase() = default;
  virtual std::vector<FigureClass> classify(const cv::Mat& crop) = 0;
  // One page's figure crops in one call. The default loops the batch-1
  // overload so existing fakes keep working; engines and pools override
  // with a real batched run.
  virtual std::vector<std::vector<FigureClass>> classify(const std::vector<cv::Mat>& crops) {
    std::vector<std::vector<FigureClass>> out;
    out.reserve(crops.size());
    for (const cv::Mat& crop : crops) out.push_back(classify(crop));
    return out;
  }
};

// Document figure classifier (EfficientNet-B0, 26 classes) on ONNX Runtime.
// Sessions bind the process-wide execution provider selection and are pooled
// like OCR sessions; the weights are small enough that a session per worker
// costs little next to the layout detector's.
//
// Anti-seesaw contract: classify is a device call on figure crops of the
// raster the inference stage already holds; it neither retains the crops
// nor blocks on anything but its own inference. The vector overload builds
// one [N,3,224,224] tensor, capped at GRPARSE_OCR_BATCH.
class FigureClassifierEngine final {
 public:
  // Class labels, index == model output index (id2label order).
  static const std::vector<std::string>& labels();

  // Throws when the model is missing or the configured execution provider
  // cannot initialize (startup fail-loud, same policy as OCR).
  explicit FigureClassifierEngine(const std::filesystem::path& model_path);
  ~FigureClassifierEngine();
  FigureClassifierEngine(const FigureClassifierEngine&) = delete;
  FigureClassifierEngine& operator=(const FigureClassifierEngine&) = delete;

  // BGR figure crop in, softmaxed classes sorted by confidence out.
  std::vector<FigureClass> classify(const cv::Mat& crop);
  // One class list per crop, in order. Empty input returns empty.
  std::vector<std::vector<FigureClass>> classify(const std::vector<cv::Mat>& crops);

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

// Warm exclusive-lease pool over FigureClassifierEngine.
class FigureClassifierPool final : public FigureClassifierBase {
 public:
  using Stats = ResourcePool<FigureClassifierEngine>::Stats;

  FigureClassifierPool(const std::filesystem::path& model_path, size_t worker_count);

  std::vector<FigureClass> classify(const cv::Mat& crop) override;
  std::vector<std::vector<FigureClass>> classify(const std::vector<cv::Mat>& crops) override;
  size_t size() const { return engines_.capacity(); }
  Stats stats() const { return engines_.stats(); }

 private:
  ResourcePool<FigureClassifierEngine> engines_;
};

}  // namespace grparse
