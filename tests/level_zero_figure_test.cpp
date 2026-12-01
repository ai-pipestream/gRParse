// The figure classifier on the Level Zero graph runtime against ONNX
// Runtime's CPU provider, in process, on real images: every class score
// within float noise and the same best class.  The model runs with
// poison_arena on, as the OCR check's do.  Needs the model and an Intel GPU
// (skip 77 without either).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <print>
#include <span>
#include <string>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "grparse_inference_model.h"
#include "grparse_session_ep.h"
#include "level_zero_model.h"
#include "levelzero/device.h"
#include "support/check.h"

namespace {

namespace fs = std::filesystem;
using grparse::Tensor;
using grparse::TensorElement;
using grparse::TensorView;
using grparse_test::require;

constexpr int kSide = 224;
constexpr float kMean[3] = {0.485F, 0.456F, 0.406F};
constexpr float kStd[3] = {0.47853944F, 0.4732864F, 0.47434163F};

// The figure classifier's preprocessing (src/figure_classifier.cpp).
std::vector<float> crop_tensor(const cv::Mat& image) {
  cv::Mat resized;
  cv::resize(image, resized, cv::Size(kSide, kSide));
  std::vector<float> tensor(size_t{3} * kSide * kSide);
  for (int y = 0; y < kSide; ++y) {
    for (int x = 0; x < kSide; ++x) {
      for (int c = 0; c < 3; ++c) {
        tensor[(size_t(c) * kSide + size_t(y)) * kSide + size_t(x)] =
            (static_cast<float>(resized.at<cv::Vec3b>(y, x)[2 - c]) / 255.0F - kMean[c]) / kStd[c];
      }
    }
  }
  return tensor;
}

}  // namespace

int main() {
  const char* models_env = std::getenv("GRPARSE_TEST_MODELS_DIR");
  const char* data_env = std::getenv("GRPARSE_TEST_DATA_DIR");
  const fs::path model_path = fs::path(models_env ? models_env : "models") / "figure_classifier.onnx";
  if (!fs::is_regular_file(model_path)) {
    std::println("level-zero-figure-test: skipped, no {}", model_path.string());
    return grparse_test::missing_model_exit_code();
  }
  try {
    (void)grparse::levelzero::Device::shared(0);
  } catch (const std::exception& error) {
    std::println("level-zero-figure-test: skipped, no Level Zero GPU ({})", error.what());
    return 77;
  }
  return grparse_test::run_test_main(
      "level-zero-figure-test", "the native figure classifier matches ONNX Runtime on CPU",
      {[&] {
        Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "level-zero-figure-test");
        const auto reference =
            grparse::wrap_ort_session(grparse::make_cpu_session(env, model_path, grparse::kIntraOpProcessDefault));
        const auto native = grparse::make_level_zero_model(model_path, 0, {.poison_arena = true, .split_sums = true});
        for (const char* file : {"bar_chart.png", "qr_code.png", "span_table.png", "report_page.png"}) {
          const cv::Mat image = cv::imread((fs::path(data_env ? data_env : "tests/data") / file).string(), cv::IMREAD_COLOR);
          require(!image.empty(), std::format("cannot read tests/data/{}", file));
          const std::vector<float> tensor = crop_tensor(image);
          const TensorView input{TensorElement::kFloat32, tensor.data(), {1, 3, kSide, kSide}};
          const std::vector<Tensor> want = reference->run(std::span(&input, 1));
          const auto started = std::chrono::steady_clock::now();
          const std::vector<Tensor> got = native->run(std::span(&input, 1));
          const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
          require(got[0].shape == want[0].shape, std::format("{}: the output's shape differs", file));
          const size_t classes = want[0].element_count();
          const float* a = want[0].floats();
          const float* b = got[0].floats();
          float worst = 0.0F;
          for (size_t i = 0; i < classes; ++i) worst = std::max(worst, std::abs(a[i] - b[i]));
          const size_t best_want = size_t(std::max_element(a, a + classes) - a);
          const size_t best_got = size_t(std::max_element(b, b + classes) - b);
          std::println("level-zero-figure-test: {}: class {} (reference {}), logits within {:.2e}, {:.1f} ms", file,
                       best_got, best_want, worst, ms);
          require(best_got == best_want, std::format("{}: class {} where the reference has {}", file, best_got, best_want));
          require(worst < 1e-3F, std::format("{}: a logit differs by {}", file, worst));
        }
      }});
}
