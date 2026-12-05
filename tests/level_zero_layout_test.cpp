// The layout detectors on the Level Zero graph runtime against ONNX Runtime's
// CPU provider, in process, on real pages.
//
// The query detector (layout_heron.onnx): every query the reference scores
// 0.2 or more (the decode keeps none under 0.3) is there with its label, its
// score and its box within float noise.  Two queries of near-equal score may
// swap ranks, and a query the model barely scores moves more than that: six
// decoder layers refine a box from the one before, and each amplifies the
// last bit of a sum taken in another order.
//
// The anchor-free detector (layout_publaynet.onnx, GRPARSE_LAYOUT_MODEL=picodet),
// when its file is there: each of its eight outputs within float noise.
//
// Both run as the server runs them (split_sums) and with poison_arena on
// (the arena is NaN before a call), so a kernel that reads memory it was not
// given fails here instead of passing on stale data.  Needs the query
// detector's file and an Intel GPU (skip 77 without either).
#include <algorithm>
#include <array>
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

constexpr int kSide = 640;
constexpr size_t kQueries = 300;

// The layout engine's preprocessing: resized to the square, RGB planes, bytes.
std::vector<uint8_t> page_bytes(const cv::Mat& image) {
  cv::Mat resized;
  cv::resize(image, resized, cv::Size(kSide, kSide), 0, 0, cv::INTER_LINEAR);
  std::vector<uint8_t> pixels(size_t{3} * kSide * kSide);
  for (int y = 0; y < kSide; ++y) {
    for (int x = 0; x < kSide; ++x) {
      for (int c = 0; c < 3; ++c) {
        pixels[(size_t(c) * kSide + size_t(y)) * kSide + size_t(x)] = resized.at<cv::Vec3b>(y, x)[2 - c];
      }
    }
  }
  return pixels;
}

// The anchor-free detector's preprocessing (src/layout_engine.cpp): 608 x 800, loaded channel order, normalized.
std::vector<float> grid_tensor(const cv::Mat& image) {
  constexpr int kHeight = 800, kWidth = 608;
  constexpr float kMean[3] = {0.485F, 0.456F, 0.406F}, kStd[3] = {0.229F, 0.224F, 0.225F};
  cv::Mat resized;
  cv::resize(image, resized, cv::Size(kWidth, kHeight));
  std::vector<float> tensor(size_t{3} * kHeight * kWidth);
  for (int y = 0; y < kHeight; ++y) {
    for (int x = 0; x < kWidth; ++x) {
      for (int c = 0; c < 3; ++c) {
        tensor[(size_t(c) * kHeight + size_t(y)) * kWidth + size_t(x)] =
            (static_cast<float>(resized.at<cv::Vec3b>(y, x)[c]) / 255.0F - kMean[c]) / kStd[c];
      }
    }
  }
  return tensor;
}

const Tensor& named(const grparse::InferenceModel& model, const std::vector<Tensor>& outputs, const char* name) {
  const auto& names = model.output_names();
  return outputs.at(size_t(std::ranges::find(names, name) - names.begin()));
}

}  // namespace

int main() {
  const char* models_env = std::getenv("GRPARSE_TEST_MODELS_DIR");
  const char* data_env = std::getenv("GRPARSE_TEST_DATA_DIR");
  const fs::path model_path = fs::path(models_env ? models_env : "models") / "layout_heron.onnx";
  if (!fs::is_regular_file(model_path)) {
    std::println("level-zero-layout-test: skipped, no {}", model_path.string());
    return grparse_test::missing_model_exit_code();
  }
  try {
    (void)grparse::levelzero::Device::shared(0);
  } catch (const std::exception& error) {
    std::println("level-zero-layout-test: skipped, no Level Zero GPU ({})", error.what());
    return 77;
  }
  return grparse_test::run_test_main(
      "level-zero-layout-test", "the native layout detector matches ONNX Runtime on CPU",
      {[&] {
        Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "level-zero-layout-test");
        const auto reference =
            grparse::wrap_ort_session(grparse::make_cpu_session(env, model_path, grparse::kIntraOpProcessDefault));
        const auto native = grparse::make_level_zero_model(model_path, 0, {.poison_arena = true, .split_sums = true});
        require(native->input_names() == reference->input_names(), "the native model declares the file's inputs");
        require(native->output_names() == reference->output_names(), "the native model declares the file's outputs");
        for (const char* file : {"report_page.png", "span_table.png", "bar_chart.png"}) {
          const cv::Mat image = cv::imread((fs::path(data_env ? data_env : "tests/data") / file).string(), cv::IMREAD_COLOR);
          require(!image.empty(), std::format("cannot read tests/data/{}", file));
          const std::vector<uint8_t> pixels = page_bytes(image);
          const std::array<int64_t, 2> size = {image.cols, image.rows};
          const std::array<TensorView, 2> inputs = {TensorView{TensorElement::kUInt8, pixels.data(), {1, 3, kSide, kSide}},
                                                    TensorView{TensorElement::kInt64, size.data(), {1, 2}}};
          const std::vector<Tensor> want = reference->run(inputs);
          const auto started = std::chrono::steady_clock::now();
          const std::vector<Tensor> got = native->run(inputs);
          const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
          const Tensor& want_scores = named(*reference, want, "scores");
          const Tensor& got_scores = named(*native, got, "scores");
          require(got_scores.shape == want_scores.shape && got_scores.element_count() == kQueries,
                  std::format("{}: the scores' shape differs", file));
          const int64_t* want_labels = named(*reference, want, "labels").int64s();
          const int64_t* got_labels = named(*native, got, "labels").int64s();
          const float* want_boxes = named(*reference, want, "boxes").floats();
          const float* got_boxes = named(*native, got, "boxes").floats();
          // Queries are compared as a set: two of near-equal score may swap ranks, and each
          // reference query above the floor must be there with its label, score and box.
          constexpr float kFloor = 0.2F;
          size_t moved = 0, compared = 0;
          float worst_score = 0.0F, worst_box = 0.0F;
          for (size_t q = 0; q < kQueries; ++q) {
            moved += want_labels[q] != got_labels[q] || std::abs(want_boxes[q * 4] - got_boxes[q * 4]) > 0.05F;
            if (want_scores.floats()[q] < kFloor) continue;
            ++compared;
            float best_box = INFINITY, best_score = INFINITY;
            for (size_t g = 0; g < kQueries; ++g) {
              if (got_labels[g] != want_labels[q]) continue;
              float box = 0.0F;
              for (size_t side = 0; side < 4; ++side) {
                box = std::max(box, std::abs(want_boxes[q * 4 + side] - got_boxes[g * 4 + side]));
              }
              if (box < best_box) {
                best_box = box;
                best_score = std::abs(want_scores.floats()[q] - got_scores.floats()[g]);
              }
            }
            worst_box = std::max(worst_box, best_box);
            worst_score = std::max(worst_score, best_score);
          }
          std::println("level-zero-layout-test: {}: {} queries scoring {} or more, scores within {:.2e}, boxes within "
                       "{:.2e} px of {}x{}; {} of {} ranks hold another query; {:.1f} ms",
                       file, compared, kFloor, worst_score, worst_box, image.cols, image.rows, moved, kQueries, ms);
          require(compared > 0, std::format("{}: the reference finds nothing", file));
          require(worst_box < 0.05F, std::format("{}: a box differs by {} px", file, worst_box));
          require(worst_score < 1e-3F, std::format("{}: a score differs by {}", file, worst_score));
        }
      },
       [&] {
         const fs::path grid_path = model_path.parent_path() / "layout_publaynet.onnx";
         // A deployment carries the detector GRPARSE_LAYOUT_MODEL names (the published
         // models image holds the query detector alone), so this file may be absent
         // where models are otherwise required.
         if (!fs::is_regular_file(grid_path)) {
           std::println("level-zero-layout-test: the anchor-free detector is not checked, no {}", grid_path.string());
           return;
         }
         Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "level-zero-layout-test");
         const auto reference =
             grparse::wrap_ort_session(grparse::make_cpu_session(env, grid_path, grparse::kIntraOpProcessDefault));
         const auto native = grparse::make_level_zero_model(grid_path, 0, {.poison_arena = true, .split_sums = true});
         require(native->output_names() == reference->output_names(), "the anchor-free model declares the file's outputs");
         for (const char* file : {"report_page.png", "span_table.png"}) {
           const cv::Mat image = cv::imread((fs::path(data_env ? data_env : "tests/data") / file).string(), cv::IMREAD_COLOR);
           require(!image.empty(), std::format("cannot read tests/data/{}", file));
           const std::vector<float> tensor = grid_tensor(image);
           const TensorView input{TensorElement::kFloat32, tensor.data(), {1, 3, 800, 608}};
           const std::vector<Tensor> want = reference->run(std::span(&input, 1));
           const std::vector<Tensor> got = native->run(std::span(&input, 1));
           float worst = 0.0F;
           for (size_t output = 0; output < want.size(); ++output) {
             require(got[output].shape == want[output].shape, std::format("{}: output {}'s shape differs", file, output));
             for (size_t i = 0; i < want[output].element_count(); ++i) {
               worst = std::max(worst, std::abs(want[output].floats()[i] - got[output].floats()[i]));
             }
           }
           std::println("level-zero-layout-test: {}: the anchor-free detector's {} outputs within {:.2e}", file,
                        want.size(), worst);
           require(worst < 1e-3F, std::format("{}: an anchor-free output differs by {}", file, worst));
         }
       }});
}
