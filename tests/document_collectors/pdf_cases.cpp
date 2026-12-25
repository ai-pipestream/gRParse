// The pdf collector: its Document, its options and its failures.

#include "cases.h"
#include "pdf_fakes.h"

#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_collectors.h"
#include "grparse/document_parser_service.h"
#include "support/check.h"

namespace document_collectors_test {

namespace parsev1 = ai::pipestream::parse::v1;

namespace {

class FailingPdfService final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    return grpc::Status(grpc::StatusCode::INTERNAL, "lopdf panicked");
  }
};

}  // namespace

void verify_pdf_collects_document_classification_and_warnings() {
  FakePdfService service(pdfv1::PDF_TYPE_TEXT_BASED, {});
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), std::string(300U * 1024U, 'p'));
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.outcome.document.texts(0).text().base().text() == "from pdf",
          "the pdf Document arrives unchanged");
  require(result.classification.pdf_class == grparse::PdfClass::kTextBased,
          "the info event's classification is captured");
  require(result.classification.pages_needing_ocr.empty(),
          "a text-based document names no OCR pages");
  require(result.outcome.warnings.size() == 1 &&
              result.outcome.warnings[0] ==
                  "PARSE_WARNING_CODE_PASSWORD_FALLBACK: extracted whole-document",
          "trailer warnings flatten with their code");
  require(grparse::route_pdf_by_classification(result.classification).fast_path,
          "a fully text-based classification routes to the fast path");
}

void verify_pdf_collector_failure_is_an_outcome() {
  FailingPdfService service;
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(!result.outcome.success && result.outcome.code == grpc::StatusCode::UNAVAILABLE,
          "a collector panic surfaces as a failed, unavailable outcome");
  require(result.outcome.error.contains("lopdf panicked"),
          "the collector's own message survives");
  require(result.classification.pdf_class == grparse::PdfClass::kUnknown,
          "a failed stream carries no classification");
}

void verify_pdf_endpoint_configuration() {
  grparse::CollectorTargets targets;
  grparse::CollectorEndpoints unconfigured(targets);
  require(!unconfigured.has(parsev1::COLLECTOR_PDF),
          "an unset GRPARSE_PDF_TARGET leaves the collector unconfigured");
  targets.pdf = "pdf-inspector:50067";
  grparse::CollectorEndpoints configured(targets);
  require(configured.has(parsev1::COLLECTOR_PDF) &&
              configured.target(parsev1::COLLECTOR_PDF) == "pdf-inspector:50067",
          "the configured target resolves for the pdf collector");
  require(configured.channel(parsev1::COLLECTOR_PDF) != nullptr,
          "a configured target yields a channel");
}

void verify_pdf_plain_leg_returns_the_document() {
  FakePdfService service(pdfv1::PDF_TYPE_MIXED, {2});
  ServerFixture server(&service);
  const auto outcome = grparse::collect_pdf_document(server.channel(), "%PDF-fake");
  require(outcome.success && outcome.document.texts(0).text().base().text() == "from pdf",
          "the plain leg returns the collector's document whatever the class");
}

// The links of the file come with their rectangles, as many as lead somewhere.
void verify_pdf_lists_the_links_of_the_file() {
  const auto link = [](uint32_t page_no, const std::string& uri, uint32_t dest_page_no) {
    pdfv1::LinkTarget target;
    target.set_page_no(page_no);
    target.mutable_rect()->set_x(72);
    target.mutable_rect()->set_y(700);
    target.mutable_rect()->set_width(50);
    target.mutable_rect()->set_height(12);
    target.set_uri(uri);
    target.set_dest_page_no(dest_page_no);
    return target;
  };
  pdfv1::LinkTarget without_place = link(1, "https://example.invalid/nowhere", 0);
  without_place.clear_rect();
  pdfv1::LinkTarget unresolved = link(1, "", 0);
  unresolved.set_dest_name("lost");
  FakePdfService service(pdfv1::PDF_TYPE_TEXT_BASED, {});
  ServerFixture server(&service);
  require(grparse::collect_pdf(server.channel(), "%PDF-fake").links.empty(),
          "an inspector that lists no links");

  service.set_links({link(1, "https://example.invalid/data", 4), without_place, unresolved,
                     link(2, "", 3)});
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "the parse succeeds: " + result.outcome.error);
  require_equal(result.links.size(), size_t{2}, "the links that have a place and a target");
  require_equal(result.links[0].page_no, 1, "the page of the first");
  require_equal(result.links[0].uri, std::string("https://example.invalid/data"), "its address");
  require_equal(result.links[0].dest_page_no, 0, "and only that");
  require_equal(result.links[1].page_no, 2, "the page of the second");
  require_equal(result.links[1].dest_page_no, 3, "the page it leads to");
  const docv1::BoundingBox& box = result.links[0].bbox;
  require(box.coord_origin() == docv1::COORD_ORIGIN_BOTTOMLEFT && box.l() == 72 &&
              box.r() == 122 && box.b() == 700 && box.t() == 712,
          "the rectangle is measured up from the bottom of the page");
}

// What the file says of its pages comes before the inspector reads one, and a
// caller that does not wait for the trailer has it then: the links with the
// sizes that the pages are shown in, the size of the sheet when that is another,
// the printed number and the unit.
void verify_pdf_says_what_the_file_has_ahead_of_the_pages() {
  struct Box {
    double x, y, width, height;
  };
  struct Page {
    std::optional<Box> media;
    std::optional<Box> crop;
    uint32_t rotation = 0;
    std::string shown;
    std::string sheet = "unknown";
  };
  constexpr Box kLetter{0, 0, 612, 792};
  constexpr Box kPart{36, 40, 400, 300};
  const std::vector<Page> pages = {
      {kLetter, kLetter, 0, "612x792"},
      {kLetter, std::nullopt, 0, "612x792"},
      {kLetter, kPart, 0, "400x300", "612x792"},
      {kLetter, kPart, 90, "300x400", "792x612"},
      {kLetter, kPart, 180, "400x300", "612x792"},
      {kLetter, kPart, 270, "300x400", "792x612"},
      {kLetter, Box{0, 0, 612, 700}, 0, "612x700", "612x792"},
      {kLetter, Box{0, 0, 500, 792}, 0, "500x792", "612x792"},
      {kLetter, Box{-50, -50, 500, 1000}, 0, "450x792", "612x792"},
      {kLetter, Box{700, 0, 100, 100}, 0, "612x792", "612x792"},
      {std::nullopt, kPart, 0, "400x300"},
      {std::nullopt, std::nullopt, 0, "unknown"},
  };
  std::vector<pdfv1::PageGeometry> sheets;
  for (const Page& page : pages) {
    pdfv1::PageGeometry& sheet = sheets.emplace_back();
    sheet.set_page_no(static_cast<uint32_t>(sheets.size()));
    sheet.set_rotation(page.rotation);
    const auto set_box = [](const Box& box, pdfv1::Rect* rect) {
      rect->set_x(box.x);
      rect->set_y(box.y);
      rect->set_width(box.width);
      rect->set_height(box.height);
    };
    if (page.media.has_value()) set_box(*page.media, sheet.mutable_media_box());
    if (page.crop.has_value()) set_box(*page.crop, sheet.mutable_crop_box());
  }
  sheets[0].set_label("iv");
  sheets[0].set_user_unit(1);
  sheets[1].set_user_unit(2.5);
  pdfv1::LinkTarget link;
  link.set_page_no(2);
  link.set_uri("https://example.invalid/data");
  link.mutable_rect()->set_width(50);

  // What the caller hears, and how often.
  const auto ahead = [](FakePdfService* service) {
    ServerFixture server(service);
    std::vector<grparse::PdfCatalog> heard;
    const auto result = grparse::collect_pdf(
        server.channel(), "%PDF-fake", grparse::kNoCollectorDeadline, std::nullopt, {}, {},
        [&heard](const grparse::PdfClassification& info, grparse::PdfCatalog catalog) {
          require(info.pdf_class == grparse::PdfClass::kTextBased, "with the classification");
          heard.push_back(std::move(catalog));
        });
    require(result.outcome.success, "the parse succeeds: " + result.outcome.error);
    require_equal(heard.size(), size_t{1}, "the caller hears it once");
    return heard.front();
  };
  FakePdfService service(pdfv1::PDF_TYPE_TEXT_BASED, {});
  service.set_links({link});
  service.set_pages(sheets);
  const grparse::PdfCatalog catalog = ahead(&service);
  require(catalog.hyperlinks.size() == 1 && catalog.hyperlinks[0].page_no == 2 &&
              catalog.hyperlinks[0].uri == link.uri(),
          "the link of the file");
  require_equal(catalog.pages.size(), pages.size(), "all pages");
  const auto words = [](const std::optional<docv1::Size>& size) {
    return size.has_value() ? std::format("{:.0f}x{:.0f}", size->width(), size->height())
                            : std::string("unknown");
  };
  for (size_t index = 0; index < pages.size(); ++index) {
    const int page_no = static_cast<int>(index) + 1;
    const grparse::PdfPageCatalog& listed = catalog.pages.at(page_no);
    require_equal(listed.page_no, page_no, "a page by its number");
    require_equal(words(listed.size), pages[index].shown,
                  std::format("the size of page {}", page_no));
    require_equal(words(listed.media_size), pages[index].sheet,
                  std::format("the sheet of page {}", page_no));
    require_equal(listed.page_label.value_or("none"), std::string(page_no == 1 ? "iv" : "none"),
                  std::format("the printed number of page {}", page_no));
    require_equal(listed.user_unit.value_or(-1), page_no == 2 ? 2.5 : -1.0,
                  std::format("the unit of page {}", page_no));
  }

  FakePdfService without(pdfv1::PDF_TYPE_TEXT_BASED, {});
  const grparse::PdfCatalog nothing = ahead(&without);
  require(nothing.hyperlinks.empty() && nothing.pages.empty(),
          "an inspector without metadata has the caller told all the same");
}

namespace {

// Calls a document scanned and ends the call there, well or not.
class ShortPdfService final : public pdfv1::PdfParseService::Service {
 public:
  explicit ShortPdfService(grpc::Status end) : end_(std::move(end)) {}

  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    pdfv1::ParsePdfResponse event;
    event.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_SCANNED);
    stream->Write(event);
    return end_;
  }

 private:
  const grpc::Status end_;
};

}  // namespace

// Recognition starts on what the inspector says first. It has to hear it also
// when that is all it ever says.
void verify_pdf_says_what_it_knows_when_the_inspector_ends_early() {
  for (const grpc::Status& end :
       {grpc::Status::OK, grpc::Status(grpc::StatusCode::INTERNAL, "lopdf panicked")}) {
    ShortPdfService service(end);
    ServerFixture server(&service);
    int heard = 0;
    const auto result = grparse::collect_pdf(
        server.channel(), "%PDF-fake", grparse::kNoCollectorDeadline, std::nullopt, {}, {},
        [&heard](const grparse::PdfClassification& info, const grparse::PdfCatalog& catalog) {
          require(info.pdf_class == grparse::PdfClass::kScanned, "with the classification");
          require(catalog.hyperlinks.empty() && catalog.pages.empty(), "and nothing else");
          ++heard;
        });
    require(!result.outcome.success, "a stream without a document is none");
    require_equal(heard, 1, "the caller hears it once");
  }
}

// Docling page_range → PdfOptions.first_page/last_page: an inclusive
// 1-indexed span costs two numbers however long it is, and never a page
// list; unset leaves the selection empty (all pages).
void verify_pdf_page_range_forwards_as_a_span() {
  FakePdfService service(pdfv1::PDF_TYPE_TEXT_BASED, {});
  ServerFixture server(&service);
  const auto unset =
      grparse::collect_pdf(server.channel(), "%PDF-fake", grparse::kNoCollectorDeadline);
  require(unset.outcome.success, "unset page_range still collects: " + unset.outcome.error);
  require(service.last_pages().empty() && !service.first_page() && !service.last_page(),
          "without page_range the collector selects no pages");

  const auto ranged = grparse::collect_pdf(server.channel(), "%PDF-fake",
                                           grparse::kNoCollectorDeadline,
                                           std::make_pair(2, 4));
  require(ranged.outcome.success, "page_range collect succeeds: " + ranged.outcome.error);
  require(service.last_pages().empty() && service.first_page() == 2U &&
              service.last_page() == 4U,
          "page_range forwards as the inclusive first_page/last_page span");

  const auto head = grparse::collect_pdf(server.channel(), "%PDF-fake",
                                         grparse::kNoCollectorDeadline, std::make_pair(1, 3));
  require(head.outcome.success, "a leading span collects: " + head.outcome.error);
  require(!service.first_page() && service.last_page() == 3U,
          "a span from page 1 leaves first_page at its default");

  // Docling's "to the end" span, (1, sys.maxsize) clamped to INT32_MAX on
  // this wire, is the whole document: no selection at all.
  const auto open_ended = grparse::collect_pdf(
      server.channel(), "%PDF-fake", grparse::kNoCollectorDeadline,
      std::make_pair(1, std::numeric_limits<int>::max()));
  require(open_ended.outcome.success, "open-ended page_range collects: " + open_ended.outcome.error);
  require(service.last_pages().empty() && !service.first_page() && !service.last_page(),
          "an open-ended span from page 1 selects nothing");

  // A tail far into a long document is still two numbers, not a list.
  const auto tail = grparse::collect_pdf(server.channel(), "%PDF-fake",
                                         grparse::kNoCollectorDeadline,
                                         std::make_pair(250000, std::numeric_limits<int>::max()));
  require(tail.outcome.success, "an open-ended tail collects: " + tail.outcome.error);
  require(service.last_pages().empty() && service.first_page() == 250000U &&
              !service.last_page(),
          "an open-ended span from a later page sends first_page alone");
}

namespace {

// A trailer warning the vendored contract learned after the client was
// written still prints by its enum name, never as a bare number.
class OutOfRangePdfService final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    pdfv1::ParsePdfResponse event;
    event.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_TEXT_BASED);
    event.mutable_info()->set_page_count(2);
    stream->Write(event);
    event.Clear();
    *event.mutable_document() = canned_document("pdf");
    stream->Write(event);
    event.Clear();
    auto* warning = event.mutable_status()->add_warnings();
    warning->set_code(pdfv1::PARSE_WARNING_CODE_PAGES_OUT_OF_RANGE);
    warning->set_message("pages 7, 9 are past the end of a 2-page document");
    stream->Write(event);
    return grpc::Status::OK;
  }
};

}  // namespace

void verify_pdf_out_of_range_warning_prints_by_name() {
  OutOfRangePdfService service;
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.outcome.warnings.size() == 1 &&
              result.outcome.warnings[0] ==
                  "PARSE_WARNING_CODE_PAGES_OUT_OF_RANGE: pages 7, 9 are past the end of a "
                  "2-page document",
          "the out-of-range trailer warning carries its code name");
}

}  // namespace document_collectors_test
