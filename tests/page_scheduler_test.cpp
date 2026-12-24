#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <opencv2/imgcodecs.hpp>

#include "grparse/page_scheduler.h"
#include "grparse/document_assembly.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"
#include "../src/targets/sha256.h"

namespace {

using namespace std::chrono_literals;

using grparse_test::require;

class FakeSource final : public grparse::PageSource {
 public:
  explicit FakeSource(int pages) : pages_(pages) {}
  int page_count() const override { return pages_; }
  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }

 private:
  int pages_;
};

class FakeRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    const int page_number = image.at<unsigned char>(0, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds((8 - page_number % 8) * 2));
    calls.fetch_add(1);
    return grparse::OcrPage{100, 100,
                            {{"page-" + std::to_string(page_number), {{0, 0}, {1, 0}, {1, 1}, {0, 1}}}}};
  }

  std::atomic<int> calls{0};
};

class DigitalSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 3; }

  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    grparse::OcrPage page{100, 100,
                          {{"digital-" + std::to_string(page_number),
                            {{0, 0}, {1, 0}, {1, 1}, {0, 1}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    return page;
  }

  cv::Mat render_page(int) const override {
    throw std::runtime_error("digital pages must not be rasterized");
  }
};

struct Result {
  std::mutex mutex;
  std::condition_variable changed;
  int total_pages = 0;
  std::vector<int> completed_pages;
  std::map<int, std::shared_ptr<const grparse::OcrPage>> pages;
  std::exception_ptr failure;
  bool finished = false;
  int finish_calls = 0;
};

grparse::PageScheduler::Callbacks callbacks_for(Result* result) {
  return {[result](int total_pages) {
            std::lock_guard<std::mutex> lock(result->mutex);
            result->total_pages = total_pages;
            result->changed.notify_all();
          },
          [result](int page_number, std::shared_ptr<const grparse::OcrPage> page) {
            std::lock_guard<std::mutex> lock(result->mutex);
            result->completed_pages.push_back(page_number);
            result->pages.emplace(page_number, std::move(page));
            return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
          },
          [result](std::exception_ptr failure) {
            std::lock_guard<std::mutex> lock(result->mutex);
            result->failure = std::move(failure);
            result->finished = true;
            ++result->finish_calls;
            result->changed.notify_all();
          }};
}

void wait_until_finished(Result* result) {
  std::unique_lock<std::mutex> lock(result->mutex);
  require(result->changed.wait_for(lock, 10s, [&] { return result->finished; }), "scheduler timed out");
}

void verify_pipeline_and_metrics() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<FakeSource>(6); });
  Result result;
  const auto ticket = scheduler.submit(std::make_shared<const std::string>("memory"), false,
                                       callbacks_for(&result));
  require(ticket.valid(), "scheduler ticket should be live");
  wait_until_finished(&result);

  std::lock_guard<std::mutex> lock(result.mutex);
  require(!result.failure, "scheduler returned a failure");
  require(result.total_pages == 6, "scheduler page count");
  require(result.completed_pages.size() == 6, "scheduler completion count");
  const auto metrics = scheduler.metrics();
  require(metrics.documents_submitted == 1, "submitted metric");
  require(metrics.pages_rendered == 6, "rendered metric");
  require(metrics.pages_recognized == 6, "recognized metric");
  require(metrics.inference_busy_ns > 0, "inference busy time must accumulate");
  uint64_t delivered = 0;
  for (const uint64_t bucket : metrics.page_latency) delivered += bucket;
  require(delivered == 6, "every completed page must land in one latency bucket");
}

// Whether two recognized pages are the same page: every field assembly
// reads.
bool same_page(const grparse::OcrPage& a, const grparse::OcrPage& b) {
  const auto same_line = [](const grparse::OcrLine& x, const grparse::OcrLine& y) {
    return x.text == y.text && x.polygon == y.polygon && x.confidence == y.confidence &&
           x.origin == y.origin && x.font_name == y.font_name &&
           x.font_size_pt == y.font_size_pt && x.flipped == y.flipped;
  };
  const auto same_region = [](const grparse::LayoutRegion& x, const grparse::LayoutRegion& y) {
    return x.label == y.label && x.confidence == y.confidence && x.left == y.left &&
           x.top == y.top && x.right == y.right && x.bottom == y.bottom;
  };
  return a.width == b.width && a.height == b.height && a.source == b.source &&
         a.skip_ocr == b.skip_ocr && a.rotation_degrees == b.rotation_degrees &&
         a.layout_model == b.layout_model && a.preview_png == b.preview_png &&
         a.text_layer_replaced == b.text_layer_replaced &&
         std::ranges::equal(a.lines, b.lines, same_line) &&
         std::ranges::equal(a.regions, b.regions, same_region);
}

// The page sequence a document produces does not depend on the worker
// counts that produced it: one worker per stage and four per stage, with
// the jittered recognizer finishing pages out of order, deliver the same
// OcrPage for every page number.
void verify_worker_count_does_not_change_pages() {
  static constexpr int kPages = 24;
  const auto run_with = [](size_t workers) {
    FakeRecognizer recognizer;
    grparse::PageScheduler scheduler(
        recognizer,
        grparse::PageScheduler::Options{
            .render_workers = workers,
            .inference_workers = workers,
            .assembly_workers = workers,
            .page_window = 8,
        },
        [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
          return std::make_shared<FakeSource>(kPages);
        });
    auto result = std::make_unique<Result>();
    scheduler.submit(std::make_shared<const std::string>("memory"), false,
                     callbacks_for(result.get()));
    wait_until_finished(result.get());
    std::lock_guard<std::mutex> lock(result->mutex);
    require(!result->failure, "worker-count scheduler returned a failure");
    require(result->total_pages == kPages && result->pages.size() == static_cast<size_t>(kPages),
            "every page is delivered once");
    return std::move(result->pages);
  };
  const auto one = run_with(1);
  const auto four = run_with(4);
  for (int page_number = 1; page_number <= kPages; ++page_number) {
    require(one.contains(page_number) && four.contains(page_number),
            "page " + std::to_string(page_number) + " is delivered under both worker counts");
    require(same_page(*one.at(page_number), *four.at(page_number)),
            "page " + std::to_string(page_number) +
                " differs between one worker and four per stage");
  }
}

void verify_cancellation_drains_bounded_work() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<FakeSource>(20); });
  Result result;
  const auto ticket = scheduler.submit(std::make_shared<const std::string>("memory"), false,
                                       callbacks_for(&result));
  {
    std::unique_lock<std::mutex> lock(result.mutex);
    require(result.changed.wait_for(lock, 5s, [&] { return result.total_pages == 20; }),
            "scheduler did not inspect document");
  }
  ticket.cancel();
  wait_until_finished(&result);
  require(!result.failure, "cancellation should not become an internal failure");
  require(result.finish_calls == 1, "cancellation must finish exactly once");
  require(scheduler.metrics().pages_cancelled > 0, "cancelled page metric");
}

void verify_digital_pages_bypass_render_and_inference() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<DigitalSource>(); });
  Result result;
  scheduler.submit(std::make_shared<const std::string>("memory"), true, callbacks_for(&result));
  wait_until_finished(&result);

  require(!result.failure, "digital scheduler returned a failure");
  require(result.completed_pages.size() == 3, "digital completion count");
  require(recognizer.calls.load() == 0, "digital text must bypass RapidOCR");
  const auto metrics = scheduler.metrics();
  require(metrics.pages_read_digitally == 3, "digital page metric");
  require(metrics.pages_rendered == 0 && metrics.pages_recognized == 0,
          "digital pages must not enter render or inference queues");
}

// Full digital coverage but with a renderable raster, for layout labelling.
class RenderableDigitalSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 2; }

  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    grparse::OcrPage page{100, 100,
                          {{"digital-" + std::to_string(page_number),
                            {{0, 0}, {40, 0}, {40, 8}, {0, 8}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    return page;
  }

  cv::Mat render_page(int) const override { return cv::Mat(4, 4, CV_8UC3, cv::Scalar(255)); }
};

class FakeDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    calls.fetch_add(1);
    return regions;
  }
  std::vector<grparse::LayoutRegion> regions = {grparse::LayoutRegion{"title", 0.9F, 0, 0, 50, 10}};
  std::atomic<int> calls{0};
};

void verify_layout_labels_digital_pages_without_ocr() {
  FakeRecognizer recognizer;
  FakeDetector detector;
  grparse::PageScheduler scheduler(
      recognizer, {2, 2, 2, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RenderableDigitalSource>();
      },
      &detector);
  Result result;
  std::mutex pages_mutex;
  std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
  auto callbacks = callbacks_for(&result);
  callbacks.on_page = [&](int page_number, std::shared_ptr<const grparse::OcrPage> page) {
    {
      std::lock_guard<std::mutex> lock(pages_mutex);
      delivered.push_back(std::move(page));
    }
    std::lock_guard<std::mutex> lock(result.mutex);
    result.completed_pages.push_back(page_number);
    return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
  };
  scheduler.submit(std::make_shared<const std::string>("memory"), true, std::move(callbacks));
  wait_until_finished(&result);

  require(!result.failure, "layout-labelled digital document failed");
  require(result.completed_pages.size() == 2, "layout digital completion count");
  require(recognizer.calls.load() == 0, "full digital coverage must still bypass RapidOCR");
  require(detector.calls.load() == 2, "every page must pass through layout detection");
  {
    std::lock_guard<std::mutex> lock(pages_mutex);
    for (const auto& page : delivered) {
      require(page->source == grparse::OcrPage::Source::kDigitalPdf,
              "digital text must survive the layout pass");
      require(page->regions.size() == 1 && page->regions.front().label == "title",
              "layout regions must ride on the delivered page");
    }
  }
  const auto metrics = scheduler.metrics();
  require(metrics.pages_rendered == 2, "layout requires the raster even for digital pages");
  require(metrics.pages_layout_labelled == 2, "layout metric must count labelled pages");
  require(metrics.pages_recognized == 0, "OCR remains selective under layout");
}

// One text-layer PDF page with a chart on it: the embedded layer settles the
// page, so only its image areas are recognized. The detector below finds the
// chart as a picture; the PDF also places an image no region covers, large
// enough to be read on its own.
class ChartPageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }

  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    grparse::OcrPage page{200, 200,
                          {{"digital text", {{0, 0}, {40, 0}, {40, 8}, {0, 8}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    page.image_placements = {cv::Rect(130, 150, 60, 40)};
    return page;
  }

  cv::Mat render_page(int) const override { return cv::Mat(200, 200, CV_8UC3, cv::Scalar(255)); }
};

// The same document at the OCR DPI (300 over 200): a raster half again as
// large, or a backend that refuses the render.
class SharperChartSource final : public grparse::PageSource {
 public:
  explicit SharperChartSource(bool fails) : fails_(fails) {}
  int page_count() const override { return 1; }
  cv::Mat render_page(int) const override {
    if (fails_) throw std::runtime_error("sharper render refused");
    return cv::Mat(300, 300, CV_8UC3, cv::Scalar(255));
  }

 private:
  bool fails_;
};

// Reads one label out of every crop and remembers how large the crop was,
// which is how the tests tell a read of the sharper raster from a read of
// the page raster.
class CropRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    {
      const std::lock_guard<std::mutex> lock(mutex);
      crops.push_back(image.size());
    }
    return grparse::OcrPage{image.cols, image.rows,
                            {{"label", {{6, 6}, {24, 6}, {24, 14}, {6, 14}}, 0.9F}}};
  }

  std::mutex mutex;
  std::vector<cv::Size> crops;
};

struct ChartRun {
  std::shared_ptr<const grparse::OcrPage> page;
  std::vector<cv::Size> crops;
  uint64_t pages_at_page_resolution = 0;
  // What assembly says about the page, the form the caller receives.
  std::vector<grparse::Warning> warnings;
  std::string picture_ref;
};

ChartRun read_chart_page(bool pdf, double ocr_image_dpi, bool sharper_render_fails) {
  CropRecognizer recognizer;
  FakeDetector detector;
  detector.regions = {grparse::LayoutRegion{"picture", 0.9F, 20, 40, 120, 140}};
  grparse::PageScheduler::Options options{2, 2, 2, 2, 1, 1, 1};
  options.ocr_image_dpi = ocr_image_dpi;
  grparse::PageScheduler scheduler(
      recognizer, options,
      [sharper_render_fails](std::shared_ptr<const std::string>, bool, double render_dpi,
                             const std::string&) -> std::shared_ptr<grparse::PageSource> {
        if (render_dpi > grparse::kDefaultRenderDpi) {
          return std::make_shared<SharperChartSource>(sharper_render_fails);
        }
        return std::make_shared<ChartPageSource>();
      },
      &detector);
  Result result;
  scheduler.submit(std::make_shared<const std::string>("memory"), pdf, callbacks_for(&result));
  wait_until_finished(&result);
  require(!result.failure, "a chart page is read whether or not its sharper render works");
  require(result.pages.size() == 1, "the chart page is delivered");

  ChartRun run;
  run.page = result.pages.at(1);
  run.crops = recognizer.crops;
  run.pages_at_page_resolution = scheduler.metrics().pages_picture_ocr_at_page_resolution;
  grparse::AssemblyCursor cursor;
  ai::pipestream::parse::v1::PageData data;
  grparse::append_page_data(*run.page, 1, &cursor, &data, &run.warnings);
  require(data.pictures_size() == 1, "the chart is the page's one picture item");
  run.picture_ref = data.pictures(0).self_ref();
  return run;
}

// Text-layer PDF pages read their image areas from a second, sharper render
// (Options::ocr_image_dpi). When that render fails the areas are still
// read, from the page raster, where small text in a chart reads worse or
// not at all. That weaker read must not pass for the configured one: the
// page carries the failure and its cause, the picture read that way is
// marked, the fallback is counted, and assembly turns both into typed
// warnings. A source with nothing sharper to render (a raster input, or no
// OCR DPI above the render DPI) reads the page raster by design and says
// nothing.
void verify_a_failed_sharper_render_is_kept_on_the_page() {
  namespace docv1 = ai::pipestream::document::v1;
  const std::vector<cv::Size> page_raster_crops = {cv::Size(100, 100), cv::Size(60, 40)};

  const ChartRun failed = read_chart_page(/*pdf=*/true, 300.0, /*sharper_render_fails=*/true);
  require(failed.crops == page_raster_crops,
          "with the sharper render gone both image areas are read from the page raster");
  require(failed.page->sharper_render_failure.has_value(),
          "the page must say its sharper render failed");
  require(failed.page->sharper_render_failure->cause.contains("sharper render refused") &&
              failed.page->sharper_render_failure->reads == 2,
          "with the backend's reason and how many reads fell back: '" +
              failed.page->sharper_render_failure->cause + "', " +
              std::to_string(failed.page->sharper_render_failure->reads));
  require(failed.page->regions.size() == 1 && failed.page->regions[0].read_at_page_resolution,
          "the picture read from the page raster is marked");
  require(failed.pages_at_page_resolution == 1, "the fallback is counted, once for the page");
  require(failed.warnings.size() == 2,
          "one warning for the picture, one for the placement no item stands for: " +
              std::to_string(failed.warnings.size()));
  bool picture_named = false;
  bool page_named = false;
  for (const grparse::Warning& warning : failed.warnings) {
    require(warning.code == docv1::WARNING_CODE_PICTURE_OCR_AT_PAGE_RESOLUTION &&
                warning.page_no == 1,
            "each warning is typed and names the page: " + warning.message);
    if (warning.item_ref == failed.picture_ref) picture_named = true;
    if (warning.item_ref.empty()) page_named = true;
  }
  require(picture_named && page_named, "the picture item is named, and the page for the rest");

  const ChartRun sharp = read_chart_page(/*pdf=*/true, 300.0, /*sharper_render_fails=*/false);
  require(sharp.crops == std::vector<cv::Size>{cv::Size(150, 150), cv::Size(90, 60)},
          "a sharper render that works is what the image areas are read from");
  require(!sharp.page->sharper_render_failure.has_value() &&
              !sharp.page->regions[0].read_at_page_resolution &&
              sharp.pages_at_page_resolution == 0 && sharp.warnings.empty(),
          "and nothing is reported");

  const ChartRun raster = read_chart_page(/*pdf=*/false, 300.0, /*sharper_render_fails=*/true);
  require(raster.crops == page_raster_crops, "a raster input has only its own pixels to read");
  require(!raster.page->sharper_render_failure.has_value() &&
              !raster.page->regions[0].read_at_page_resolution &&
              raster.pages_at_page_resolution == 0 && raster.warnings.empty(),
          "which is no failure: nothing sharper was there to render");

  const ChartRun unconfigured = read_chart_page(/*pdf=*/true, 0.0, /*sharper_render_fails=*/true);
  require(unconfigured.crops == page_raster_crops &&
              !unconfigured.page->sharper_render_failure.has_value() &&
              unconfigured.pages_at_page_resolution == 0 && unconfigured.warnings.empty(),
          "a deployment that asks for no sharper render reads the page raster and reports nothing");
}

class FakeStructurer final : public grparse::TableStructurer {
 public:
  grparse::TableStructure recognize(const cv::Mat& crop) override {
    calls.fetch_add(1);
    crop_width.store(crop.cols);
    crop_height.store(crop.rows);
    grparse::TableStructure structure;
    structure.rows = 1;
    structure.cols = 1;
    structure.cells = {grparse::StructuredCell{0, 0, 1, 1, false, 0, 0, 2, 2}};
    return structure;
  }
  std::atomic<int> calls{0};
  std::atomic<int> crop_width{0};
  std::atomic<int> crop_height{0};
};

// Structure runs once per table region on the clipped crop, and its cells
// arrive shifted into page coordinates.
void verify_table_structure_runs_on_crops() {
  FakeRecognizer recognizer;
  FakeDetector detector;
  detector.regions = {
      grparse::LayoutRegion{"table", 0.8F, 1, 1, 3, 3},
      grparse::LayoutRegion{"title", 0.9F, 0, 0, 50, 10},
  };
  FakeStructurer structurer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 2, 2, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RenderableDigitalSource>();
      },
      &detector, &structurer);
  Result result;
  std::mutex pages_mutex;
  std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
  auto callbacks = callbacks_for(&result);
  callbacks.on_page = [&](int page_number, std::shared_ptr<const grparse::OcrPage> page) {
    {
      std::lock_guard<std::mutex> lock(pages_mutex);
      delivered.push_back(std::move(page));
    }
    std::lock_guard<std::mutex> lock(result.mutex);
    result.completed_pages.push_back(page_number);
    return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
  };
  scheduler.submit(std::make_shared<const std::string>("memory"), true, std::move(callbacks));
  wait_until_finished(&result);

  require(!result.failure, "table-structure document failed");
  require(structurer.calls.load() == 2, "one structure call per table region per page");
  require(structurer.crop_width.load() == 2 && structurer.crop_height.load() == 2,
          "structure must see the clipped crop, not the full raster");
  {
    std::lock_guard<std::mutex> lock(pages_mutex);
    for (const auto& page : delivered) {
      const auto& table = page->regions[0];
      require(table.label == "table" && table.structured_cells.size() == 1,
              "structured cells must ride on the delivered table region");
      const auto& cell = table.structured_cells[0];
      require(cell.left == 1 && cell.top == 1 && cell.right == 3 && cell.bottom == 3,
              "cells must shift from crop to page coordinates");
      require(page->regions[1].structured_cells.empty(),
              "non-table regions must stay unstructured");
    }
  }
  require(scheduler.metrics().tables_structured == 2, "structure metric must count table crops");
}

// Docling do_table_structure=false skips the structurer even when one is
// installed on the scheduler.
void verify_do_table_structure_false_skips_structure() {
  FakeRecognizer recognizer;
  FakeDetector detector;
  detector.regions = {grparse::LayoutRegion{"table", 0.8F, 1, 1, 3, 3}};
  FakeStructurer structurer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 2, 2, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RenderableDigitalSource>();
      },
      &detector, &structurer);
  grparse::PageScheduler::OcrTuning tuning;
  tuning.do_table_structure = false;
  Result result;
  scheduler.submit(std::make_shared<const std::string>("memory"), true, tuning,
                   callbacks_for(&result));
  wait_until_finished(&result);

  require(!result.failure, "do_table_structure=false document failed");
  require(structurer.calls.load() == 0, "structure must not run when the option is false");
  require(scheduler.metrics().tables_structured == 0, "structure metric stays at zero");
}

class FakeClassifier final : public grparse::FigureClassifierBase {
 public:
  std::vector<grparse::FigureClass> classify(const cv::Mat& crop) override {
    calls.fetch_add(1);
    crop_width.store(crop.cols);
    return classes;
  }
  std::vector<grparse::FigureClass> classes = {{"bar_chart", 0.9F}, {"other", 0.1F}};
  std::atomic<int> calls{0};
  std::atomic<int> crop_width{0};
};

// Classification runs once per figure region on its clipped crop and the
// sorted classes ride on the delivered region.
void verify_figure_classification_runs_on_crops() {
  FakeRecognizer recognizer;
  FakeDetector detector;
  detector.regions = {
      grparse::LayoutRegion{"picture", 0.8F, 1, 1, 3, 3},
      grparse::LayoutRegion{"title", 0.9F, 0, 0, 50, 10},
  };
  FakeClassifier classifier;
  grparse::PageScheduler scheduler(
      recognizer, {2, 2, 2, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RenderableDigitalSource>();
      },
      &detector, nullptr, &classifier);
  Result result;
  std::mutex pages_mutex;
  std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
  auto callbacks = callbacks_for(&result);
  callbacks.on_page = [&](int page_number, std::shared_ptr<const grparse::OcrPage> page) {
    {
      std::lock_guard<std::mutex> lock(pages_mutex);
      delivered.push_back(std::move(page));
    }
    std::lock_guard<std::mutex> lock(result.mutex);
    result.completed_pages.push_back(page_number);
    return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
  };
  scheduler.submit(std::make_shared<const std::string>("memory"), true, std::move(callbacks));
  wait_until_finished(&result);

  require(!result.failure, "figure-classification document failed");
  require(classifier.calls.load() == 2, "one classification per figure region per page");
  require(classifier.crop_width.load() == 2, "classifier must see the clipped crop");
  {
    std::lock_guard<std::mutex> lock(pages_mutex);
    for (const auto& page : delivered) {
      require(page->regions[0].figure_classes.size() == 2 &&
                  page->regions[0].figure_classes[0].label == "bar_chart",
              "classes must ride on the delivered figure region");
      require(page->regions[1].figure_classes.empty(),
              "non-figure regions must stay unclassified");
    }
  }
  require(scheduler.metrics().figures_classified == 2,
          "classification metric must count figure crops");
}

// The scheduler says which optional model passes it runs, which is what the
// parse surfaces read to tell a caller what a document went without (#410).
// Table structure and figure classification work on layout's regions, so an
// engine installed without a detector is not a pass that runs.
void verify_model_passes_name_the_engines_that_run() {
  FakeRecognizer recognizer;
  FakeDetector detector;
  FakeStructurer structurer;
  FakeClassifier classifier;
  const auto passes_of = [&](grparse::RegionDetector* layout, grparse::TableStructurer* tables,
                             grparse::FigureClassifierBase* figures) {
    grparse::PageScheduler scheduler(
        recognizer, {2, 2, 2, 2, 1, 1, 1},
        [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
          return std::make_shared<FakeSource>(1);
        },
        layout, tables, figures);
    return scheduler.model_passes();
  };
  const auto none = passes_of(nullptr, nullptr, nullptr);
  require(!none.layout && !none.table_structure && !none.figure_classification,
          "a scheduler with no engine installed runs none of the passes");
  const auto all = passes_of(&detector, &structurer, &classifier);
  require(all.layout && all.table_structure && all.figure_classification,
          "every installed engine is a pass that runs");
  const auto layout_only = passes_of(&detector, nullptr, nullptr);
  require(layout_only.layout && !layout_only.table_structure &&
              !layout_only.figure_classification,
          "layout alone runs neither pass that works on its regions");
  const auto no_layout = passes_of(nullptr, &structurer, &classifier);
  require(!no_layout.layout && !no_layout.table_structure && !no_layout.figure_classification,
          "without layout there are no regions, so neither dependent pass runs");
}

// Docling do_picture_classification=false skips the classifier even when one
// is installed on the scheduler.
void verify_do_picture_classification_false_skips() {
  FakeRecognizer recognizer;
  FakeDetector detector;
  detector.regions = {grparse::LayoutRegion{"picture", 0.8F, 1, 1, 3, 3}};
  FakeClassifier classifier;
  grparse::PageScheduler scheduler(
      recognizer, {2, 2, 2, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RenderableDigitalSource>();
      },
      &detector, nullptr, &classifier);
  grparse::PageScheduler::OcrTuning tuning;
  tuning.do_picture_classification = false;
  Result result;
  scheduler.submit(std::make_shared<const std::string>("memory"), true, tuning,
                   callbacks_for(&result));
  wait_until_finished(&result);

  require(!result.failure, "do_picture_classification=false document failed");
  require(classifier.calls.load() == 0, "classifier must not run when the option is false");
  require(scheduler.metrics().figures_classified == 0, "classification metric stays at zero");
}

// With picture capture enabled, figure regions arrive carrying a PNG crop of
// the raster while other regions stay byte-free.
void verify_picture_capture_encodes_figure_crops() {
  FakeRecognizer recognizer;
  FakeDetector detector;
  detector.regions = {
      grparse::LayoutRegion{"picture", 0.8F, 0, 0, 3, 3},
      grparse::LayoutRegion{"title", 0.9F, 0, 0, 50, 10},
  };
  grparse::PageScheduler::Options options{2, 2, 2, 2, 1, 1, 1};
  options.capture_picture_images = true;
  grparse::PageScheduler scheduler(
      recognizer, options,
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RenderableDigitalSource>();
      },
      &detector);
  Result result;
  std::mutex pages_mutex;
  std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
  auto callbacks = callbacks_for(&result);
  callbacks.on_page = [&](int page_number, std::shared_ptr<const grparse::OcrPage> page) {
    {
      std::lock_guard<std::mutex> lock(pages_mutex);
      delivered.push_back(std::move(page));
    }
    std::lock_guard<std::mutex> lock(result.mutex);
    result.completed_pages.push_back(page_number);
    return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
  };
  scheduler.submit(std::make_shared<const std::string>("memory"), true, std::move(callbacks));
  wait_until_finished(&result);

  require(!result.failure, "picture-capture document failed");
  std::lock_guard<std::mutex> lock(pages_mutex);
  require(delivered.size() == 2, "picture-capture delivery count");
  for (const auto& page : delivered) {
    require(page->regions.size() == 2, "both regions must survive capture");
    const auto& figure = page->regions[0];
    require(figure.label == "picture" && figure.image_png.size() > 8,
            "figure region must carry an encoded crop");
    require(figure.image_png[0] == 0x89 && figure.image_png[1] == 'P' &&
                figure.image_png[2] == 'N' && figure.image_png[3] == 'G',
            "figure crop must be PNG-encoded");
    require(page->regions[1].image_png.empty(), "non-figure regions must stay byte-free");
  }
}

// With page capture enabled, every delivered page carries a PNG preview of
// its raster — including full-digital pages, which are rasterized for the
// preview even with no layout detector to force it.
void verify_page_capture_encodes_previews() {
  FakeRecognizer recognizer;
  grparse::PageScheduler::Options options{2, 2, 2, 2, 1, 1, 1};
  options.capture_page_images = true;
  grparse::PageScheduler scheduler(
      recognizer, options,
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RenderableDigitalSource>();
      });
  Result result;
  std::mutex pages_mutex;
  std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
  auto callbacks = callbacks_for(&result);
  callbacks.on_page = [&](int page_number, std::shared_ptr<const grparse::OcrPage> page) {
    {
      std::lock_guard<std::mutex> lock(pages_mutex);
      delivered.push_back(std::move(page));
    }
    std::lock_guard<std::mutex> lock(result.mutex);
    result.completed_pages.push_back(page_number);
    return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
  };
  scheduler.submit(std::make_shared<const std::string>("memory"), true, std::move(callbacks));
  wait_until_finished(&result);

  require(!result.failure, "page-capture document failed");
  require(scheduler.metrics().pages_rendered == 2,
          "full-digital pages must rasterize when previews are on");
  std::lock_guard<std::mutex> lock(pages_mutex);
  require(delivered.size() == 2, "page-capture delivery count");
  for (const auto& page : delivered) {
    require(page->skip_ocr, "the digital layer must survive the raster detour");
    require(page->preview_png.size() > 8, "every page must carry a preview");
    require(page->preview_png[0] == 0x89 && page->preview_png[1] == 'P' &&
                page->preview_png[2] == 'N' && page->preview_png[3] == 'G',
            "the preview must be PNG-encoded");
  }
}

// Full digital coverage rendering a page that holds the committed QR fixture,
// so barcode decoding sees real pixels.
class QrPageSource final : public grparse::PageSource {
 public:
  explicit QrPageSource(cv::Mat page) : page_(std::move(page)) {}
  int page_count() const override { return 2; }

  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    grparse::OcrPage page{page_.cols, page_.rows,
                          {{"digital-" + std::to_string(page_number),
                            {{0, 0}, {40, 0}, {40, 8}, {0, 8}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    return page;
  }

  cv::Mat render_page(int) const override { return page_.clone(); }

 private:
  cv::Mat page_;
};

// Loads the committed QR fixture and pastes it into a white page at (20, 20).
// Also reports the region box covering the pasted code, corners inclusive.
cv::Mat qr_page(grparse::LayoutRegion* qr_region) {
  const char* data_dir = std::getenv("GRPARSE_TEST_DATA_DIR");
  const std::string path =
      std::string(data_dir == nullptr ? "tests/data" : data_dir) + "/qr_code.png";
  const cv::Mat fixture = cv::imread(path, cv::IMREAD_COLOR);
  require(!fixture.empty(), "QR fixture must load: " + path);
  cv::Mat page(fixture.rows + 40, fixture.cols + 40, CV_8UC3, cv::Scalar(255, 255, 255));
  fixture.copyTo(page(cv::Rect(20, 20, fixture.cols, fixture.rows)));
  *qr_region = grparse::LayoutRegion{"picture", 0.8F, 20, 20, 20 + fixture.cols - 1,
                                     20 + fixture.rows - 1};
  return page;
}

constexpr const char* kQrPayload = "https://github.com/krickert/gRParse/e3";

void run_qr_document(grparse::PageScheduler& scheduler,
                     std::vector<std::shared_ptr<const grparse::OcrPage>>* delivered) {
  Result result;
  std::mutex pages_mutex;
  auto callbacks = callbacks_for(&result);
  callbacks.on_page = [&](int page_number, std::shared_ptr<const grparse::OcrPage> page) {
    {
      std::lock_guard<std::mutex> lock(pages_mutex);
      delivered->push_back(std::move(page));
    }
    std::lock_guard<std::mutex> lock(result.mutex);
    result.completed_pages.push_back(page_number);
    return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
  };
  scheduler.submit(std::make_shared<const std::string>("memory"), true, std::move(callbacks));
  wait_until_finished(&result);
  require(!result.failure, "barcode document failed");
}

// Class-triggered decoding runs only when the classifier's top call is a
// barcode class, and the payload rides on the delivered region.
void verify_barcode_decode_triggers_on_class() {
  grparse::LayoutRegion qr_region;
  const cv::Mat page = qr_page(&qr_region);
  FakeRecognizer recognizer;
  FakeDetector detector;
  detector.regions = {qr_region, grparse::LayoutRegion{"title", 0.9F, 0, 0, 50, 10}};
  FakeClassifier classifier;
  classifier.classes = {{"qr_code", 0.95F}, {"other", 0.05F}};
  grparse::PageScheduler::Options options{2, 2, 2, 2, 1, 1, 1};
  options.barcode_mode = grparse::PageScheduler::BarcodeMode::kClassTriggered;
  grparse::PageScheduler scheduler(
      recognizer, options,
      [&](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<QrPageSource>(page); },
      &detector, nullptr, &classifier);
  std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
  run_qr_document(scheduler, &delivered);

  require(delivered.size() == 2, "barcode delivery count");
  for (const auto& delivered_page : delivered) {
    const auto& figure = delivered_page->regions[0];
    require(figure.barcodes.size() == 1, "the QR figure must carry one payload");
    require(figure.barcodes[0].format == "QRCode" && figure.barcodes[0].text == kQrPayload,
            "decoded payload mismatch");
    require(delivered_page->regions[1].barcodes.empty(), "non-figure regions must stay untouched");
  }
  require(scheduler.metrics().barcodes_decoded == 2, "barcode metric must count payloads");
}

// A non-barcode top class must skip decoding entirely, even with a code in
// the pixels; kAll decodes without any classifier at all.
void verify_barcode_gate_and_forced_mode() {
  grparse::LayoutRegion qr_region;
  const cv::Mat page = qr_page(&qr_region);
  FakeRecognizer recognizer;
  FakeDetector detector;
  detector.regions = {qr_region};
  {
    FakeClassifier classifier;  // default top class is bar_chart
    grparse::PageScheduler::Options options{2, 2, 2, 2, 1, 1, 1};
    options.barcode_mode = grparse::PageScheduler::BarcodeMode::kClassTriggered;
    grparse::PageScheduler scheduler(
        recognizer, options,
        [&](std::shared_ptr<const std::string>, bool, double, const std::string&) {
          return std::make_shared<QrPageSource>(page);
        },
        &detector, nullptr, &classifier);
    std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
    run_qr_document(scheduler, &delivered);
    for (const auto& delivered_page : delivered) {
      require(delivered_page->regions[0].barcodes.empty(),
              "a bar_chart top class must not trigger decoding");
    }
    require(scheduler.metrics().barcodes_decoded == 0, "gated decode must not count");
  }
  {
    grparse::PageScheduler::Options options{2, 2, 2, 2, 1, 1, 1};
    options.barcode_mode = grparse::PageScheduler::BarcodeMode::kAll;
    grparse::PageScheduler scheduler(
        recognizer, options,
        [&](std::shared_ptr<const std::string>, bool, double, const std::string&) {
          return std::make_shared<QrPageSource>(page);
        },
        &detector);
    std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
    run_qr_document(scheduler, &delivered);
    for (const auto& delivered_page : delivered) {
      require(delivered_page->regions[0].barcodes.size() == 1 &&
                  delivered_page->regions[0].barcodes[0].text == kQrPayload,
              "kAll must decode figure crops without a classifier");
    }
    require(scheduler.metrics().barcodes_decoded == 2, "kAll barcode metric");
  }
}

void verify_delivery_cancellation_drains_queued_work() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 4, 2, 2, 2, 2, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<FakeSource>(20); });
  Result result;
  auto callbacks = callbacks_for(&result);
  callbacks.on_page = [](int, std::shared_ptr<const grparse::OcrPage>) {
    return grparse::PageScheduler::DeliveryResult::kCancelled;
  };
  scheduler.submit(std::make_shared<const std::string>("memory"), false, std::move(callbacks));
  wait_until_finished(&result);

  require(!result.failure, "delivery cancellation should not become an internal failure");
  require(result.finish_calls == 1, "delivery cancellation must finish exactly once");
  require(scheduler.metrics().pages_cancelled > 0, "delivery cancellation must drain queued pages");
  require(recognizer.calls.load() < 20, "delivery cancellation must stop pending inference");
}

void verify_page_credits_bound_a_document() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 4, 2, 2, 2, 2, 1, 2, 4},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<FakeSource>(8); });
  Result result;
  auto callbacks = callbacks_for(&result);
  callbacks.on_page = [&result](int page_number, std::shared_ptr<const grparse::OcrPage>) {
    std::lock_guard<std::mutex> lock(result.mutex);
    result.completed_pages.push_back(page_number);
    result.changed.notify_all();
    return grparse::PageScheduler::DeliveryResult::kAccepted;
  };
  const auto ticket = scheduler.submit(std::make_shared<const std::string>("memory"), false,
                                       std::move(callbacks));
  {
    std::unique_lock<std::mutex> lock(result.mutex);
    require(result.changed.wait_for(lock, 5s, [&] { return result.completed_pages.size() == 2; }),
            "initial page window did not complete");
  }
  std::this_thread::sleep_for(50ms);
  {
    std::lock_guard<std::mutex> lock(result.mutex);
    require(result.completed_pages.size() == 2,
            "scheduler advanced without delivery credits");
  }

  size_t released = 0;
  while (true) {
    size_t completed = 0;
    bool finished = false;
    {
      std::unique_lock<std::mutex> lock(result.mutex);
      result.changed.wait_for(lock, 5s, [&] {
        return result.finished || result.completed_pages.size() > released;
      });
      completed = result.completed_pages.size();
      finished = result.finished;
    }
    if (completed > released) {
      ticket.release(completed - released);
      released = completed;
    }
    if (finished) break;
  }
  wait_until_finished(&result);
  require(!result.failure && result.completed_pages.size() == 8,
          "credit-driven scheduler did not finish all pages");
}

// A document that has delivered its whole page window and is waiting on credits
// has no page jobs left in flight.  The scheduler must still own it: otherwise
// its state dies, the caller's Ticket goes stale, release() silently no-ops and
// the document never finishes.  Submitting a second document used to be enough
// to trigger it, because the coordinator's local job was the only owner left.
void verify_uncredited_document_survives_later_submissions() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {4, 4, 2, 2, 2, 2, 1, 2, 4},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<FakeSource>(6); });

  Result first;
  auto first_callbacks = callbacks_for(&first);
  first_callbacks.on_page = [&first](int page_number, std::shared_ptr<const grparse::OcrPage>) {
    std::lock_guard<std::mutex> lock(first.mutex);
    first.completed_pages.push_back(page_number);
    first.changed.notify_all();
    return grparse::PageScheduler::DeliveryResult::kAccepted;  // deliberately withhold credits
  };
  const auto first_ticket = scheduler.submit(std::make_shared<const std::string>("first"), false,
                                             std::move(first_callbacks));
  {
    std::unique_lock<std::mutex> lock(first.mutex);
    require(first.changed.wait_for(lock, 5s, [&] { return first.completed_pages.size() == 2; }),
            "first document did not fill its page window");
  }

  // A second document runs to completion while the first is parked on credits.
  Result second;
  scheduler.submit(std::make_shared<const std::string>("second"), false, callbacks_for(&second));
  wait_until_finished(&second);
  require(!second.failure, "second document failed");

  require(first_ticket.valid(), "an uncredited document must stay owned by the scheduler");
  size_t released = 2;
  first_ticket.release(2);
  while (true) {
    size_t completed = 0;
    bool finished = false;
    {
      std::unique_lock<std::mutex> lock(first.mutex);
      require(first.changed.wait_for(lock, 5s,
                                     [&] {
                                       return first.finished || first.completed_pages.size() > released;
                                     }),
              "parked document did not resume after credits were returned");
      completed = first.completed_pages.size();
      finished = first.finished;
    }
    if (completed > released) {
      first_ticket.release(completed - released);
      released = completed;
    }
    if (finished) break;
  }
  require(!first.failure && first.completed_pages.size() == 6,
          "parked document did not deliver every page");
}

}  // namespace


class PartialDigitalSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }

  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    grparse::OcrPage page{100, 100,
                          {{"header", {{0, 0}, {40, 0}, {40, 10}, {0, 10}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = false;  // weak coverage → must OCR + merge
    return page;
  }

  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

class BodyRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override {
    calls.fetch_add(1);
    // Non-overlapping with the digital header box at y=0..10.
    return grparse::OcrPage{
        100, 100,
        {{"body-ocr", {{0, 50}, {80, 50}, {80, 60}, {0, 60}}, 0.9F, grparse::TextOrigin::kOcr}}};
  }
  std::atomic<int> calls{0};
};

void verify_partial_digital_merges_with_ocr() {
  BodyRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<PartialDigitalSource>(); });

  struct Capture {
    std::mutex mutex;
    std::condition_variable changed;
    std::shared_ptr<const grparse::OcrPage> page;
    bool finished = false;
    std::exception_ptr failure;
  } capture;

  scheduler.submit(
      std::make_shared<const std::string>("memory"), true,
      grparse::PageScheduler::Callbacks{
          [](int) {},
          [&capture](int, std::shared_ptr<const grparse::OcrPage> page) {
            std::lock_guard<std::mutex> lock(capture.mutex);
            capture.page = std::move(page);
            return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
          },
          [&capture](std::exception_ptr failure) {
            std::lock_guard<std::mutex> lock(capture.mutex);
            capture.failure = std::move(failure);
            capture.finished = true;
            capture.changed.notify_all();
          }});

  {
    std::unique_lock<std::mutex> lock(capture.mutex);
    require(capture.changed.wait_for(lock, 10s, [&] { return capture.finished; }),
            "partial digital merge timed out");
    require(!capture.failure, "partial digital merge failed");
    require(capture.page != nullptr, "missing merged page");
    require(capture.page->source == grparse::OcrPage::Source::kMerged, "expected merged source");
    require(capture.page->lines.size() == 2, "expected digital header + OCR body");
    require(capture.page->lines[0].text == "header", "digital line should sort first");
    require(capture.page->lines[1].text == "body-ocr", "OCR line missing after merge");
    require(capture.page->lines[0].origin == grparse::TextOrigin::kDigitalPdf, "digital origin");
    require(capture.page->lines[1].origin == grparse::TextOrigin::kOcr, "ocr origin");
  }
  require(recognizer.calls.load() == 1, "partial digital must still run OCR");
  const auto metrics = scheduler.metrics();
  require(metrics.pages_read_digitally == 1, "digital metric");
  require(metrics.pages_recognized == 1, "ocr metric");
  require(metrics.pages_rendered == 1, "render metric");
}

// Three pages, each read a different way, and a source that has something
// to say about its read of every one of them: page 1's text layer settles
// the page, page 2's is weak and merges with recognition, page 3 has none
// and is recognized from its raster. Like a PDF backend's trailer, the
// warning for a page exists only once the page's text layer was asked for.
class WarnedSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 3; }

  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      asked_.insert(page_number);
    }
    if (page_number == 3) return std::nullopt;
    grparse::OcrPage page{100, 100,
                          {{"digital-" + std::to_string(page_number),
                            {{0, 0}, {40, 0}, {40, 10}, {0, 10}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = page_number == 1;
    return page;
  }

  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }

  std::vector<grparse::Warning> page_warnings(int page_number) const override {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (!asked_.contains(page_number)) return {};
    return {grparse::Warning(
                ai::pipestream::document::v1::WARNING_CODE_BACKEND_CONTENT_SKIPPED,
                "backend skipped content on page " + std::to_string(page_number))
                .on_page(page_number)};
  }

 private:
  mutable std::mutex mutex_;
  mutable std::set<int> asked_;
};

// What a source says about its read of a page rides on the page the
// scheduler delivers, whichever of the three ways the page was read.
void verify_source_warnings_ride_on_every_delivered_page() {
  BodyRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<WarnedSource>();
      });
  Result result;
  scheduler.submit(std::make_shared<const std::string>("memory"), true, callbacks_for(&result));
  wait_until_finished(&result);
  require(!result.failure && result.pages.size() == 3, "all three pages delivered");
  const char* const how[] = {"settled by its text layer", "merged with recognition",
                             "recognized from its raster"};
  for (int page_number = 1; page_number <= 3; ++page_number) {
    const auto& warnings = result.pages.at(page_number)->source_warnings;
    const std::string what = "page " + std::to_string(page_number) + ", " + how[page_number - 1];
    require(warnings.size() == 1, what + ": the source's warning is on the delivered page");
    require(warnings[0].code ==
                    ai::pipestream::document::v1::WARNING_CODE_BACKEND_CONTENT_SKIPPED &&
                warnings[0].page_no == page_number,
            what + ": typed, and about that page");
  }
}

// A source with two things to say that no text-layer read brings on: one it
// knows from the moment it opened (a consensus backend that could not open
// the document), and one it learns while rendering the page (a backend
// taken out of the document after its renders kept failing).
class LateWarnedSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }

  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    return std::nullopt;
  }

  cv::Mat render_page(int page_number) const override {
    rendered_.store(true);
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }

  std::vector<grparse::Warning> page_warnings(int) const override {
    namespace docv1 = ai::pipestream::document::v1;
    std::vector<grparse::Warning> warnings = {grparse::Warning(
        docv1::WARNING_CODE_CONSENSUS_BACKEND_FAILED, "backend a could not open the document")};
    if (rendered_.load()) {
      warnings.emplace_back(docv1::WARNING_CODE_CONSENSUS_BACKEND_FAILED,
                            "backend b was taken out after its renders failed");
    }
    return warnings;
  }

 private:
  mutable std::atomic<bool> rendered_{false};
};

// The scheduler asks a source what it has to say about a page once it has
// finished reading the page from it, raster included, and asks whether or
// not the page's text layer was read: forced recognition never reads the
// text layer, and a document read that way still has to hear which backends
// its source went without.
void verify_source_warnings_are_asked_after_the_last_read() {
  for (const bool forced : {false, true}) {
    const std::string what = forced ? "forced recognition" : "selective recognition";
    BodyRecognizer recognizer;
    grparse::PageScheduler scheduler(
        recognizer, {1, 2, 1, 2, 1, 1, 1},
        [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
          return std::make_shared<LateWarnedSource>();
        });
    grparse::PageScheduler::OcrTuning tuning;
    if (forced) tuning.mode = grparse::PageScheduler::OcrTuning::Mode::kForce;
    Result result;
    scheduler.submit(std::make_shared<const std::string>("memory"), true, tuning,
                     callbacks_for(&result));
    wait_until_finished(&result);
    require(!result.failure && result.pages.size() == 1, what + ": the page is delivered");
    const auto& warnings = result.pages.at(1)->source_warnings;
    require(!warnings.empty() && warnings[0].message.contains("could not open"),
            what + ": what the source knew from its open is on the delivered page");
    require(warnings.size() == 2 && warnings[1].message.contains("renders failed"),
            what + ": and so is what it learned while rendering the page");
  }
}

// Collects each delivered page alongside the shared Result bookkeeping.
grparse::PageScheduler::Callbacks capturing_callbacks_for(
    Result* result, std::mutex* pages_mutex,
    std::vector<std::shared_ptr<const grparse::OcrPage>>* delivered) {
  auto callbacks = callbacks_for(result);
  callbacks.on_page = [result, pages_mutex, delivered](
                          int page_number, std::shared_ptr<const grparse::OcrPage> page) {
    {
      std::lock_guard<std::mutex> lock(*pages_mutex);
      delivered->push_back(std::move(page));
    }
    std::lock_guard<std::mutex> lock(result->mutex);
    result->completed_pages.push_back(page_number);
    return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
  };
  return callbacks;
}

// kOff reads only the embedded layer: a weak layer that would normally merge
// with recognition is delivered as-is without touching the recognizer or the
// raster, and a page with no embedded layer at all assembles empty at raster
// size.
void verify_ocr_off_reads_only_the_embedded_layer() {
  {
    BodyRecognizer recognizer;
    grparse::PageScheduler scheduler(
        recognizer, {1, 2, 1, 2, 1, 1, 1},
        [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
          return std::make_shared<PartialDigitalSource>();
        });
    grparse::PageScheduler::OcrTuning tuning;
    tuning.mode = grparse::PageScheduler::OcrTuning::Mode::kOff;
    Result result;
    std::mutex pages_mutex;
    std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
    scheduler.submit(std::make_shared<const std::string>("memory"), true, tuning,
                     capturing_callbacks_for(&result, &pages_mutex, &delivered));
    wait_until_finished(&result);

    require(!result.failure, "recognition-off weak-layer document failed");
    require(recognizer.calls.load() == 0, "recognition off must never invoke the recognizer");
    std::lock_guard<std::mutex> lock(pages_mutex);
    require(delivered.size() == 1, "recognition-off delivery count");
    require(delivered[0]->lines.size() == 1 && delivered[0]->lines[0].text == "header",
            "recognition off must deliver the embedded layer as-is");
    require(delivered[0]->source == grparse::OcrPage::Source::kDigitalPdf,
            "recognition off must keep the embedded source");
    require(scheduler.metrics().pages_rendered == 0,
            "an embedded-settled page needs no raster without layout or previews");
  }
  {
    BodyRecognizer recognizer;
    grparse::PageScheduler scheduler(
        recognizer, {1, 2, 1, 2, 1, 1, 1},
        [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
          return std::make_shared<FakeSource>(1);
        });
    grparse::PageScheduler::OcrTuning tuning;
    tuning.mode = grparse::PageScheduler::OcrTuning::Mode::kOff;
    Result result;
    std::mutex pages_mutex;
    std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
    scheduler.submit(std::make_shared<const std::string>("memory"), false, tuning,
                     capturing_callbacks_for(&result, &pages_mutex, &delivered));
    wait_until_finished(&result);

    require(!result.failure, "recognition-off empty-layer document failed");
    require(recognizer.calls.load() == 0,
            "recognition off must not recognize a page without an embedded layer");
    std::lock_guard<std::mutex> lock(pages_mutex);
    require(delivered.size() == 1 && delivered[0]->lines.empty(),
            "a page with no embedded layer must assemble empty under recognition off");
    require(delivered[0]->width == 1 && delivered[0]->height == 1,
            "the empty page must keep the raster dimensions");
  }
}

// kOff with a region detector: layout still sees pixels and its regions ride
// on the delivered page, while the text stays the embedded layer alone.
void verify_ocr_off_still_runs_layout() {
  BodyRecognizer recognizer;
  FakeDetector detector;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<PartialDigitalSource>();
      },
      &detector);
  grparse::PageScheduler::OcrTuning tuning;
  tuning.mode = grparse::PageScheduler::OcrTuning::Mode::kOff;
  Result result;
  std::mutex pages_mutex;
  std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
  scheduler.submit(std::make_shared<const std::string>("memory"), true, tuning,
                   capturing_callbacks_for(&result, &pages_mutex, &delivered));
  wait_until_finished(&result);

  require(!result.failure, "recognition-off layout document failed");
  require(recognizer.calls.load() == 0, "layout under recognition off must not recognize");
  require(detector.calls.load() == 1, "layout must still see the raster under recognition off");
  std::lock_guard<std::mutex> lock(pages_mutex);
  require(delivered.size() == 1, "recognition-off layout delivery count");
  require(delivered[0]->lines.size() == 1 && delivered[0]->lines[0].text == "header",
          "layout under recognition off must keep the embedded text alone");
  require(delivered[0]->regions.size() == 1 && delivered[0]->regions[0].label == "title",
          "layout regions must ride on the recognition-off page");
  require(scheduler.metrics().pages_rendered == 1,
          "layout keeps the recognition-off page on the raster path");
}

// Replace only weak embedded layers, and carry that fact onto the page wire.
void verify_replace_broken_text_layer_replaces_only_weak_pages() {
  // Two pages: page 1 dense (skip_ocr true), page 2 weak (skip_ocr false).
  class MixedSource final : public grparse::PageSource {
   public:
    int page_count() const override { return 2; }
    std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
      grparse::OcrPage page{100, 100,
                            {{"digital-" + std::to_string(page_number),
                              {{0, 50}, {40, 50}, {40, 58}, {0, 58}}, std::nullopt,
                              grparse::TextOrigin::kDigitalPdf}}};
      page.source = grparse::OcrPage::Source::kDigitalPdf;
      page.skip_ocr = (page_number == 1);
      return page;
    }
    cv::Mat render_page(int page_number) const override {
      return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
    }
  };
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 2, 2, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<MixedSource>();
      });
  grparse::PageScheduler::OcrTuning tuning;
  tuning.replace_broken_text_layer = true;
  Result result;
  std::mutex pages_mutex;
  std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
  scheduler.submit(std::make_shared<const std::string>("memory"), true, tuning,
                   capturing_callbacks_for(&result, &pages_mutex, &delivered));
  wait_until_finished(&result);

  require(!result.failure, "replace_broken document failed");
  {
    std::lock_guard<std::mutex> lock(pages_mutex);
    require(delivered.size() == 2, "both pages delivered");
    // Delivery order is page order.
    require(delivered[0]->source == grparse::OcrPage::Source::kDigitalPdf &&
                !delivered[0]->text_layer_replaced &&
                delivered[0]->lines[0].text.starts_with("digital-"),
            "complete page keeps embedded layer and no replace flag");
    require(delivered[1]->text_layer_replaced &&
                delivered[1]->source == grparse::OcrPage::Source::kOcr &&
                delivered[1]->lines[0].text.starts_with("page-"),
            "weak page is OCR-only with text_layer_replaced");
    grparse::AssemblyCursor cursor;
    ai::pipestream::parse::v1::PageData complete_page;
    ai::pipestream::parse::v1::PageData replaced_page;
    grparse::append_page_data(*delivered[0], 1, &cursor, &complete_page);
    grparse::append_page_data(*delivered[1], 2, &cursor, &replaced_page);
    require(!complete_page.page_meta().quality().has_text_layer_replaced(),
            "complete page must not claim text replacement on the wire");
    require(replaced_page.page_meta().quality().has_text_layer_replaced() &&
                replaced_page.page_meta().quality().text_layer_replaced(),
            "weak page replacement must reach PageQuality on the wire");
  }
  require(recognizer.calls.load() == 1, "only the weak page is recognized");
}

// kForce recognizes every page, full-digital ones included, and the
// recognized text replaces the embedded layer instead of merging with it.
void verify_force_ocr_replaces_the_embedded_layer() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 2, 2, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RenderableDigitalSource>();
      });
  grparse::PageScheduler::OcrTuning tuning;
  tuning.mode = grparse::PageScheduler::OcrTuning::Mode::kForce;
  Result result;
  std::mutex pages_mutex;
  std::vector<std::shared_ptr<const grparse::OcrPage>> delivered;
  scheduler.submit(std::make_shared<const std::string>("memory"), true, tuning,
                   capturing_callbacks_for(&result, &pages_mutex, &delivered));
  wait_until_finished(&result);

  require(!result.failure, "forced-recognition document failed");
  require(recognizer.calls.load() == 2,
          "forced recognition must run on every page, full-digital ones included");
  {
    std::lock_guard<std::mutex> lock(pages_mutex);
    require(delivered.size() == 2, "forced-recognition delivery count");
    for (const auto& page : delivered) {
      require(page->lines.size() == 1 && page->lines[0].text.starts_with("page-"),
              "forced recognition must deliver the recognized text");
      require(page->source == grparse::OcrPage::Source::kOcr,
              "recognized text must replace the embedded layer, not merge with it");
    }
  }
  const auto metrics = scheduler.metrics();
  require(metrics.pages_recognized == 2 && metrics.pages_rendered == 2,
          "forced recognition must rasterize and recognize every page");
  require(metrics.pages_read_digitally == 0,
          "forced recognition must not read the embedded layer");
}

// A three-page source whose embedded layers are all weak (skip_ocr false),
// so the unrouted kSelective heuristic would recognize every page; page 3
// has no embedded layer at all.
class WeakDigitalSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 3; }

  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    if (page_number == 3) return std::nullopt;
    grparse::OcrPage page{100, 100,
                          {{"digital-" + std::to_string(page_number),
                            {{0, 50}, {40, 50}, {40, 58}, {0, 58}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = false;  // weak coverage: unrouted selective OCRs it
    return page;
  }

  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

// The pdf inspector's page set replaces the embedded-layer heuristic in
// kSelective mode: exactly the named pages recognize, every other page
// trusts its embedded layer even when that layer is weak, and a page the
// inspector cleared but the PDF backend reads as layerless still recognizes (an
// empty page is a worse answer than the two extractors disagreeing).
void verify_inspector_page_set_restricts_ocr() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<WeakDigitalSource>();
      });
  grparse::PageScheduler::OcrTuning tuning;
  tuning.ocr_pages.insert(2);  // the inspector's 1-indexed answer, verbatim
  Result result;
  std::mutex pages_mutex;
  std::map<int, std::shared_ptr<const grparse::OcrPage>> delivered;
  auto callbacks = callbacks_for(&result);
  callbacks.on_page = [&result, &pages_mutex, &delivered](
                          int page_number, std::shared_ptr<const grparse::OcrPage> page) {
    {
      std::lock_guard<std::mutex> lock(pages_mutex);
      delivered.emplace(page_number, std::move(page));
    }
    std::lock_guard<std::mutex> lock(result.mutex);
    result.completed_pages.push_back(page_number);
    return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
  };
  scheduler.submit(std::make_shared<const std::string>("memory"), true, tuning,
                   std::move(callbacks));
  wait_until_finished(&result);

  require(!result.failure, "inspector-routed document failed");
  require(recognizer.calls.load() == 2,
          "only the named page and the genuinely layerless page recognize");
  {
    std::lock_guard<std::mutex> lock(pages_mutex);
    require(delivered.size() == 3, "every page still delivers");
    require(delivered.at(1)->lines.size() == 1 &&
                delivered.at(1)->lines[0].text == "digital-1" &&
                delivered.at(1)->source == grparse::OcrPage::Source::kDigitalPdf,
            "page 1 settles on its weak embedded layer without OCR");
    require(delivered.at(2)->source == grparse::OcrPage::Source::kMerged &&
                delivered.at(2)->lines.size() == 2,
            "page 2 merges its embedded layer with the recognized text");
    require(delivered.at(3)->source == grparse::OcrPage::Source::kOcr,
            "page 3 has no embedded layer, so recognition settles it alone");
  }
  const auto metrics = scheduler.metrics();
  require(metrics.pages_recognized == 2 && metrics.pages_rendered == 2,
          "only the recognized pages rasterize");
  require(metrics.pages_read_digitally == 2,
          "the embedded layers are still read for every page that has one");
}

// kForce and kOff are explicit caller overrides: they outrank the
// classification, so the page set is ignored in both.
void verify_recognition_modes_outrank_the_page_set() {
  {
    FakeRecognizer recognizer;
    grparse::PageScheduler scheduler(
        recognizer, {2, 2, 2, 2, 1, 1, 1},
        [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
          return std::make_shared<RenderableDigitalSource>();
        });
    grparse::PageScheduler::OcrTuning tuning;
    tuning.mode = grparse::PageScheduler::OcrTuning::Mode::kForce;
    tuning.ocr_pages.insert(1);
    Result result;
    scheduler.submit(std::make_shared<const std::string>("memory"), true, tuning,
                     callbacks_for(&result));
    wait_until_finished(&result);
    require(!result.failure, "forced document with a page set failed");
    require(recognizer.calls.load() == 2, "kForce recognizes every page, page set or not");
  }
  {
    FakeRecognizer recognizer;
    grparse::PageScheduler scheduler(
        recognizer, {2, 2, 2, 2, 1, 1, 1},
        [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
          return std::make_shared<RenderableDigitalSource>();
        });
    grparse::PageScheduler::OcrTuning tuning;
    tuning.mode = grparse::PageScheduler::OcrTuning::Mode::kOff;
    tuning.ocr_pages.insert(1);
    Result result;
    scheduler.submit(std::make_shared<const std::string>("memory"), true, tuning,
                     callbacks_for(&result));
    wait_until_finished(&result);
    require(!result.failure, "recognition-off document with a page set failed");
    require(recognizer.calls.load() == 0, "kOff recognizes nothing, page set or not");
  }
}

// The per-document render DPI reaches the source factory: unset resolves to
// the scheduler default, a tuned value passes through untouched.
// A source whose render blocks the way a hung backend call does, until the
// source is cancelled; it records the deadline the scheduler handed it.
class BlockingSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 4; }

  cv::Mat render_page(int) const override {
    std::unique_lock<std::mutex> lock(mutex_);
    ++blocked_;
    changed_.notify_all();
    if (!changed_.wait_for(lock, 30s, [this] { return cancelled_; })) {
      throw std::runtime_error("render was never cancelled");
    }
    throw grparse::InvalidDocument("backend call cancelled");
  }

  void set_deadline(std::chrono::system_clock::time_point deadline) override {
    std::lock_guard<std::mutex> lock(mutex_);
    deadline_ = deadline;
  }

  void cancel() override {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    changed_.notify_all();
  }

  bool wait_for_blocked_render() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, 5s, [this] { return blocked_ > 0; });
  }

  std::chrono::system_clock::time_point deadline() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return deadline_;
  }

 private:
  mutable std::mutex mutex_;
  mutable std::condition_variable changed_;
  mutable int blocked_ = 0;
  bool cancelled_ = false;
  std::chrono::system_clock::time_point deadline_{};
};

// Cancelling a ticket reaches the source's calls in flight, so a hung
// backend call does not hold a render worker; the request deadline reaches
// the source before any page call.
void verify_cancel_and_deadline_reach_the_source() {
  FakeRecognizer recognizer;
  const auto source = std::make_shared<BlockingSource>();
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [source](std::shared_ptr<const std::string>, bool, double, const std::string&) { return source; });
  grparse::PageScheduler::OcrTuning tuning;
  tuning.deadline = std::chrono::system_clock::now() + 1h;
  Result result;
  const auto ticket = scheduler.submit(std::make_shared<const std::string>("memory"), false,
                                       tuning, callbacks_for(&result));
  require(source->wait_for_blocked_render(), "a render must start");
  require(source->deadline() == tuning.deadline, "the request deadline must reach the source");
  const auto cancelled_at = std::chrono::steady_clock::now();
  ticket.cancel();
  wait_until_finished(&result);
  require(std::chrono::steady_clock::now() - cancelled_at < 5s,
          "cancel must abort the blocked render, not wait it out");
  require(result.finish_calls == 1, "a cancelled document finishes exactly once");
}

// Opening a PDF makes a backend call, the ParseStream open. It runs on an
// opener thread with the source already tied to the request: while one
// document's open hangs, other documents still open, schedule and finish,
// and cancelling the hung one, or its deadline passing, ends it promptly
// instead of after the open's own budget.
void verify_blocked_open_does_not_stall_scheduling() {
  grparse_test::ScopedPdfBackend pdf_backend;
  auto& backend = pdf_backend.backend();
  const std::string stuck = "%PDF-stuck-open";
  const std::string late = "%PDF-late-open";
  const std::string quick = "%PDF-quick-open";
  backend.add_document(stuck, {grparse_test::text_page({"Stuck"})});
  backend.add_document(late, {grparse_test::text_page({"Late"})});
  backend.add_document(quick, {grparse_test::text_page({"Quick"})});
  backend.block_open(stuck);
  backend.block_open(late);
  const auto wait_for_held = [&backend](int count) {
    const auto give_up = std::chrono::steady_clock::now() + 5s;
    while (backend.held_opens() < count && std::chrono::steady_clock::now() < give_up) {
      std::this_thread::sleep_for(10ms);
    }
    return backend.held_opens() >= count;
  };
  const auto reason_of = [](const std::exception_ptr& failure) {
    try {
      if (failure) std::rethrow_exception(failure);
    } catch (const grparse::PdfBackendUnavailable& error) {
      return std::optional<grparse::PdfBackendFailure>(error.reason());
    } catch (...) {
    }
    return std::optional<grparse::PdfBackendFailure>();
  };

  FakeRecognizer recognizer;
  // The default source factory: the real PDF path, through the fake backend.
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2});
  Result stuck_result;
  const auto stuck_ticket = scheduler.submit(std::make_shared<const std::string>(stuck), true,
                                             callbacks_for(&stuck_result));
  require(wait_for_held(1), "the first document's open must reach the backend");

  // Two more documents open, schedule and finish behind the hung open.
  for (int round = 0; round < 2; ++round) {
    Result quick_result;
    scheduler.submit(std::make_shared<const std::string>(quick), true,
                     callbacks_for(&quick_result));
    wait_until_finished(&quick_result);
    std::lock_guard<std::mutex> lock(quick_result.mutex);
    require(!quick_result.failure && quick_result.completed_pages.size() == 1,
            "a document behind a hung open must still be read");
  }
  {
    std::lock_guard<std::mutex> lock(stuck_result.mutex);
    require(!stuck_result.finished, "the hung open is still waiting on the backend");
  }

  const auto cancelled_at = std::chrono::steady_clock::now();
  stuck_ticket.cancel();
  wait_until_finished(&stuck_result);
  require(std::chrono::steady_clock::now() - cancelled_at < 5s,
          "cancel must abort the open, not wait it out");
  require(reason_of(stuck_result.failure) == grparse::PdfBackendFailure::kCancelled,
          "a cancelled open fails as cancelled");
  require(stuck_result.finish_calls == 1, "a cancelled open finishes exactly once");

  // The request's deadline caps the open the way it caps later calls.
  grparse::PageScheduler::OcrTuning tuning;
  tuning.deadline = std::chrono::system_clock::now() + 300ms;
  const auto submitted_at = std::chrono::steady_clock::now();
  Result late_result;
  scheduler.submit(std::make_shared<const std::string>(late), true, tuning,
                   callbacks_for(&late_result));
  wait_until_finished(&late_result);
  require(std::chrono::steady_clock::now() - submitted_at < 5s,
          "the request deadline must end the open");
  require(reason_of(late_result.failure) == grparse::PdfBackendFailure::kDeadlineExceeded,
          "an open past the request deadline fails as deadline exceeded");
  backend.release_opens();
}

void verify_render_dpi_reaches_source_factory() {
  FakeRecognizer recognizer;
  std::atomic<double> factory_dpi{0.0};
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [&factory_dpi](std::shared_ptr<const std::string>, bool, double render_dpi, const std::string&) {
        factory_dpi.store(render_dpi);
        return std::make_shared<FakeSource>(1);
      });

  Result defaulted;
  scheduler.submit(std::make_shared<const std::string>("memory"), false,
                   callbacks_for(&defaulted));
  wait_until_finished(&defaulted);
  require(!defaulted.failure, "default-DPI document failed");
  require(factory_dpi.load() == grparse::kDefaultRenderDpi,
          "an unset render DPI must resolve to the scheduler default");

  grparse::PageScheduler::OcrTuning tuning;
  tuning.render_dpi = 300.0;
  Result tuned;
  scheduler.submit(std::make_shared<const std::string>("memory"), false, tuning,
                   callbacks_for(&tuned));
  wait_until_finished(&tuned);
  require(!tuned.failure, "tuned-DPI document failed");
  require(factory_dpi.load() == 300.0, "a tuned render DPI must reach the source factory");
}

// The digest a caller computed rides OcrTuning::sha256_hex to the source
// factory and on to the PDF source, which addresses the backend by it
// instead of hashing the bytes again. The proof that it did not re-hash: a
// digest that is not the bytes' own is the one the backend receives beside
// the single upload. Without one the source hashes the bytes itself.
void verify_precomputed_digest_reaches_the_backend() {
  grparse_test::ScopedPdfBackend pdf_backend;
  auto& backend = pdf_backend.backend();
  const std::string handed = "%PDF-digest-handed";
  const std::string unhashed = "%PDF-digest-unhashed";
  const std::string defaulted = "%PDF-digest-default-factory";
  for (const auto* bytes : {&handed, &unhashed, &defaulted}) {
    backend.add_document(*bytes, {grparse_test::text_page({"Digest"})});
  }
  FakeRecognizer recognizer;
  std::mutex seen_mutex;
  std::vector<std::string> seen;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [&seen_mutex, &seen](std::shared_ptr<const std::string> bytes, bool pdf, double render_dpi,
                           const std::string& precomputed_sha256) {
        {
          std::lock_guard<std::mutex> lock(seen_mutex);
          seen.push_back(precomputed_sha256);
        }
        return grparse::open_in_memory_document(std::move(bytes), pdf, render_dpi,
                                                grparse::SourceOpening::kOnFirstUse,
                                                precomputed_sha256);
      });
  const std::string foreign = grparse::targets::sha256_hex("not the submitted bytes");

  grparse::PageScheduler::OcrTuning tuning;
  tuning.sha256_hex = foreign;
  Result handed_result;
  scheduler.submit(std::make_shared<const std::string>(handed), true, tuning,
                   callbacks_for(&handed_result));
  wait_until_finished(&handed_result);
  require(!handed_result.failure && handed_result.completed_pages.size() == 1,
          "a document with a precomputed digest reads");
  {
    std::lock_guard<std::mutex> lock(seen_mutex);
    require(seen.size() == 1 && seen.front() == foreign,
            "the tuning's digest reaches the source factory, once per document");
  }
  require(backend.uploads() == 1 && backend.upload_hashes().back() == foreign,
          "the source uploads once, addressed by the digest it was handed");

  Result unhashed_result;
  scheduler.submit(std::make_shared<const std::string>(unhashed), true,
                   callbacks_for(&unhashed_result));
  wait_until_finished(&unhashed_result);
  require(!unhashed_result.failure, "a document without a digest reads");
  {
    std::lock_guard<std::mutex> lock(seen_mutex);
    require(seen.size() == 2 && seen.back().empty(), "no digest reaches the factory as empty");
  }
  require(backend.uploads() == 2 &&
              backend.upload_hashes().back() == grparse::targets::sha256_hex(unhashed),
          "without a digest the source hashes the bytes itself");

  // The scheduler's own factory hands the digest on the same way. A digest
  // of its own, since the backend now holds the first one's document.
  const std::string other_foreign = grparse::targets::sha256_hex("nor are these the bytes");
  tuning.sha256_hex = other_foreign;
  grparse::PageScheduler default_scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2});
  Result default_result;
  default_scheduler.submit(std::make_shared<const std::string>(defaulted), true, tuning,
                           callbacks_for(&default_result));
  wait_until_finished(&default_result);
  require(!default_result.failure, "the default factory reads a digested document");
  require(backend.uploads() == 3 &&
              backend.upload_hashes().back() == other_foreign,
          "the default factory's source is addressed by the handed digest");
}

// A one-page source that records the passwords it was handed and refuses
// to open without them, the way an encrypted PDF's backend source does.
class PasswordRecordingSource final : public grparse::PageSource {
 public:
  explicit PasswordRecordingSource(std::shared_ptr<std::vector<std::string>> seen)
      : seen_(std::move(seen)) {}
  void set_passwords(const grparse::DocumentPasswords& passwords) override {
    *seen_ = passwords.candidates;
  }
  int page_count() const override {
    if (seen_->empty()) throw grparse::InvalidDocument("LOAD_STATUS_PASSWORD_REQUIRED");
    return 1;
  }
  cv::Mat render_page(int) const override { return cv::Mat(1, 1, CV_8UC1, cv::Scalar(1)).clone(); }

 private:
  std::shared_ptr<std::vector<std::string>> seen_;
};

void verify_passwords_reach_the_source_before_it_opens() {
  FakeRecognizer recognizer;
  const auto seen = std::make_shared<std::vector<std::string>>();
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [seen](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<PasswordRecordingSource>(seen);
      });
  grparse::PageScheduler::OcrTuning tuning;
  tuning.passwords.candidates = {"first-guess", "second-guess"};
  Result opened;
  scheduler.submit(std::make_shared<const std::string>("memory"), false, tuning,
                   callbacks_for(&opened));
  wait_until_finished(&opened);
  require(!opened.failure, "a source handed its passwords opens");
  require(*seen == std::vector<std::string>{"first-guess", "second-guess"},
          "the tuning's candidates reach the source in order before its first use");
}

// Orientation recovery through the pipeline.  The source renders the
// upright 4x2 marker raster turned a quarter turn clockwise; the recognizer
// reads a portrait raster as tall boxes, a landscape raster with the marker
// top-left as upright confident lines, and one with the marker bottom-right
// as lines the classifier flipped.  Same fake as orientation_recovery_test.
constexpr unsigned char kMarker = 255;

cv::Mat upright_marker_raster() {
  cv::Mat raster(2, 4, CV_8UC1, cv::Scalar(0));
  raster.at<unsigned char>(0, 0) = kMarker;
  return raster;
}

class TurnedSource final : public grparse::PageSource {
 public:
  explicit TurnedSource(int degrees, bool digital_layer = false)
      : degrees_(degrees), digital_layer_(digital_layer) {}
  int page_count() const override { return 1; }

  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    if (!digital_layer_) return std::nullopt;
    // A partial layer: one line, not complete, so recognition still runs.
    grparse::OcrPage page{100, 100,
                          {{"digital", {{0, 0}, {40, 0}, {40, 8}, {0, 8}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = false;
    return page;
  }

  cv::Mat render_page(int) const override {
    return grparse::turn_raster(upright_marker_raster(), degrees_);
  }

 private:
  int degrees_;
  bool digital_layer_;
};

class MarkerRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    calls.fetch_add(1);
    grparse::OcrPage page{image.cols, image.rows, {}};
    page.source = grparse::OcrPage::Source::kOcr;
    if (image.rows > image.cols) {
      for (int line = 0; line < 5; ++line) {
        page.lines.push_back(grparse::OcrLine{
            "tall", {{30 * line, 10}, {30 * line + 20, 10}, {30 * line + 20, 400}, {30 * line, 400}},
            0.7F, grparse::TextOrigin::kOcr});
      }
      return page;
    }
    const bool upright = image.at<unsigned char>(0, 0) == kMarker;
    for (int line = 0; line < 5; ++line) {
      grparse::OcrLine read{upright ? "upright" : "flipped",
                            {{10, 30 * line}, {400, 30 * line}, {400, 30 * line + 20}, {10, 30 * line + 20}},
                            upright ? 0.95F : 0.9F, grparse::TextOrigin::kOcr};
      read.flipped = !upright;
      page.lines.push_back(std::move(read));
    }
    return page;
  }

  std::atomic<int> calls{0};
};

struct DeliveredPage {
  std::mutex mutex;
  std::shared_ptr<const grparse::OcrPage> page;
};

grparse::PageScheduler::Callbacks capturing_callbacks(Result* result, DeliveredPage* delivered) {
  grparse::PageScheduler::Callbacks callbacks = callbacks_for(result);
  callbacks.on_page = [result, delivered](int page_number,
                                          std::shared_ptr<const grparse::OcrPage> page) {
    {
      std::lock_guard<std::mutex> lock(delivered->mutex);
      delivered->page = std::move(page);
    }
    std::lock_guard<std::mutex> lock(result->mutex);
    result->completed_pages.push_back(page_number);
    return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
  };
  return callbacks;
}

void verify_turned_scan_is_rerecognized_upright() {
  MarkerRecognizer recognizer;
  grparse::PageScheduler::Options options{2, 2, 2, 2, 1, 1, 1};
  options.capture_page_images = true;
  grparse::PageScheduler scheduler(
      recognizer, options,
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<TurnedSource>(90); });
  Result result;
  DeliveredPage delivered;
  scheduler.submit(std::make_shared<const std::string>("memory"), false,
                   capturing_callbacks(&result, &delivered));
  wait_until_finished(&result);
  require(!result.failure, "turned scan failed");
  require(recognizer.calls.load() == 2, "one read plus the predicted quarter turn");

  std::lock_guard<std::mutex> lock(delivered.mutex);
  require(delivered.page != nullptr, "the page must be delivered");
  require(delivered.page->rotation_degrees == 270, "a 90 clockwise feed is undone by 270");
  require(delivered.page->width == 4 && delivered.page->height == 2,
          "the delivered page is the upright raster's size");
  require(delivered.page->lines.size() == 5 && delivered.page->lines.front().text == "upright",
          "the delivered lines are the upright read");
  require(!delivered.page->preview_png.empty(), "the preview is captured");
  const cv::Mat preview = cv::imdecode(delivered.page->preview_png, cv::IMREAD_UNCHANGED);
  require(preview.cols == 4 && preview.rows == 2, "the preview is the upright raster");

  const auto metrics = scheduler.metrics();
  require(metrics.pages_recognized == 1, "pages_recognized counts pages, not passes");
  require(metrics.pages_rerecognized == 1, "one page was re-read");
  require(metrics.rerecognition_passes == 1, "one extra pass was spent");
  require(metrics.rotations_applied == std::array<uint64_t, 3>{0, 0, 1},
          "the 270 degree turn is the one counted");
}

void verify_upside_down_scan_takes_one_extra_pass() {
  MarkerRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 2, 2, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<TurnedSource>(180); });
  Result result;
  DeliveredPage delivered;
  scheduler.submit(std::make_shared<const std::string>("memory"), false,
                   capturing_callbacks(&result, &delivered));
  wait_until_finished(&result);
  require(!result.failure, "upside-down scan failed");
  require(recognizer.calls.load() == 2, "an upside-down vote costs exactly one extra read");
  std::lock_guard<std::mutex> lock(delivered.mutex);
  require(delivered.page->rotation_degrees == 180 && delivered.page->lines.front().text == "upright",
          "the half turn is kept");
  const auto metrics = scheduler.metrics();
  require(metrics.rotations_applied == std::array<uint64_t, 3>{0, 1, 0} &&
              metrics.rerecognition_passes == 1,
          "the 180 degree turn is counted once");
}

// A page with a digital text layer is never re-read, whatever its raster
// looks like, and neither is any page when recovery is switched off.
void verify_digital_layer_and_disabled_recovery_never_rerecognize() {
  {
    MarkerRecognizer recognizer;
    grparse::PageScheduler scheduler(
        recognizer, {2, 2, 2, 2, 1, 1, 1},
        [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
          return std::make_shared<TurnedSource>(90, true);
        });
    Result result;
    DeliveredPage delivered;
    scheduler.submit(std::make_shared<const std::string>("memory"), true,
                     capturing_callbacks(&result, &delivered));
    wait_until_finished(&result);
    require(!result.failure, "partial digital page failed");
    require(recognizer.calls.load() == 1, "a page with a digital layer is read once");
    std::lock_guard<std::mutex> lock(delivered.mutex);
    require(delivered.page->rotation_degrees == 0, "no turn is applied over a digital layer");
    require(delivered.page->source == grparse::OcrPage::Source::kMerged, "the layer still merges");
    require(scheduler.metrics().pages_rerecognized == 0, "nothing counted as re-read");
  }
  {
    MarkerRecognizer recognizer;
    grparse::PageScheduler::Options options{2, 2, 2, 2, 1, 1, 1};
    options.orientation.enabled = false;
    grparse::PageScheduler scheduler(
        recognizer, options,
        [](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<TurnedSource>(90); });
    Result result;
    DeliveredPage delivered;
    scheduler.submit(std::make_shared<const std::string>("memory"), false,
                     capturing_callbacks(&result, &delivered));
    wait_until_finished(&result);
    require(!result.failure, "recovery-off scan failed");
    require(recognizer.calls.load() == 1, "disabled recovery reads once");
    std::lock_guard<std::mutex> lock(delivered.mutex);
    require(delivered.page->rotation_degrees == 0 && delivered.page->width == 2,
            "disabled recovery delivers the page as fed");
  }
}

void verify_request_orientation_overrides_server_default() {
  for (const bool enabled : {false, true}) {
    MarkerRecognizer recognizer;
    grparse::PageScheduler::Options options{2, 2, 2, 2, 1, 1, 1};
    options.orientation.enabled = !enabled;
    grparse::PageScheduler scheduler(recognizer, options,
        [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
          return std::make_shared<TurnedSource>(90);
        });
    grparse::PageScheduler::OcrTuning tuning;
    tuning.detect_orientation = enabled;
    Result result;
    DeliveredPage delivered;
    scheduler.submit(std::make_shared<const std::string>("memory"), false, tuning,
                     capturing_callbacks(&result, &delivered));
    wait_until_finished(&result);
    require(!result.failure, "request orientation override succeeds");
    require(recognizer.calls.load() == (enabled ? 2 : 1),
            "explicit orientation controls recovery regardless of server default");
  }
}

// Docling page_range: only the inclusive span is scheduled; original page
// numbers are preserved on the delivered pages.
class BatchStructurer final : public grparse::TableStructurer {
 public:
  grparse::TableStructure recognize(const cv::Mat& crop) override {
    calls.fetch_add(1);
    grparse::TableStructure structure;
    structure.rows = 1;
    structure.cols = 1;
    structure.cells = {grparse::StructuredCell{0, 0, 1, 1, false, 0, 0, crop.cols, crop.rows}};
    return structure;
  }
  std::vector<grparse::TableStructure> recognize(const std::vector<cv::Mat>& crops) override {
    {
      const std::lock_guard<std::mutex> lock(mutex);
      batches.push_back(crops.size());
    }
    std::vector<grparse::TableStructure> out;
    out.reserve(crops.size());
    for (const cv::Mat& crop : crops) out.push_back(recognize(crop));
    return out;
  }
  std::atomic<int> calls{0};
  std::mutex mutex;
  std::vector<size_t> batches;
};

class BatchClassifier final : public grparse::FigureClassifierBase {
 public:
  std::vector<grparse::FigureClass> classify(const cv::Mat&) override {
    calls.fetch_add(1);
    return {{"bar_chart", 0.9F}, {"other", 0.1F}};
  }
  std::vector<std::vector<grparse::FigureClass>> classify(
      const std::vector<cv::Mat>& crops) override {
    {
      const std::lock_guard<std::mutex> lock(mutex);
      batches.push_back(crops.size());
    }
    std::vector<std::vector<grparse::FigureClass>> out;
    out.reserve(crops.size());
    for (const cv::Mat& crop : crops) out.push_back(classify(crop));
    return out;
  }
  std::atomic<int> calls{0};
  std::mutex mutex;
  std::vector<size_t> batches;
};

class ThreeRegionSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    grparse::OcrPage page{40, 40,
                          {{"digital", {{0, 0}, {20, 0}, {20, 8}, {0, 8}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    return page;
  }
  cv::Mat render_page(int) const override { return cv::Mat(40, 40, CV_8UC3, cv::Scalar(255)); }
};

void verify_table_and_figure_crops_run_as_one_batch() {
  FakeRecognizer recognizer;
  FakeDetector detector;
  detector.regions = {
      grparse::LayoutRegion{"table", 0.9F, 0, 0, 10, 10},
      grparse::LayoutRegion{"table", 0.9F, 12, 0, 22, 10},
      grparse::LayoutRegion{"table", 0.9F, 24, 0, 34, 10},
      grparse::LayoutRegion{"picture", 0.9F, 0, 12, 10, 22},
      grparse::LayoutRegion{"picture", 0.9F, 12, 12, 22, 22},
  };
  BatchStructurer structurer;
  BatchClassifier classifier;
  grparse::PageScheduler scheduler(
      recognizer, {2, 2, 2, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<ThreeRegionSource>();
      },
      &detector, &structurer, &classifier);
  Result result;
  scheduler.submit(std::make_shared<const std::string>("memory"), true, callbacks_for(&result));
  wait_until_finished(&result);
  require(!result.failure, "batched table/figure document failed");
  require(structurer.batches == std::vector<size_t>{3},
          "three table regions make one recognize call of size 3");
  require(classifier.batches == std::vector<size_t>{2},
          "two pictures make one classify call of size 2");
}

class IncompleteDigitalSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    grparse::OcrPage page{32, 32,
                          {{"digital", {{0, 0}, {16, 0}, {16, 8}, {0, 8}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = false;
    return page;
  }
  cv::Mat render_page(int) const override { return cv::Mat(32, 32, CV_8UC3, cv::Scalar(200)); }
};

// Two stages meet here: each one waits inside its call until the other has
// started. Stages that run one after the other never meet, however fast the
// machine is, and the first one gives up so the page still finishes.
class StageMeeting {
 public:
  void arrive() {
    std::unique_lock<std::mutex> lock(mutex_);
    ++arrived_;
    changed_.notify_all();
    if (!changed_.wait_for(lock, 5s, [this] { return arrived_ == 2; })) missed_ = true;
  }
  bool met() {
    const std::lock_guard<std::mutex> lock(mutex_);
    return arrived_ == 2 && !missed_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  int arrived_{0};
  bool missed_{false};
};

class MeetingRecognizer final : public grparse::PageRecognizer {
 public:
  explicit MeetingRecognizer(StageMeeting* meeting) : meeting_(meeting) {}
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    meeting_->arrive();
    return grparse::OcrPage{image.cols, image.rows,
                            {{"ocr", {{0, 0}, {8, 0}, {8, 8}, {0, 8}}}}};
  }

 private:
  StageMeeting* meeting_;
};

class MeetingDetector final : public grparse::RegionDetector {
 public:
  explicit MeetingDetector(StageMeeting* meeting) : meeting_(meeting) {}
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    meeting_->arrive();
    return {grparse::LayoutRegion{"title", 0.9F, 0, 0, 16, 8}};
  }

 private:
  StageMeeting* meeting_;
};

void verify_digital_layer_overlaps_layout_with_ocr() {
  StageMeeting meeting;
  MeetingRecognizer recognizer(&meeting);
  MeetingDetector detector(&meeting);
  grparse::PageScheduler scheduler(
      recognizer, {2, 2, 2, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<IncompleteDigitalSource>();
      },
      &detector);
  Result result;
  scheduler.submit(std::make_shared<const std::string>("memory"), true, callbacks_for(&result));
  wait_until_finished(&result);
  require(!result.failure, "overlapped digital-layer page failed");
  require(result.completed_pages.size() == 1, "the overlapped page is delivered");
  require(meeting.met(), "layout and OCR overlap on a digital-layer page");
}

class SharedRasterSource final : public grparse::PageSource {
 public:
  explicit SharedRasterSource(cv::Mat raster) : raster_(std::move(raster)) {}
  int page_count() const override { return 1; }
  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    grparse::OcrPage page{raster_.cols, raster_.rows,
                          {{"digital", {{0, 0}, {12, 0}, {12, 6}, {0, 6}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    return page;
  }
  cv::Mat render_page(int) const override { return raster_; }
  int raster_refcount() const { return raster_.u ? raster_.u->refcount : 0; }

 private:
  mutable cv::Mat raster_;
};

void verify_raster_released_before_png_encode() {
  grparse::LayoutRegion qr_region;
  FakeRecognizer recognizer;
  FakeDetector detector;
  FakeClassifier classifier;
  classifier.classes = {{"qr_code", 0.95F}, {"other", 0.05F}};
  // The source is the only remaining holder of the raster once inference
  // releases job.image; a local Mat would keep a second header alive.
  auto source = std::make_shared<SharedRasterSource>(qr_page(&qr_region));
  detector.regions = {qr_region};
  std::atomic<int> encode_refcount{-1};
  std::atomic<bool> raster_empty_before_encode{false};
  grparse::PageScheduler::Options options{2, 2, 2, 2, 1, 1, 1};
  options.capture_picture_images = true;
  options.capture_page_images = true;
  options.barcode_mode = grparse::PageScheduler::BarcodeMode::kAll;
  options.before_assembly_encode = [&] {
    encode_refcount.store(source->raster_refcount());
    raster_empty_before_encode.store(source->raster_refcount() == 1);
  };
  grparse::PageScheduler scheduler(
      recognizer, options,
      [source](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return source;
      },
      &detector, nullptr, &classifier);
  Result result;
  DeliveredPage delivered;
  scheduler.submit(std::make_shared<const std::string>("memory"), true,
                   capturing_callbacks(&result, &delivered));
  wait_until_finished(&result);
  require(!result.failure, "encode-after-release document failed");
  require(raster_empty_before_encode.load(),
          "the full raster is released before PNG encoding starts");
  require(encode_refcount.load() == 1, "only the source still holds the raster at encode");
  std::lock_guard<std::mutex> lock(delivered.mutex);
  require(delivered.page != nullptr, "the page is delivered");
  require(!delivered.page->preview_png.empty(), "the preview PNG arrives on the delivered page");
  require(delivered.page->regions.size() == 1 && !delivered.page->regions[0].image_png.empty(),
          "the picture PNG arrives on the delivered page");
  require(delivered.page->regions[0].barcodes.size() == 1 &&
              delivered.page->regions[0].barcodes[0].text == kQrPayload,
          "the barcode payload arrives on the delivered page");
  require(delivered.page->regions[0].pending_crop.empty(),
          "assembly releases the cloned crop after encode");
}

void verify_page_range_restricts_scheduled_pages() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<FakeSource>(5);
      });
  grparse::PageScheduler::OcrTuning tuning;
  tuning.page_range = std::make_pair(2, 4);
  Result result;
  scheduler.submit(std::make_shared<const std::string>("memory"), true, tuning,
                   callbacks_for(&result));
  wait_until_finished(&result);

  require(!result.failure, "page_range document failed");
  require(result.total_pages == 3, "on_document reports the span length");
  require(result.completed_pages.size() == 3, "exactly the span is delivered");
  std::sort(result.completed_pages.begin(), result.completed_pages.end());
  require(result.completed_pages[0] == 2 && result.completed_pages[1] == 3 &&
              result.completed_pages[2] == 4,
          "delivered pages keep their original 1-indexed numbers");
  require(recognizer.calls.load() == 3, "recognition runs only for the span");
}

int main() {
  return grparse_test::run_test_main("page-scheduler-test", {
      verify_pipeline_and_metrics,
      verify_worker_count_does_not_change_pages,
      verify_cancellation_drains_bounded_work,
      verify_digital_pages_bypass_render_and_inference,
      verify_layout_labels_digital_pages_without_ocr,
      verify_a_failed_sharper_render_is_kept_on_the_page,
      verify_table_structure_runs_on_crops,
      verify_do_table_structure_false_skips_structure,
      verify_figure_classification_runs_on_crops,
      verify_do_picture_classification_false_skips,
      verify_model_passes_name_the_engines_that_run,
      verify_picture_capture_encodes_figure_crops,
      verify_page_capture_encodes_previews,
      verify_barcode_decode_triggers_on_class,
      verify_barcode_gate_and_forced_mode,
      verify_partial_digital_merges_with_ocr,
      verify_source_warnings_ride_on_every_delivered_page,
      verify_source_warnings_are_asked_after_the_last_read,
      verify_inspector_page_set_restricts_ocr,
      verify_recognition_modes_outrank_the_page_set,
      verify_ocr_off_reads_only_the_embedded_layer,
      verify_ocr_off_still_runs_layout,
      verify_replace_broken_text_layer_replaces_only_weak_pages,
      verify_force_ocr_replaces_the_embedded_layer,
      verify_render_dpi_reaches_source_factory,
      verify_precomputed_digest_reaches_the_backend,
      verify_passwords_reach_the_source_before_it_opens,
      verify_cancel_and_deadline_reach_the_source,
    verify_blocked_open_does_not_stall_scheduling,
      verify_delivery_cancellation_drains_queued_work,
      verify_page_credits_bound_a_document,
      verify_uncredited_document_survives_later_submissions,
      verify_turned_scan_is_rerecognized_upright,
      verify_upside_down_scan_takes_one_extra_pass,
      verify_request_orientation_overrides_server_default,
      verify_digital_layer_and_disabled_recovery_never_rerecognize,
      verify_page_range_restricts_scheduled_pages,
      verify_table_and_figure_crops_run_as_one_batch,
      verify_digital_layer_overlaps_layout_with_ocr,
      verify_raster_released_before_png_encode,
  });
}
