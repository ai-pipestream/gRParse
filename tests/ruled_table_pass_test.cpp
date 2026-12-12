// The ruled table read end to end: the page source asks the PDF backend for
// the page's painted paths and hands their rules on with the text layer, and
// the scheduler's table pass reads a ruled table's grid from them in place
// of the structure model's cells.
#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <vector>

#include "grparse/in_memory_document.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"

namespace {

using namespace std::chrono_literals;

using grparse_test::FakePdfPage;
using grparse_test::require;
using grparse_test::require_equal;
using grparse_test::ScopedPdfBackend;
using grparse_test::text_page;

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

class UnusedRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override { return grparse::OcrPage{1000, 1000, {}}; }
};

// One digital page that needs no recognition, with or without the rules of
// a 4 x 3 grid framed at (100,100)-(400,300).
class RuledPageSource final : public grparse::PageSource {
 public:
  explicit RuledPageSource(bool ruled) : ruled_(ruled) {}
  int page_count() const override { return 1; }

  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    grparse::OcrPage page{1000, 1000,
                          {{"Total", {{110, 110}, {150, 110}, {150, 120}, {110, 120}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    if (ruled_) {
      page.printed_rules.pixels_per_point = 1.0;
      for (const double y : {100.0, 150.0, 200.0, 250.0, 300.0}) {
        page.printed_rules.rules.push_back({true, y, 100, 400});
      }
      for (const double x : {100.0, 200.0, 300.0, 400.0}) {
        page.printed_rules.rules.push_back({false, x, 100, 300});
      }
    }
    return page;
  }

  cv::Mat render_page(int) const override {
    return cv::Mat(1000, 1000, CV_8UC3, cv::Scalar(255, 255, 255));
  }

 private:
  bool ruled_;
};

class TableDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    return {grparse::LayoutRegion{"table", 0.9F, 100, 100, 400, 300}};
  }
};

// The model's answer: one cell over the whole crop.
class OneCellStructurer final : public grparse::TableStructurer {
 public:
  grparse::TableStructure recognize(const cv::Mat& crop) override {
    calls.fetch_add(1);
    grparse::TableStructure structure;
    structure.rows = 1;
    structure.cols = 1;
    structure.score = 0.75F;
    structure.cells = {grparse::StructuredCell{0, 0, 1, 1, false, 0, 0, crop.cols, crop.rows}};
    return structure;
  }
  std::atomic<int> calls{0};
};

std::shared_ptr<const grparse::OcrPage> parse_page(bool ruled, bool with_model) {
  UnusedRecognizer recognizer;
  TableDetector detector;
  OneCellStructurer structurer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 2, 2, 2, 1, 1, 1},
      [ruled](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RuledPageSource>(ruled);
      },
      &detector, with_model ? &structurer : nullptr);
  std::mutex mutex;
  std::condition_variable changed;
  bool finished = false;
  std::exception_ptr failure;
  std::shared_ptr<const grparse::OcrPage> delivered;
  grparse::PageScheduler::Callbacks callbacks{
      [](int) {},
      [&](int, std::shared_ptr<const grparse::OcrPage> page) {
        const std::lock_guard<std::mutex> lock(mutex);
        delivered = std::move(page);
        return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease;
      },
      [&](std::exception_ptr error) {
        const std::lock_guard<std::mutex> lock(mutex);
        failure = std::move(error);
        finished = true;
        changed.notify_all();
      }};
  scheduler.submit(std::make_shared<const std::string>("memory"), true, std::move(callbacks));
  std::unique_lock<std::mutex> lock(mutex);
  require(changed.wait_for(lock, 10s, [&] { return finished; }), "scheduler timed out");
  require(!failure, "the document failed");
  require(delivered != nullptr, "the page arrived");
  require(with_model == (structurer.calls.load() == 1), "the model runs once per table when installed");
  return delivered;
}

const grparse::LayoutRegion& table_of(const grparse::OcrPage& page) {
  for (const grparse::LayoutRegion& region : page.regions) {
    if (region.label == "table") return region;
  }
  throw std::runtime_error("the page has no table region");
}

void verify_a_ruled_table_takes_the_printed_grid() {
  const auto page = parse_page(/*ruled=*/true, /*with_model=*/true);
  const grparse::LayoutRegion& table = table_of(*page);
  require_equal(table.structured_cells.size(), size_t{12},
                "the cells are the twelve the rules draw, not the model's one");
  require(!table.structure_score.has_value(),
          "the model's score does not describe cells it did not place");
  require(!table.structure_cut.has_value(), "and nothing was cut short");
  const grparse::StructuredCell& first = table.structured_cells.front();
  require(first.row == 0 && first.col == 0 && first.header && first.left == 100 &&
              first.top == 100 && first.right == 200 && first.bottom == 150,
          "in page pixels, row-major, the first row the header");
}

void verify_a_table_without_rules_keeps_the_model() {
  const auto page = parse_page(/*ruled=*/false, /*with_model=*/true);
  const grparse::LayoutRegion& table = table_of(*page);
  require_equal(table.structured_cells.size(), size_t{1}, "the model's cell stays");
  const grparse::StructuredCell& cell = table.structured_cells.front();
  require(cell.left == 100 && cell.top == 100 && cell.right == 400 && cell.bottom == 300,
          "shifted into page coordinates as before");
  require(table.structure_score.has_value() && *table.structure_score == 0.75F,
          "with the model's score");
}

void verify_no_structure_pass_reads_no_rules() {
  // The ruled read is part of the table structure pass: a deployment
  // without that pass gets the same regions as before.
  const auto page = parse_page(/*ruled=*/true, /*with_model=*/false);
  require(table_of(*page).structured_cells.empty(), "no structure pass, no cells");
}

// The page source asks for the painted paths with the text and places their
// rules in the rendered page's pixels, on both wires.
void verify_the_page_source_reads_the_rules() {
  const auto check = [](ScopedPdfBackend& pdf_backend, const std::string& wire) {
    FakePdfPage page = text_page({"Ruled"});
    pdfv1::VectorShape rule;
    rule.set_paint_mode(pdfv1::PATH_PAINT_MODE_STROKE);
    auto* from = rule.add_segments()->mutable_move_to();
    from->set_x(72);
    from->set_y(692);
    auto* to = rule.add_segments()->mutable_line_to();
    to->set_x(540);
    to->set_y(692);
    page.shapes = {rule};
    const std::string bytes = "%PDF-ruled-" + wire;
    pdf_backend.backend().add_document(bytes, {page});
    const auto source = grparse::open_in_memory_document(
        std::make_shared<const std::string>(bytes), true, grparse::kDefaultRenderDpi);
    const auto read = source->extract_digital_page(1);
    require(read.has_value(), wire + ": the page has a text layer");
    const double scale = grparse::kDefaultRenderDpi / 72.0;
    require(std::abs(read->printed_rules.pixels_per_point - scale) < 1e-9,
            wire + ": the rules carry the render scale");
    require_equal(read->printed_rules.rules.size(), size_t{1}, wire + ": the stroked line is a rule");
    const grparse::PrintedRule& found = read->printed_rules.rules[0];
    require(found.horizontal && std::abs(found.at - 100 * scale) < 1e-6 &&
                std::abs(found.start - 72 * scale) < 1e-6 &&
                std::abs(found.end - 540 * scale) < 1e-6,
            wire + ": 100 points under the top edge, in pixels");
    require(source->page_warnings(1).empty(), wire + ": reading the paths adds no warning");
  };
  {
    ScopedPdfBackend unary;
    check(unary, "unary Parse");
  }
  ScopedPdfBackend stream;
  stream.backend().enable_parse_stream();
  check(stream, "ParseStream");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("ruled-table-pass-test", {
      verify_a_ruled_table_takes_the_printed_grid,
      verify_a_table_without_rules_keeps_the_model,
      verify_no_structure_pass_reads_no_rules,
      verify_the_page_source_reads_the_rules,
  });
}
