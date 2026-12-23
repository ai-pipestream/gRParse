// The pdf inspector's classification, and the path each class of document
// takes.

#include "cases.h"
#include "pdf.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"

namespace streaming_service_test {

void verify_pdf_fast_path_skips_the_cv_pipeline() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target());
  require(run.status.ok(), "fast-path parse failed: " + run.status.error_message());
  require(run.recognizer_calls == 0, "the fast path must not touch the recognizer");
  const auto& document = run.response.response().document().doc();
  require(document.texts_size() == 1 &&
              document.texts(0).text().base().text() == "from pdf inspector",
          "the collector's folded document is the parse result");
  require(document.texts(0).text().base().source(0).collector().collector() == "pdf",
          "the fast-path document keeps the collector's source tag");
  require(document.source_meta().language() == "fr-FR",
          "the fast path keeps the /Lang the inspector read from the file's catalog");
}

namespace {

// True when the document carries a warning from `collector` whose message
// contains `fragment`.
bool warned(const docv1::Document& document, const std::string& collector,
            const std::string& fragment) {
  return std::ranges::any_of(document.warnings(), [&](const docv1::CollectorWarning& warning) {
    return warning.source().collector() == collector && warning.message().contains(fragment);
  });
}

}  // namespace

void verify_pdf_searchable_scan_takes_the_cv_path() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/false,
                             /*searchable_scan=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target());
  require(run.status.ok(), "searchable-scan parse failed: " + run.status.error_message());
  require(run.recognizer_calls == 3,
          "every page whose markdown came back empty beside invisible text is recognized, "
          "got " + std::to_string(run.recognizer_calls));
  const auto& document = run.response.response().document().doc();
  for (const auto& item : document.texts()) {
    require(item.text().base().text() != "from pdf inspector",
            "the empty fast-path fold is not the parse result");
  }
  require(warned(document, "pdf", "no body text"), "the refused fast path is recorded as a collector warning");
}

// The newspaper shape: TEXT_BASED, no page named, a fold with body text,
// and the detection recommending OCR for the document. The fold is not the
// parse result, and recognition replaces the layer on every page.
void verify_pdf_ocr_recommendation_takes_the_cv_path() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  inspector.set_ocr_recommended(true);
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target());
  require(run.status.ok(), "recommended-OCR parse failed: " + run.status.error_message());
  require(run.recognizer_calls == 3,
          "a document the inspector recommends OCR for is recognized on every page, got " +
              std::to_string(run.recognizer_calls));
  const auto& document = run.response.response().document().doc();
  for (const auto& item : document.texts()) {
    require(item.text().base().text() != "from pdf inspector",
            "the fold of a document recommended for OCR is not the parse result");
  }
  require(warned(document, "pdf", "recommended OCR"), "the recommendation that refused the fast path is recorded");
}

// The streaming leg routes the same way: no collector-document fast path,
// every page recognized.
void verify_streaming_pdf_ocr_recommendation_takes_the_cv_path() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  inspector.set_ocr_recommended(true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(inspector_server.target());
  require(run.status.ok(), "recommended-OCR stream failed: " + run.status.error_message());
  require(run.recognizer_calls == 3,
          "the streamed leg recognizes every page of a document recommended for OCR, got " +
              std::to_string(run.recognizer_calls));
  for (const auto& event : run.events) {
    require(!event.has_collector_document(),
            "the streamed leg does not deliver the fold as the fast-path result");
  }
}

// An info event that recommends OCR for the whole document settles the
// route before the inspector reads on: the CV run starts at once, so its
// first page reaches the client while the inspector still holds its
// trailer back, and the terminal event still waits for that trailer.
void verify_streaming_forced_ocr_starts_before_the_inspector_trailer() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  inspector.set_ocr_recommended(true);
  inspector.set_trailer_delay(1s);
  PdfInspectorServer inspector_server(&inspector);
  std::optional<std::chrono::steady_clock::time_point> first_page_at;
  std::optional<std::chrono::steady_clock::time_point> complete_at;
  const StreamPdfRun run = run_stream_pdf(
      inspector_server.target(), false, "%PDF-in-memory",
      [&first_page_at, &complete_at](const pipestream::parse::v1::DocumentStreamEvent& event) {
        if (event.has_page() && !first_page_at.has_value()) {
          first_page_at = std::chrono::steady_clock::now();
        }
        if (event.has_complete()) complete_at = std::chrono::steady_clock::now();
      });
  require(run.status.ok(), "early forced-OCR stream failed: " + run.status.error_message());
  require(run.recognizer_calls == 3,
          "the early CV run still recognizes every page, got " +
              std::to_string(run.recognizer_calls));
  const auto trailer_at = inspector.trailer_sent_at();
  require(first_page_at.has_value() && trailer_at != std::chrono::steady_clock::time_point{},
          "the stream delivered a page and the inspector sent its trailer");
  require(*first_page_at < trailer_at,
          "the first CV page arrives before the inspector's trailer, " +
              std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                 trailer_at - *first_page_at)
                                 .count()) +
              " ms ahead");
  require(complete_at.has_value() && *complete_at >= trailer_at,
          "the complete event waits for the inspector to drain");
  for (const auto& event : run.events) {
    require(!event.has_collector_document(),
            "the early route never delivers the fold as the fast-path result");
  }
}

void verify_pdf_classification_restricts_recognition() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target());
  require(run.status.ok(), "routed parse failed: " + run.status.error_message());
  require(run.recognizer_calls == 1,
          "only the inspector's page hits the recognizer, not the coverage heuristic's set");
  require(run.response.response().document().exports().text().contains("native-one"),
          "the cleared pages settle on their embedded layers");
  require(run.response.response().document().doc().source_meta().language() == "fr-FR",
          "the CV route keeps the language the inspector read from the file's catalog");
}

// What the inspector really sends for a born-digital page beside a scan
// (the quickstart sample): MIXED, the scan named, ocr_recommended set, and
// SCANNED_PAGES its only reason. Only the named page is recognized; the
// others keep their exact embedded layers.
void verify_pdf_mixed_recommendation_stays_on_named_pages() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  inspector.set_ocr_recommended(true);
  inspector.set_ocr_recommendation_reasons({pdfv1::OCR_RECOMMENDATION_REASON_SCANNED_PAGES});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target());
  require(run.status.ok(), "recommended mixed parse failed: " + run.status.error_message());
  require(run.recognizer_calls == 1,
          "only the named page of a mixed document recommended for OCR is recognized, got " +
              std::to_string(run.recognizer_calls));
  const std::string& text = run.response.response().document().exports().text();
  require(text.contains("native-one") && text.contains("native-three"),
          "the pages the inspector did not name settle on their embedded layers");
  const auto& document = run.response.response().document().doc();
  require(warned(document, "pdf", "restricted to the 1 page(s)"),
          "the warning says recognition was restricted, not forced");
  require(warned(document, "pdf", "the other pages keep their text layers"),
          "the warning says the recommendation stayed on the scanned pages");
}

// A form whose text sits over a page-sized background image: MIXED with the
// scan named, but TEXT_OVER_PAGE_IMAGE says the recommendation covers the
// other pages too, so every page is recognized as before the reasons field.
void verify_pdf_template_form_recommendation_forces_every_page() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  inspector.set_ocr_recommended(true);
  inspector.set_ocr_recommendation_reasons({pdfv1::OCR_RECOMMENDATION_REASON_SCANNED_PAGES,
                                            pdfv1::OCR_RECOMMENDATION_REASON_TEXT_OVER_PAGE_IMAGE});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target());
  require(run.status.ok(), "template form parse failed: " + run.status.error_message());
  require(run.recognizer_calls == 3,
          "a template form recommended for OCR is recognized on every page, got " +
              std::to_string(run.recognizer_calls));
  require(warned(run.response.response().document().doc(), "pdf", "recommended OCR over the text layer"),
          "the warning says the recommendation covered the text layer");
}

// An inspector older than the reasons field sends a MIXED recommendation
// with no reason; every page is recognized, as the route did before.
void verify_pdf_mixed_recommendation_without_reasons_forces_every_page() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  inspector.set_ocr_recommended(true);
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target());
  require(run.status.ok(), "reasonless mixed parse failed: " + run.status.error_message());
  require(run.recognizer_calls == 3,
          "a mixed recommendation that gives no reason is recognized on every page, got " +
              std::to_string(run.recognizer_calls));
}

void verify_pdf_collector_failure_degrades_to_the_cv_path() {
  FailingPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target());
  require(run.status.ok(), "a down inspector must not fail the parse: " +
                               run.status.error_message());
  require(run.recognizer_calls == 0,
          "the fallback CV run parses digitally, exactly as without the collector");
  require(warned(run.response.response().document().doc(), "pdf",
                 "fell back to the in-process CV path"),
          "the degradation is recorded as a collector warning");
  const auto& warnings = run.response.response().document().doc().warnings();
  require(std::ranges::any_of(warnings,
                              [](const docv1::CollectorWarning& warning) {
                                return warning.code() ==
                                       docv1::WARNING_CODE_COLLECTOR_FALLBACK;
                              }),
          "the degradation carries its typed code, so a consumer need not match the words");
}

namespace {

// Holds the last page's recognition until the client has read page one. A
// server that pushes each page as it is ready gets past the gate at once; one
// that buffered the document would hold page one behind the last page, the
// gate would time out, and opened() would read false.
class LastPageGate final : public grparse::PageRecognizer {
 public:
  explicit LastPageGate(int last_page) : last_page_(last_page) {}

  grparse::OcrPage extract_page(const cv::Mat& image) override {
    const int page = image.at<unsigned char>(0, 0);
    if (page == last_page_) {
      std::unique_lock<std::mutex> lock(mutex_);
      opened_ = condition_.wait_for(lock, 5s, [this] { return first_page_read_; });
    }
    return {100, 200, {{"page-" + std::to_string(page), {{1, 2}, {20, 2}, {20, 12}, {1, 12}}}}};
  }

  void first_page_read() {
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      first_page_read_ = true;
    }
    condition_.notify_all();
  }

  bool opened() {
    const std::lock_guard<std::mutex> lock(mutex_);
    return opened_;
  }

 private:
  const int last_page_;
  std::mutex mutex_;
  std::condition_variable condition_;
  bool first_page_read_ = false;
  bool opened_ = false;
};

// Streams one document through a server whose recognizer is the gate and
// returns the page numbers in arrival order. The window covers every page,
// so only the reactor's own emission decides whether page one leaves the
// server before the last page is recognized.
std::vector<int> stream_behind_gate(LastPageGate& gate, int pages,
                                    grparse::PageSourceFactory source_factory,
                                    grparse::CollectorTargets targets,
                                    const std::string& filename,
                                    const std::string& content_type, const std::string& bytes) {
  grparse::PageScheduler::Options options{
      .document_queue_capacity = 4,
      .render_queue_capacity = 16,
      .inference_queue_capacity = 16,
      .assembly_queue_capacity = 16,
      .render_workers = 4,
      .inference_workers = 4,
      .assembly_workers = 2,
      .page_window = static_cast<size_t>(pages),
  };
  grparse::PageScheduler scheduler(gate, options, std::move(source_factory));
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(std::move(targets)));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "incremental stream server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("incremental");
  source.set_filename(filename);
  source.set_content_type(content_type);
  source.set_data(bytes);
  source.set_complete(true);
  require(stream->Write(source), "incremental client could not write the source chunk");
  stream->WritesDone();
  std::vector<int> page_numbers;
  bool complete = false;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_page()) {
      page_numbers.push_back(event.page().page_number());
      if (event.page().page_number() == 1) gate.first_page_read();
    }
    if (event.has_complete()) complete = true;
  }
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(status.ok(), "incremental stream failed: " + status.error_message());
  require(complete, "incremental stream ends with the complete event");
  return page_numbers;
}

}  // namespace

// Pages leave the server as they are recognized, not when the document is
// done: page one reaches the client while the last page is still inside
// recognition.
void verify_pages_stream_before_the_document_finishes() {
  constexpr int kPages = 6;
  LastPageGate gate(kPages);
  const std::vector<int> pages = stream_behind_gate(
      gate, kPages,
      [count = kPages](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<WideSource>(count);
      },
      grparse::CollectorTargets{}, "scan.png", "image/png", "in-memory-source");
  require(gate.opened(), "page one must reach the client before the last page is recognized");
  require(pages.size() == static_cast<size_t>(kPages), "every page streams");
  for (int index = 0; index < kPages; ++index) {
    require(pages.at(index) == index + 1, "pages stream in document order");
  }
}

// The same holds on the default PDF route for a scan: the inspector's
// classification gates the start of the CV leg, not the delivery of its
// pages, so page one still leaves before the last page is recognized.
void verify_routed_scan_pages_stream_before_the_document_finishes() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_SCANNED, {1, 2, 3});
  PdfInspectorServer inspector_server(&inspector);
  grparse::CollectorTargets targets;
  targets.pdf = inspector_server.target();
  LastPageGate gate(3);
  const std::vector<int> pages = stream_behind_gate(
      gate, 3,
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RoutableDigitalSource>();
      },
      std::move(targets), "scan.pdf", "application/pdf", "%PDF-in-memory");
  require(gate.opened(),
          "a routed scan's page one must reach the client before its last page is recognized");
  require(pages == std::vector<int>({1, 2, 3}), "routed scan pages stream in document order");
}

// gRParse reads PDFs only through a PdfBackendService. With none configured
// a PDF on the CV path fails the way an unconfigured collector does
// (FAILED_PRECONDITION), naming the variable that fixes it.
void verify_pdf_without_backend_fails_precondition() {
  unsetenv("GRPARSE_PDF_BACKEND");
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2});
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "no-backend test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("no-backend");
  source.set_filename("scan.pdf");
  source.set_content_type("application/pdf");
  source.set_data(kTwoPagePdf);
  source.set_complete(true);
  require(stream->Write(source), "no-backend client could not write the source chunk");
  stream->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
  }
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION,
          "a PDF without a backend fails FAILED_PRECONDITION, got " +
              std::to_string(status.error_code()) + ": " + status.error_message());
  require(status.error_message().find("GRPARSE_PDF_BACKEND") != std::string::npos,
          "the error names GRPARSE_PDF_BACKEND: " + status.error_message());
}

void verify_streaming_pdf_classification_restricts_recognition() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_SCANNED, {1, 2, 3});
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(inspector_server.target());
  require(run.status.ok(), "routed stream failed: " + run.status.error_message());
  require(run.recognizer_calls == 3, "a scanned document recognizes every named page");
  require(run.events.size() == 4 && run.events.back().has_complete(),
          "the CV path's page events stream, then the complete event");
  for (int index = 0; index < 3; ++index) {
    require(run.events.at(index).has_page() &&
                run.events.at(index).page().page_number() == index + 1,
            "routed CV pages stream in document order");
  }
}

// The streaming leg scopes a mixed document's recommendation the same way.
void verify_streaming_pdf_mixed_recommendation_stays_on_named_pages() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  inspector.set_ocr_recommended(true);
  inspector.set_ocr_recommendation_reasons({pdfv1::OCR_RECOMMENDATION_REASON_SCANNED_PAGES});
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(inspector_server.target());
  require(run.status.ok(), "recommended mixed stream failed: " + run.status.error_message());
  require(run.recognizer_calls == 1,
          "the streamed leg recognizes only the named page, got " +
              std::to_string(run.recognizer_calls));
  require(run.events.size() == 4 && run.events.back().has_complete(),
          "three page events then complete");
  const auto& first = run.events.at(0).page();
  require(first.page_number() == 1 && first.texts_size() >= 1 &&
              first.texts(0).text().base().text() == "native-one",
          "page one keeps its embedded layer");
  const auto& third = run.events.at(2).page();
  require(third.page_number() == 3 && third.texts_size() >= 1 &&
              third.texts(0).text().base().text() == "native-three",
          "page three keeps its embedded layer");
}

}  // namespace streaming_service_test
