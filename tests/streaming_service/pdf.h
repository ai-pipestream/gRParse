#pragma once

// The fake pdf inspectors, and one unary or streamed PDF conversion against them.

#include "common.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_assembly.h"
#include "grparse/document_parser_service.h"
#include "grparse/layout_engine.h"
#include "grparse/page_scheduler.h"
#include "grparse/stream_delta.h"
#include "support/check.h"

namespace streaming_service_test {

namespace pdfv1 = ai::pipestream::pdf::v1;

// A routable PDF source: full-coverage digital layers on every page, but
// renderable — the inspector's page set can send a page through OCR that
// the coverage heuristic alone would have settled.
class RoutableDigitalSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 3; }
  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    static const std::vector<std::string> text{"", "native-one", "native-two", "native-three"};
    grparse::OcrPage page{100, 200,
                          {{text.at(page_number), {{1, 2}, {20, 2}, {20, 12}, {1, 12}},
                            std::nullopt, grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    return page;
  }
  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

// RoutableDigitalSource's three pages with a raster large enough to crop a
// figure out of, for the runs that install the layout and figure passes.
class ChartRasterSource final : public grparse::PageSource {
 public:
  int page_count() const override { return digital_.page_count(); }
  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    return digital_.extract_digital_page(page_number);
  }
  // Every pixel is the page number, which is how FakeRecognizer tells the
  // page, or a crop of it, apart.
  cv::Mat render_page(int page_number) const override {
    return cv::Mat(200, 100, CV_8UC1, cv::Scalar(page_number)).clone();
  }

 private:
  RoutableDigitalSource digital_;
};

// The layout pass of the chart runs: one picture on every page it is shown.
class ChartRegionDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    return {{"picture", 0.9F, 10, 40, 90, 160}};
  }
};

// The figure pass of the chart runs: every picture is a bar chart, the
// verdict the enrichment leg sends a picture to its peer on.
class BarChartClassifier final : public grparse::FigureClassifierBase {
 public:
  std::vector<grparse::FigureClass> classify(const cv::Mat&) override {
    return {{"bar_chart", 0.9F}};
  }
};

// Serves the inspector's routing contract: the classification first, then
// one folded document, then the status trailer.
class FakePdfInspector final : public pdfv1::PdfParseService::Service {
 public:
  // searchable_scan serves what an OCRmyPDF-style scan looks like on the
  // wire: TEXT_BASED, every page's markdown empty, the fold's only text in
  // the invisible layer, and has_invisible_text on the trailer.
  FakePdfInspector(pdfv1::PdfType type, std::vector<uint32_t> pages_needing_ocr,
                   bool paged_document = false, bool searchable_scan = false)
      : type_(type), pages_needing_ocr_(std::move(pages_needing_ocr)),
        paged_document_(paged_document), searchable_scan_(searchable_scan) {}

  // Counts every dial, so a test can prove a parse that must not happen did
  // not reach the collector.
  int dials() const { return dials_.load(); }

  // Sets PdfInfo.ocr_recommended on the info event: the detection's
  // document-wide judgement that OCR reads the document better than its
  // text layer does.
  void set_ocr_recommended(bool recommended) { ocr_recommended_ = recommended; }
  // Sets PdfInfo.ocr_recommendation_reasons: why detection recommends OCR.
  void set_ocr_recommendation_reasons(std::vector<pdfv1::OcrRecommendationReason> reasons) {
    ocr_recommendation_reasons_ = std::move(reasons);
  }
  // Holds the folded document and the status trailer back this long after
  // the info event: an inspector still reading a long document.
  void set_trailer_delay(std::chrono::milliseconds delay) { trailer_delay_ = delay; }
  // Page labels i, ii and iii, in the metadata event and on Document.pages, the
  // catalog field the CV path cannot read from pixels.
  void set_page_labels(bool labels) { page_labels_ = labels; }
  // Lists a link to `uri` in the metadata event, over the one word that page
  // `page_no` of RoutableDigitalSource has. The pages are sheets of 1000 by 500
  // points, cropped to 800 by 400 and turned.
  void link_page(int page_no, std::string uri) {
    linked_page_ = page_no;
    linked_to_ = std::move(uri);
  }
  // An inspector that cannot read the file's dictionaries sends no metadata.
  void withhold_metadata() { withhold_metadata_ = true; }
  // Adds one picture the fold labels a chart and holds the pixels of: what
  // the enrichment leg sends for its data table.
  void set_chart_picture(std::string png) { chart_png_ = std::move(png); }
  // Ends the call with INTERNAL after the info event: an inspector that
  // classified the document and then died reading it.
  void fail_after_info() { fail_after_info_ = true; }
  // When the trailer went out (steady clock); the epoch until then.
  std::chrono::steady_clock::time_point trailer_sent_at() const {
    std::lock_guard<std::mutex> lock(trailer_mutex_);
    return trailer_sent_at_;
  }

  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    dials_.fetch_add(1);
    pdfv1::ParsePdfRequest request;
    bool emit_document = false;
    bool emit_metadata = false;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        emit_document = request.options().emit_document();
        emit_metadata = request.options().emit_metadata();
      } else {
        bytes += request.chunk();
      }
    }
    if (!emit_document || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake pdf inspector expects emit_document and bytes");
    }
    pdfv1::ParsePdfResponse event;
    auto* info = event.mutable_info();
    info->set_pdf_type(type_);
    info->set_page_count(3);
    info->set_ocr_recommended(ocr_recommended_);
    for (const auto reason : ocr_recommendation_reasons_) info->add_ocr_recommendation_reasons(reason);
    for (const uint32_t page : pages_needing_ocr_) info->add_pages_needing_ocr(page);
    stream->Write(event);
    event.Clear();
    if (emit_metadata && !withhold_metadata_) {
      const auto set_box = [](double x, double y, double width, double height, pdfv1::Rect* box) {
        box->set_x(x);
        box->set_y(y);
        box->set_width(width);
        box->set_height(height);
      };
      for (const uint32_t page_no : {1U, 2U, 3U}) {
        pdfv1::PageGeometry* page = event.mutable_metadata()->add_pages();
        page->set_page_no(page_no);
        if (page_labels_) page->set_label(std::string(page_no, 'i'));
        page->set_rotation(90);
        set_box(0, 0, 1000, 500, page->mutable_media_box());
        set_box(100, 50, 800, 400, page->mutable_crop_box());
      }
      if (linked_page_ > 0) {
        pdfv1::LinkTarget* link = event.mutable_metadata()->add_links();
        link->set_page_no(static_cast<uint32_t>(linked_page_));
        set_box(4, 752, 76, 40, link->mutable_rect());
        link->set_uri(linked_to_);
      }
      stream->Write(event);
      event.Clear();
    }
    if (searchable_scan_) {
      for (const uint32_t page_no : {1U, 2U, 3U}) {
        event.mutable_page()->set_page_no(page_no);
        stream->Write(event);
        event.Clear();
      }
    }
    if (trailer_delay_ > 0ms) std::this_thread::sleep_for(trailer_delay_);
    if (fail_after_info_) {
      return grpc::Status(grpc::StatusCode::INTERNAL, "inspector died after its info event");
    }
    docv1::Document document;
    document.mutable_body()->set_self_ref("#/body");
    document.mutable_furniture()->set_self_ref("#/furniture");
    auto* base = document.add_texts()->mutable_text()->mutable_base();
    base->set_self_ref("#/texts/0");
    base->mutable_parent()->set_ref("#/body");
    base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    base->set_text("from pdf inspector");
    base->add_source()->mutable_collector()->set_collector("pdf");
    document.mutable_body()->add_children()->set_ref("#/texts/0");
    // The real fold reads the file's own dictionaries whenever it folds,
    // and writes the catalog /Lang into source_meta.
    document.mutable_source_meta()->set_language("fr-FR");
    if (page_labels_) {
      for (const int page_no : {1, 2, 3}) {
        auto& page = (*document.mutable_pages())[page_no];
        page.set_page_no(page_no);
        page.set_page_label(page_no == 1 ? "i" : page_no == 2 ? "ii" : "iii");
      }
    }
    if (linked_page_ > 0) {
      // The size of the pages as a reader sees them.
      for (const int page_no : {1, 2, 3}) {
        auto& page = (*document.mutable_pages())[page_no];
        page.set_page_no(page_no);
        page.mutable_size()->set_width(400);
        page.mutable_size()->set_height(800);
      }
    }
    if (paged_document_) {
      // A two-page fold: the first text on page 1 with a box, a second
      // text and a picture on page 2, a page-less table after them, and
      // page sizes the collector measured.
      base->add_prov()->set_page_no(1);
      base->mutable_prov(0)->mutable_bbox()->set_l(10);
      base->mutable_prov(0)->mutable_bbox()->set_t(700);
      base->mutable_prov(0)->mutable_bbox()->set_r(200);
      base->mutable_prov(0)->mutable_bbox()->set_b(690);
      auto* second = document.add_texts()->mutable_section_header()->mutable_base();
      second->set_self_ref("#/texts/1");
      second->mutable_parent()->set_ref("#/body");
      second->set_label(docv1::DOC_ITEM_LABEL_SECTION_HEADER);
      second->set_text("page two heading");
      second->add_prov()->set_page_no(2);
      document.mutable_body()->add_children()->set_ref("#/texts/1");
      auto* picture = document.add_pictures();
      picture->set_self_ref("#/pictures/0");
      picture->mutable_parent()->set_ref("#/body");
      picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
      picture->add_prov()->set_page_no(2);
      document.mutable_body()->add_children()->set_ref("#/pictures/0");
      auto* table = document.add_tables();
      table->set_self_ref("#/tables/0");
      table->mutable_parent()->set_ref("#/body");
      table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
      document.mutable_body()->add_children()->set_ref("#/tables/0");
      for (const int page_no : {1, 2}) {
        auto& page = (*document.mutable_pages())[page_no];
        page.set_page_no(page_no);
        page.mutable_size()->set_width(612);
        page.mutable_size()->set_height(792);
      }
    }
    if (!chart_png_.empty()) {
      const std::string ref = "#/pictures/" + std::to_string(document.pictures_size());
      auto* chart = document.add_pictures();
      chart->set_self_ref(ref);
      chart->mutable_parent()->set_ref("#/body");
      chart->set_label(docv1::DOC_ITEM_LABEL_CHART);
      chart->add_source()->mutable_collector()->set_collector("pdf");
      chart->mutable_image()->set_mimetype("image/png");
      chart->mutable_image()->set_data(chart_png_);
      // On a page, so the stream has a page event to carry it on.
      auto* placed = chart->add_prov();
      placed->set_page_no(1);
      placed->mutable_bbox()->set_l(72);
      placed->mutable_bbox()->set_t(700);
      placed->mutable_bbox()->set_r(300);
      placed->mutable_bbox()->set_b(500);
      document.mutable_body()->add_children()->set_ref(ref);
    }
    if (searchable_scan_) base->set_content_layer(docv1::CONTENT_LAYER_INVISIBLE);
    *event.mutable_document() = std::move(document);
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_pages_extracted(searchable_scan_ ? 3 : 0);
    event.mutable_status()->set_has_invisible_text(searchable_scan_);
    {
      std::lock_guard<std::mutex> lock(trailer_mutex_);
      trailer_sent_at_ = std::chrono::steady_clock::now();
    }
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  pdfv1::PdfType type_;
  std::vector<uint32_t> pages_needing_ocr_;
  bool paged_document_;
  bool searchable_scan_;
  bool ocr_recommended_ = false;
  std::vector<pdfv1::OcrRecommendationReason> ocr_recommendation_reasons_;
  std::atomic<int> dials_{0};
  std::chrono::milliseconds trailer_delay_{0};
  std::string chart_png_;
  bool fail_after_info_ = false;
  bool page_labels_ = false;
  int linked_page_ = 0;
  std::string linked_to_;
  bool withhold_metadata_ = false;
  mutable std::mutex trailer_mutex_;
  std::chrono::steady_clock::time_point trailer_sent_at_{};
};

class FailingPdfInspector final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    return grpc::Status(grpc::StatusCode::INTERNAL, "inspector down");
  }
};

class PdfInspectorServer {
 public:
  explicit PdfInspectorServer(pdfv1::PdfParseService::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (!server_ || port_ == 0) throw std::runtime_error("fake pdf inspector failed to start");
  }
  ~PdfInspectorServer() {
    if (server_) server_->Shutdown();
  }
  std::string target() const { return "127.0.0.1:" + std::to_string(port_); }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

struct UnaryPdfRun {
  grpc::Status status;
  pipestream::parse::v1::ConvertSourceResponse response;
  int recognizer_calls = 0;
};

// One unary ConvertSource for a .pdf against a gRParse whose only
// configured collector is the given pdf inspector target. `page_images`
// asks for a rendered image of every page; a non-empty `password` rides the
// call's metadata as the candidate for an encrypted document.
inline UnaryPdfRun run_unary_pdf(const std::string& pdf_target, bool page_images = false,
                          const std::string& bytes = "%PDF-in-memory",
                          const std::string& password = {},
                          const std::string& enrich_target = {}, bool chart_passes = false,
                          bool formula_enrichment = false) {
  FakeRecognizer recognizer;
  ChartRegionDetector detector;
  BarChartClassifier classifier;
  grparse::PageScheduler::Options options{2, 3, 2, 3, 2, 2, 2};
  options.capture_picture_images = chart_passes;
  grparse::PageScheduler scheduler(
      recognizer, options,
      [chart_passes](std::shared_ptr<const std::string>, bool, double,
                     const std::string&) -> std::shared_ptr<grparse::PageSource> {
        if (chart_passes) return std::make_shared<ChartRasterSource>();
        return std::make_shared<RoutableDigitalSource>();
      },
      chart_passes ? &detector : nullptr, nullptr, chart_passes ? &classifier : nullptr);
  grparse::CollectorTargets targets;
  targets.pdf = pdf_target;
  targets.derender.target = enrich_target;
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "pdf routing test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  if (!password.empty()) context.AddMetadata("document-password", password);
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("routing.pdf");
  source->set_base64_string(grparse::encode_base64(bytes.data(), bytes.size()));
  if (page_images) request.mutable_request()->mutable_options()->set_include_page_images(true);
  if (formula_enrichment) {
    request.mutable_request()->mutable_options()->set_do_formula_enrichment(true);
  }
  UnaryPdfRun run;
  run.status = client->ConvertSource(&context, request, &run.response);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  run.recognizer_calls = recognizer.calls.load();
  return run;
}

struct StreamPdfRun {
  grpc::Status status;
  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  int recognizer_calls = 0;
  // DocumentStreamingService::folded_page_events once the stream ended.
  uint64_t folded_page_events = 0;
};

inline StreamPdfRun run_stream_pdf(
    const std::string& pdf_target, bool capture_page_images = false,
    const std::string& pdf_bytes = "%PDF-in-memory",
    const std::function<void(const pipestream::parse::v1::DocumentStreamEvent&)>& observe = {},
    bool slim_collector_documents = false, std::optional<bool> repair_delta = std::nullopt,
    const std::string& enrich_target = {}, bool chart_passes = false,
    const std::string& password = {}) {
  FakeRecognizer recognizer;
  ChartRegionDetector detector;
  BarChartClassifier classifier;
  grparse::PageScheduler::Options options{2, 3, 2, 3, 2, 2, 2};
  options.capture_page_images = capture_page_images;
  options.capture_picture_images = chart_passes;
  grparse::PageScheduler scheduler(
      recognizer, options,
      [chart_passes](std::shared_ptr<const std::string>, bool, double,
                     const std::string&) -> std::shared_ptr<grparse::PageSource> {
        if (chart_passes) return std::make_shared<ChartRasterSource>();
        return std::make_shared<RoutableDigitalSource>();
      },
      chart_passes ? &detector : nullptr, nullptr, chart_passes ? &classifier : nullptr);
  grparse::CollectorTargets targets;
  targets.pdf = pdf_target;
  targets.derender.target = enrich_target;
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "pdf routing stream server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  if (!password.empty()) context.AddMetadata("document-password", password);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk chunk;
  chunk.set_document_id("pdf-routing");
  chunk.set_filename("routing.pdf");
  chunk.set_content_type("application/pdf");
  chunk.set_data(pdf_bytes);
  chunk.set_complete(true);
  if (slim_collector_documents) chunk.set_slim_collector_documents(true);
  if (repair_delta.has_value()) chunk.set_repair_delta(*repair_delta);
  require(stream->Write(chunk), "pdf routing client could not write the source chunk");
  stream->WritesDone();
  StreamPdfRun run;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (observe) observe(event);
    run.events.push_back(event);
  }
  run.status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  run.recognizer_calls = recognizer.calls.load();
  run.folded_page_events = streaming_service.folded_page_events();
  return run;
}

// The bytes the preview tests send: the fake PDF backend reads them as two
// Letter pages, so the fast path has something to render.
inline const std::string kTwoPagePdf = "%PDF-two-page-preview-fixture";

// The steps DocumentComplete.omitted_steps names, in wire order.
inline std::vector<pipestream::parse::v1::StreamOmittedStep> omitted_steps(
    const pipestream::parse::v1::DocumentComplete& complete) {
  std::vector<pipestream::parse::v1::StreamOmittedStep> steps;
  for (const int step : complete.omitted_steps()) {
    steps.push_back(static_cast<pipestream::parse::v1::StreamOmittedStep>(step));
  }
  return steps;
}

// What a client holds for a streamed PDF once the stream ends: the page
// events folded, the complete event's heading levels applied, then every
// repair event.
inline docv1::Document rebuild_streamed_pdf(const StreamPdfRun& run, const std::string& label) {
  require(!run.events.empty() && run.events.back().has_complete(),
          label + ": the stream closes with the complete event");
  grparse::PageFold fold;
  for (const auto& event : run.events) {
    if (event.has_page()) fold.fold(event.page());
  }
  const auto& complete = run.events.back().complete();
  const std::map<std::string, int32_t> levels(complete.section_header_levels().begin(),
                                              complete.section_header_levels().end());
  docv1::Document rebuilt = fold.document();
  grparse::apply_section_header_levels(levels, &rebuilt);
  for (const auto& event : run.events) {
    if (event.has_repair()) {
      require(grparse::apply_repair_delta(event.repair(), &rebuilt),
              label + ": the repair event applies to the fold");
    }
  }
  return rebuilt;
}

}  // namespace streaming_service_test
