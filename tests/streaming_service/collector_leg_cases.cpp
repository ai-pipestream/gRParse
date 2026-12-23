// The dialed collector legs: what each is sent, and what its pages cost.

#include "cases.h"
#include "pdf.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/ebcdic/v1/ebcdic_service.grpc.pb.h"
#include "ai/pipestream/email/v1/email_service.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "ai/pipestream/unlimitedocr/v1/unlimited_ocr.grpc.pb.h"
#include "lolhtml/v1/lolhtml_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"

namespace streaming_service_test {

namespace ebcdicv1 = ai::pipestream::ebcdic::v1;
namespace lolv1 = lolhtml::v1;
namespace ocrv1 = ai::pipestream::unlimitedocr::v1;

namespace {

// Records the document_id each upload names, then fails the leg; the ids
// are what a collector's logs correlate a parse by.
class RecordingEmailService final : public ai::pipestream::email::v1::EmailParseService::Service {
 public:
  grpc::Status ParseEmail(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::email::v1::ParseEmailResponse,
                               ai::pipestream::email::v1::ParseEmailRequest>* stream) override {
    ai::pipestream::email::v1::ParseEmailRequest request;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        std::lock_guard<std::mutex> lock(mutex);
        document_ids.push_back(request.options().document_id());
      }
    }
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "recording email fake");
  }

  std::mutex mutex;
  std::vector<std::string> document_ids;
};

}  // namespace

// Two uploads of one filename reach a collector under distinct ids, each
// still naming the file.
void verify_remote_legs_get_a_per_call_document_id() {
  RecordingEmailService email;
  grpc::ServerBuilder email_builder;
  int email_port = 0;
  email_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &email_port);
  email_builder.RegisterService(&email);
  auto email_server = email_builder.BuildAndStart();
  require(email_server && email_port != 0, "fake email collector failed to start");

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.email = "127.0.0.1:" + std::to_string(email_port);
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "document id test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  for (int call = 0; call < 2; ++call) {
    pipestream::parse::v1::ConvertSourceRequest request;
    auto* source = request.mutable_request()->add_sources()->mutable_file();
    source->set_filename("mail.eml");
    const std::string bytes = "From: a@example.test\r\nSubject: hi\r\n\r\nbody\r\n";
    source->set_base64_string(grparse::encode_base64(bytes.data(), bytes.size()));
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(!status.ok(), "the failing email leg fails the parse");
  }
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  email_server->Shutdown(std::chrono::system_clock::now() + 2s);
  email_server->Wait();
  std::lock_guard<std::mutex> lock(email.mutex);
  require(email.document_ids.size() == 2, "both uploads reached the email collector");
  require(email.document_ids[0] != email.document_ids[1],
          "two calls must not share a document_id: " + email.document_ids[0]);
  for (const auto& id : email.document_ids) {
    require(id.starts_with("mail.eml#"), "the id still names the file: " + id);
  }
}

// A collector's projected page events never took a scheduler credit, so
// writing them must not hand one back: beside a held head-of-line CV page,
// stray credits would let the scheduler run past the page window and trip
// the stream's buffer bound on a client that reads everything.
void verify_collector_pages_return_no_scheduler_credit(const std::string& pdf_target) {
  constexpr int kPages = 8;
  grparse::PageScheduler::Options options{
      .document_queue_capacity = 4,
      .render_queue_capacity = 16,
      .inference_queue_capacity = 16,
      .assembly_queue_capacity = 16,
      .render_workers = 4,
      .inference_workers = 4,
      .assembly_workers = 2,
      .page_window = 2,
  };
  HeadOfLineRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, options,
                                   [pages = kPages](std::shared_ptr<const std::string>, bool,
                                                    double, const std::string&) {
                                     return std::make_shared<WideSource>(pages);
                                   });
  grparse::CollectorTargets targets;
  targets.pdf = pdf_target;
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "credit test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("mixed-plan");
  source.set_filename("mixed.pdf");
  source.set_content_type("application/pdf");
  source.set_data("%PDF-in-memory");
  source.add_collectors(pipestream::parse::v1::COLLECTOR_GRPARSE_CV);
  source.add_collectors(pipestream::parse::v1::COLLECTOR_PDF);
  source.set_complete(true);
  require(stream->Write(source), "credit test client could not write the source chunk");
  stream->WritesDone();
  int cv_pages = 0;
  int collector_documents = 0;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_page() && event.page().texts_size() > 0 &&
        event.page().texts(0).text().base().text().starts_with("page-")) {
      ++cv_pages;
    }
    if (event.has_collector_document()) ++collector_documents;
  }
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(status.ok(), "a mixed plan must not overrun the page window: " + status.error_message());
  require(cv_pages == kPages, "every CV page streams beside the collector's pages");
  require(collector_documents == 1, "the pdf collector's document streams once");
}

namespace {

docv1::Document canned_collector_document(const std::string& collector) {
  docv1::Document document;
  document.set_schema_name("docling_document_v2");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  auto* base = document.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_text("from " + collector);
  base->add_source()->mutable_collector()->set_collector(collector);
  document.mutable_body()->add_children()->set_ref("#/texts/0");
  return document;
}

class FakeEbcdicService final : public ebcdicv1::EbcdicParseService::Service {
 public:
  grpc::Status ParseEbcdic(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ebcdicv1::ParseEbcdicResponse, ebcdicv1::ParseEbcdicRequest>* stream)
      override {
    ebcdicv1::ParseEbcdicRequest request;
    ebcdicv1::ParseOptions options;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        options = request.options();
      } else {
        bytes += request.chunk();
      }
    }
    if (!options.has_layout() || options.layout().records_size() != 1 ||
        options.layout().records(0).name() != "CUSTOMER" || !options.emit_document() ||
        bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake ebcdic expects the layout as the request gave it");
    }
    ebcdicv1::ParseEbcdicResponse event;
    *event.mutable_document() = canned_collector_document("ebcdic");
    stream->Write(event);
    event.Clear();
    event.mutable_status();
    stream->Write(event);
    return grpc::Status::OK;
  }
};

class FakeLolHtmlService final : public lolv1::LolHtmlService::Service {
 public:
  grpc::Status Extract(grpc::ServerContext*,
                       grpc::ServerReaderWriter<lolv1::ExtractResponse, lolv1::ExtractRequest>* stream)
      override {
    lolv1::ExtractRequest request;
    lolv1::ExtractOptions options;
    bool options_seen = false;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        options = request.options();
        options_seen = true;
      } else {
        bytes += request.chunk();
      }
    }
    if (!options_seen || options.rules_size() != 1 || options.rules(0).id() != "links" ||
        bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake lol-html expects the typed rules and bytes");
    }
    lolv1::ExtractResponse event;
    event.mutable_started()->set_rule_count(1);
    stream->Write(event);
    event.Clear();
    auto* element = event.mutable_element();
    element->set_rule_id("links");
    element->set_tag_name("a");
    auto* attribute = element->add_attributes();
    attribute->set_name("href");
    attribute->set_value("/about");
    stream->Write(event);
    event.Clear();
    auto* text = event.mutable_text();
    text->set_rule_id("links");
    text->set_text("About us");
    text->set_text_type(lolv1::TEXT_TYPE_DATA);
    stream->Write(event);
    event.Clear();
    auto* finished = event.mutable_finished();
    finished->set_bytes_parsed(bytes.size());
    (*finished->mutable_matches_by_rule())["links"] = 1;
    stream->Write(event);
    return grpc::Status::OK;
  }
};

std::string start_collector(grpc::Service* service, std::unique_ptr<grpc::Server>* server) {
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(service);
  *server = builder.BuildAndStart();
  require(*server && port != 0, "fake collector failed to start");
  return "127.0.0.1:" + std::to_string(port);
}

}  // namespace

void verify_stream_ebcdic_layout_and_lol_html_options() {
  FakeEbcdicService ebcdic;
  FakeLolHtmlService lol_html;
  std::unique_ptr<grpc::Server> ebcdic_server;
  std::unique_ptr<grpc::Server> lol_server;
  const std::string ebcdic_target = start_collector(&ebcdic, &ebcdic_server);
  const std::string lol_target = start_collector(&lol_html, &lol_server);

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<FakeSource>();
      });
  grparse::CollectorTargets targets;
  targets.ebcdic = ebcdic_target;
  targets.lol_html = lol_target;
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "collector options stream server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    pipestream::parse::v1::DocumentChunk source;
    source.set_document_id("ebcdic-stream");
    source.set_filename("records.bin");
    source.set_content_type("application/octet-stream");
    source.set_data(std::string("\xC1\xC2\xC3", 3));
    source.set_complete(true);
    source.add_collectors(pipestream::parse::v1::COLLECTOR_EBCDIC);
    source.mutable_options()->mutable_ebcdic_layout()->add_records()->set_name("CUSTOMER");
    require(stream->Write(source), "ebcdic stream client could not write the source chunk");
    stream->WritesDone();
    bool saw_document = false;
    pipestream::parse::v1::DocumentStreamEvent event;
    while (stream->Read(&event)) {
      if (event.has_collector_document() &&
          event.collector_document().collector() == pipestream::parse::v1::COLLECTOR_EBCDIC) {
        saw_document = true;
        require(event.collector_document().document().texts_size() == 1 &&
                    event.collector_document().document().texts(0).text().base().text() ==
                        "from ebcdic",
                "ebcdic stream carries the collector Document");
      }
    }
    const grpc::Status status = stream->Finish();
    require(status.ok(), "ebcdic stream with options.ebcdic_layout failed: " + status.error_message());
    require(saw_document, "ebcdic stream emits the collector Document");
  }

  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    pipestream::parse::v1::DocumentChunk source;
    source.set_document_id("lol-html-stream");
    source.set_filename("page.html");
    source.set_content_type("text/html");
    source.set_data("<a href=\"/about\">About us</a>");
    source.set_complete(true);
    source.add_collectors(pipestream::parse::v1::COLLECTOR_LOL_HTML);
    auto* rule = source.mutable_options()->mutable_lol_html_options()->add_rules();
    rule->set_id("links");
    rule->set_selector("a[href]");
    rule->add_captures(lolv1::CAPTURE_TAG_NAME);
    rule->add_captures(lolv1::CAPTURE_ATTRIBUTES);
    rule->add_captures(lolv1::CAPTURE_TEXT);
    require(stream->Write(source), "lol-html stream client could not write the source chunk");
    stream->WritesDone();
    bool saw_groups = false;
    pipestream::parse::v1::DocumentStreamEvent event;
    while (stream->Read(&event)) {
      if (event.has_collector_document() &&
          event.collector_document().collector() == pipestream::parse::v1::COLLECTOR_LOL_HTML) {
        const auto& document = event.collector_document().document();
        saw_groups = document.groups_size() == 1 && document.groups(0).name() == "links";
      }
    }
    const grpc::Status status = stream->Finish();
    require(status.ok(),
            "lol-html stream with options.lol_html_options failed: " + status.error_message());
    require(saw_groups, "lol-html stream produces match groups");
  }

  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  ebcdic_server->Shutdown(std::chrono::system_clock::now() + 2s);
  ebcdic_server->Wait();
  lol_server->Shutdown(std::chrono::system_clock::now() + 2s);
  lol_server->Wait();
}

namespace {

// options.render_scale must reach CollectorRules for the unlimited-OCR
// collector. Raster inputs ignore DPI, so this uses a PDF and a fake
// backend whose rasters are sized from the requested DPI.
class FakeUnlimitedOcrService final : public ocrv1::UnlimitedOcrService::Service {
 public:
  std::atomic<uint32_t> first_width_px{0};

  grpc::Status ParseDocument(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ocrv1::ParseDocumentResponse, ocrv1::ParseDocumentRequest>* stream)
      override {
    ocrv1::ParseDocumentRequest request;
    if (!stream->Read(&request) || !request.has_options() || request.options().page_count() == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake unlimited-ocr expects options first");
    }
    const uint32_t pages = request.options().page_count();
    uint64_t steps = 0;
    for (uint32_t page = 1; page <= pages; ++page) {
      if (!stream->Read(&request) || !request.has_page() || request.page().page_no() != page) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "fake unlimited-ocr expects ordered pages");
      }
      if (page == 1) first_width_px.store(request.page().width_px());
      ocrv1::ParseDocumentResponse event;
      auto* tokens = event.mutable_tokens();
      tokens->set_page_no(page);
      tokens->set_first_step(steps);
      tokens->set_text("raw");
      tokens->add_steps()->set_token(1);
      stream->Write(event);
      ++steps;
    }
    ocrv1::ParseDocumentResponse document_event;
    *document_event.mutable_document() = canned_collector_document("unlimited-ocr");
    stream->Write(document_event);
    ocrv1::ParseDocumentResponse complete_event;
    auto* complete = complete_event.mutable_complete();
    complete->set_pages_ok(pages);
    complete->set_completion_tokens(steps);
    stream->Write(complete_event);
    return grpc::Status::OK;
  }
};

}  // namespace

void verify_stream_options_render_scale_reaches_unlimited_ocr() {
  grparse_test::ScopedPdfBackend pdf_backend;
  const std::string pdf = "%PDF-unlimited-ocr-render-scale";
  pdf_backend.backend().add_document(pdf, {grparse_test::text_page({"Scale"})});

  FakeUnlimitedOcrService ocr;
  std::unique_ptr<grpc::Server> ocr_server;
  const std::string ocr_target = start_collector(&ocr, &ocr_server);

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<FakeSource>();
      });
  grparse::CollectorTargets targets;
  targets.unlimited_ocr = ocr_target;
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "unlimited-ocr render_scale stream server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("unlimited-ocr-scale");
  source.set_filename("page.pdf");
  source.set_content_type("application/pdf");
  source.set_data(pdf);
  source.set_complete(true);
  source.add_collectors(pipestream::parse::v1::COLLECTOR_UNLIMITED_OCR);
  source.mutable_options()->set_render_scale(2.0);
  require(stream->Write(source), "unlimited-ocr stream client could not write the source chunk");
  stream->WritesDone();
  bool saw_document = false;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_collector_document() &&
        event.collector_document().collector() ==
            pipestream::parse::v1::COLLECTOR_UNLIMITED_OCR) {
      saw_document = true;
    }
  }
  const grpc::Status status = stream->Finish();
  require(status.ok(),
          "unlimited-ocr stream with options.render_scale failed: " + status.error_message());
  require(saw_document, "unlimited-ocr stream emits the collector Document");
  // Letter width is 612 pt. render_scale 2.0 is 144 DPI, so the raster is
  // 1224 px wide. The default 200 DPI raster would be 1700 px.
  require(ocr.first_width_px.load() == 1224,
          "options.render_scale must reach the unlimited-OCR collector rules");

  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  ocr_server->Shutdown(std::chrono::system_clock::now() + 2s);
  ocr_server->Wait();
}

namespace {

// Holds the first recognition until released, so one conversion can be
// pinned to the single executor worker while the calls behind it queue.
class GateRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    const int page = image.at<unsigned char>(0, 0);
    std::unique_lock<std::mutex> lock(mutex_);
    entered_ = true;
    entered_signal_.notify_all();
    released_signal_.wait(lock, [this] { return released_; });
    lock.unlock();
    return {100, 200, {{"page-" + std::to_string(page), {{1, 2}, {20, 2}, {20, 12}, {1, 12}}}}};
  }

  void wait_until_entered() {
    std::unique_lock<std::mutex> lock(mutex_);
    entered_signal_.wait(lock, [this] { return entered_; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      released_ = true;
    }
    released_signal_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable entered_signal_;
  std::condition_variable released_signal_;
  bool entered_ = false;
  bool released_ = false;
};

pipestream::parse::v1::ConvertSourceRequest pdf_unary_request() {
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("queued.pdf");
  const std::string bytes = "%PDF-in-memory";
  source->set_base64_string(grparse::encode_base64(bytes.data(), bytes.size()));
  return request;
}

}  // namespace

// A call that dies while it is still in the executor queue must cost nothing
// when its turn comes: the worker asks the context first, answers CANCELLED,
// and never decodes the payload or dials a collector. Proven by pinning the
// only worker to a held conversion, expiring the call queued behind it, and
// reading the collector's dial count afterwards. The expiry is a deadline,
// not TryCancel: a deadline fires from a local timer on both peers, while a
// cancel has to cross the transport as a frame and would race the freed
// worker, making the no-dial assertion a coin flip under parallel test load.
// (TryCancel's client-visible status is pinned by
// verify_unary_cancellation_finishes_without_wedging.)
void verify_queued_then_cancelled_call_never_dials_a_collector() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  PdfInspectorServer inspector_server(&inspector);
  GateRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RoutableDigitalSource>();
      });
  grparse::CollectorTargets targets;
  targets.pdf = inspector_server.target();
  // One worker: the second call cannot start until the first finishes, so
  // the cancel is guaranteed to land while it is still queued.
  grparse::DocumentParserService service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets),
      {.workers = 1, .queue_capacity = 8});
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "queued-cancel test server failed to start");
  const auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port),
                                           grpc::InsecureChannelCredentials());

  grpc::Status holder_status;
  // A stop request opens the gate, so the held conversion (and with it this
  // thread) ends on every exit path and a failed check is reported by name.
  std::jthread holder([&](std::stop_token stop) {
    const std::stop_callback open(stop, [&recognizer] { recognizer.release(); });
    auto client = pipestream::parse::v1::ParseService::NewStub(channel);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 30s);
    pipestream::parse::v1::ConvertSourceResponse response;
    holder_status = client->ConvertSource(&context, pdf_unary_request(), &response);
  });
  recognizer.wait_until_entered();
  require(inspector.dials() == 1, "the held conversion dialed the inspector once");

  grpc::ClientContext expired_context;
  // Short enough to expire while the worker is held, long enough that the
  // call is queued well before it fires.
  expired_context.set_deadline(std::chrono::system_clock::now() + 600ms);
  grpc::Status expired_status;
  std::jthread queued([&] {
    auto client = pipestream::parse::v1::ParseService::NewStub(channel);
    pipestream::parse::v1::ConvertSourceResponse response;
    expired_status = client->ConvertSource(&expired_context, pdf_unary_request(), &response);
  });
  // Long enough for the handler to run and the task to reach the queue; the
  // held worker guarantees it cannot leave the queue before the release.
  std::this_thread::sleep_for(200ms);
  queued.join();
  // The client's own deadline fires locally, so the call always ends
  // DEADLINE_EXCEEDED from the client's side, however the server answered.
  require(expired_status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
          "a queued call outliving its deadline ends as DEADLINE_EXCEEDED, got " +
              expired_status.error_message());

  // The deadline has passed on the server too — its timer is local to the
  // call, so unlike a cancel frame there is nothing still in flight.
  // Releasing the worker now dequeues a task the dequeue check must find
  // dead, deterministically.
  recognizer.release();
  holder.join();
  require(holder_status.ok(), "the held conversion completes: " + holder_status.error_message());
  // The freed worker now dequeues the dead task. Give it room to do the
  // wrong thing before concluding it did the right one.
  std::this_thread::sleep_for(300ms);
  require(inspector.dials() == 1,
          "the expired call must be answered before anything is dialed; dials was " +
              std::to_string(inspector.dials()));

  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

}  // namespace streaming_service_test
