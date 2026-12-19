#include <atomic>
#include <cstdlib>
#include <thread>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include "../src/chunking/chunker.h"
#include "../src/parse_support.h"
#include "../src/source_parse.h"
#include "ai/pipestream/unlimitedocr/v1/unlimited_ocr.grpc.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_parser_service.h"
#include "support/check.h"

namespace {
namespace doc = ai::pipestream::document::v1;
namespace ocr = ai::pipestream::unlimitedocr::v1;
namespace parse = ai::pipestream::parse::v1;
using grparse_test::require;
using namespace std::chrono_literals;
using Event = ocr::ParseDocumentResponse;
constexpr auto kId = parse::COLLECTOR_UNLIMITED_OCR;

class ServerFixture {
 public:
  explicit ServerFixture(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) throw std::runtime_error("fake server failed to start");
  }
  ~ServerFixture() {
    if (server_ != nullptr) server_->Shutdown(std::chrono::system_clock::now() + 2s);
  }
  std::string target() const { return "127.0.0.1:" + std::to_string(port_); }
  std::shared_ptr<grpc::Channel> channel() const {
    return grpc::CreateChannel(target(), grpc::InsecureChannelCredentials());
  }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

// A multi-page TIFF the leg rasterizes in process, one page per frame.
std::shared_ptr<const std::string> pages_tiff(int count) {
  std::vector<cv::Mat> pages;
  for (int index = 0; index < count; ++index) {
    pages.emplace_back(24, 16, CV_8UC3, cv::Scalar(10 * index, 20, 30));
  }
  std::vector<unsigned char> tiff;
  require(cv::imencodemulti(".tiff", pages, tiff), "encode the multi-page fixture");
  return std::make_shared<const std::string>(reinterpret_cast<const char*>(tiff.data()),
                                             tiff.size());
}
class NoRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override {
    throw std::runtime_error("Unlimited OCR ran the CV path");
  }
};


std::vector<Event> script() {
  std::vector<Event> events(7);
  // Pages 1 and 3 each have two steps including EOS. Page 2 has two
  // failures, an empty decode and a legacy offset that must survive as is.
  for (int index : {0, 4}) {
    auto* tokens = events[index].mutable_tokens();
    tokens->set_page_no(index == 0 ? 1 : 3);
    tokens->set_first_step(index == 0 ? 0 : 2);
    tokens->set_text("raw<eos>");
    tokens->add_steps()->set_token(42);
    auto* eos = tokens->add_steps();
    eos->set_token(9);
    eos->set_piece("<eos>");
    eos->set_logprob(-1.5F);
    eos->set_model_token(12);
    eos->set_model_logprob(-0.25F);
    eos->set_intervention(ocr::INTERVENTION_PAGE_GUARD);
  }
  for (int index : {1, 2}) {
    auto* failure = events[index].mutable_page_failure();
    failure->set_page_no(2);
    failure->set_code(index == 1 ? ocr::PAGE_FAILURE_CODE_REPETITION
                                 : ocr::PAGE_FAILURE_CODE_UNPARSEABLE_OUTPUT);
    failure->set_detail(index == 1 ? "repeat" : "invalid layout");
  }
  events[3].mutable_tokens()->set_page_no(2);
  events[3].mutable_tokens()->set_first_step(3);
  auto* document = events[5].mutable_document();
  document->mutable_body()->set_self_ref("#/body");
  document->mutable_body()->add_children()->set_ref("#/texts/0");
  auto* base = document->add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->mutable_parent()->set_ref("#/body");
  base->set_label(doc::DOC_ITEM_LABEL_TEXT);
  base->set_text("folded text");
  base->add_prov()->set_page_no(1);
  (*document->mutable_pages())[1].set_page_no(1);
  base->add_source()->mutable_collector()->set_collector("unlimited-ocr");
  auto* done = events[6].mutable_complete();
  done->set_pages_ok(2);
  done->set_pages_failed(1);
  done->set_completion_tokens(4);
  return events;
}

class Fake final : public ocr::UnlimitedOcrService::Service {
 public:
  std::vector<Event> events = script();
  grpc::Status status;
  bool check_options = false;

  grpc::Status ParseDocument(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<Event, ocr::ParseDocumentRequest>* stream) override {
    ocr::ParseDocumentRequest request;
    if (!stream->Read(&request) || !request.has_options() ||
        request.options().page_count() != 3 || !request.options().emit_document()) {
      return {grpc::StatusCode::INTERNAL, "expected options first"};
    }
    const auto& options = request.options();
    if (check_options && (options.view_mode() != ocr::VIEW_MODE_TILED ||
                          options.page_window() != 2 || options.max_tokens_per_page() != 100 ||
                          options.abort_on_error())) {
      return {grpc::StatusCode::INTERNAL, "wrong typed options"};
    }
    for (uint32_t page = 1; page <= 3; ++page) {
      if (!stream->Read(&request) || request.page().page_no() != page ||
          request.page().width_px() != 16 || request.page().height_px() != 24 ||
          !request.page().png().starts_with("\x89PNG\r\n\x1a\n")) {
        return {grpc::StatusCode::INTERNAL, "expected ordered PNG"};
      }
    }
    for (const auto& event : events) stream->Write(event);
    return status;
  }
};

void verify_conversion() {
  Fake fake;
  fake.check_options = true;
  ServerFixture peer(&fake);
  NoRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2});
  grparse::CollectorTargets targets;
  targets.unlimited_ocr = peer.target();
  grparse::DocumentParserService parser(scheduler,
                                        std::make_shared<grparse::CollectorEndpoints>(targets));
  ServerFixture server(&parser);
  auto client = parse::ParseService::NewStub(server.channel());
  parse::ConvertSourceRequest request;
  auto* file = request.mutable_request()->add_sources()->mutable_file();
  const auto bytes = pages_tiff(3);
  file->set_filename("pages.tiff");
  file->set_base64_string(grparse::encode_base64(bytes->data(), bytes->size()));
  auto* options = request.mutable_request()->mutable_options();
  options->add_collectors(kId);
  options->add_to_formats(parse::OUTPUT_FORMAT_CHUNKS);
  auto* ocr_options = options->mutable_unlimited_ocr_options();
  ocr_options->set_view_mode(parse::UnlimitedOcrOptions::VIEW_MODE_TILED);
  ocr_options->set_page_window(2);
  ocr_options->set_max_tokens_per_page(100);
  parse::ConvertSourceResponse result;
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  const auto status = client->ConvertSource(&context, request, &result);
  require(status.ok(), "ConvertSource failed: " + status.error_message());
  require(result.response().text_offsets_size() == 1 &&
              result.response().text_offsets(0).source() == parse::TEXT_SOURCE_OCR, "unary OCR offset");
  const auto& document = result.response().document().doc();
  require(document.texts_size() == 1, "folded text in merged arena");
  const auto& base = document.texts(0).text().base();
  require(base.text() == "folded text" && base.source_size() == 1 &&
              base.source(0).collector().collector() == "unlimited-ocr",
          "source-tagged item");
  require(document.generation_traces_size() == 3, "one trace per page");
  for (int index : {0, 1, 2}) {
    const auto& trace = document.generation_traces(index);
    require(trace.page_no() == index + 1 && trace.source().collector() == "unlimited-ocr" &&
                trace.source().model() == "Unlimited-OCR-2", "trace attribution");
    if (index == 1) {
      require(trace.first_step() == 3 && trace.steps_size() == 0, "empty failed-page record");
      continue;
    }
    require(trace.first_step() == static_cast<uint64_t>(index) && trace.text() == "raw<eos>" &&
                trace.steps_size() == 2 && trace.steps(0).token() == 42, "raw trace");
    const auto& eos = trace.steps(1);
    require(eos.token() == 9 && eos.piece() == "<eos>" && eos.logprob() == -1.5F &&
                eos.model_token() == 12 && eos.model_logprob() == -0.25F &&
                eos.intervention() == doc::GENERATION_INTERVENTION_PAGE_GUARD, "lossless EOS");
  }
  int warnings = 0;
  for (const auto& warning : document.warnings()) {
    if (warning.source().collector() != "unlimited-ocr") continue;
    require(warning.page_no() == 2 && warning.message().contains(warnings ? "invalid layout" : "repeat"),
            "each failure kept on page two");
    ++warnings;
  }
  require(warnings == 2, "both warnings for one failed page");

  grparse::DocumentStreamingService streaming(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  ServerFixture stream_server(&streaming);
  auto stream_client = parse::ParseStreamingService::NewStub(stream_server.channel());
  grpc::ClientContext stream_context;
  stream_context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = stream_client->StreamProcessDocument(&stream_context);
  parse::DocumentChunk chunk;
  chunk.set_filename("pages.tiff");
  chunk.set_document_id("pages");
  chunk.set_content_type("image/tiff");
  chunk.add_collectors(kId);
  *chunk.mutable_unlimited_ocr_options() = *ocr_options;
  chunk.set_data(*bytes);
  chunk.set_complete(true);
  require(stream->Write(chunk), "write streaming input");
  stream->WritesDone();
  parse::DocumentStreamEvent event;
  bool delivered = false;
  bool projected = false;
  while (stream->Read(&event)) {
    if (event.has_page() && event.page().text_offsets_size() == 1) {
      projected = event.page().text_offsets(0).source() == parse::TEXT_SOURCE_OCR;
    }
    if (!event.has_collector_document()) continue;
    const auto& leg = event.collector_document();
    delivered = leg.collector() == kId && leg.document().generation_traces_size() == 3 &&
                leg.document().texts_size() == 1;
  }
  const auto stream_status = stream->Finish();
  require(stream_status.ok() && delivered && projected, "streamed collector: " + stream_status.error_message());
  for (auto pipeline : {parse::PROCESSING_PIPELINE_NATIVE, parse::PROCESSING_PIPELINE_VLM}) {
    options->set_pipeline(pipeline);
    grpc::ClientContext unary;
    unary.set_deadline(std::chrono::system_clock::now() + 5s);
    parse::ConvertSourceResponse refused;
    auto conflict = client->ConvertSource(&unary, request, &refused);
    require(conflict.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                conflict.error_message().contains("COLLECTOR_UNLIMITED_OCR"),
            "unary pipeline conflict: " + conflict.error_message());
    parse::StreamDocumentRequest streamed;
    *streamed.mutable_request() = request.request();
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + 5s);
    auto reader = stream_client->StreamDocument(&ctx, streamed);
    parse::StreamDocumentResponse envelope;
    require(!reader->Read(&envelope), "refused pipeline must produce no envelope");
    conflict = reader->Finish();
    require(conflict.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                conflict.error_message().contains("COLLECTOR_UNLIMITED_OCR"),
            "stream pipeline conflict: " + conflict.error_message());
  }
  options->clear_pipeline();
  options->mutable_page_range()->set_start(1);
  options->mutable_page_range()->set_end(2);
  require(grparse::validate_options(*options, "ConvertSource").error_code() ==
              grpc::StatusCode::UNIMPLEMENTED, "explicit range must not silently read all pages");
}

// Exercise the real dispatcher and coordinator so a bad stream cannot
// publish even a partial document alongside a successful sibling.
grparse::CoordinatorResult collect(std::vector<Event> events, grpc::Status status = {},
                                   bool configured = true) {
  Fake fake;
  fake.events = std::move(events);
  fake.status = std::move(status);
  ServerFixture peer(&fake);
  grparse::CollectorTargets targets;
  if (configured) targets.unlimited_ocr = peer.target();
  auto endpoints = std::make_shared<grparse::CollectorEndpoints>(targets);
  const auto bytes = pages_tiff(3);
  auto run = [&] {
    return grparse::run_remote_collector(kId, endpoints, "id", "pages.tiff", "image/tiff",
                                         bytes, {}, std::chrono::system_clock::now() + 10s);
  };
  doc::Document base;
  base.add_texts()->mutable_text()->mutable_base()->set_self_ref("#/texts/0");
  base.add_generation_traces()->mutable_source()->set_collector("other");
  return grparse::run_collectors({{kId, run}}, std::move(base));
}

void verify_selection_and_status() {
  require(grparse::route_collector("x.pdf", "application/pdf") != kId &&
              grparse::route_collector("x.png", "image/png") != kId, "never auto-selected");
  const auto unset = collect({}, {}, false);
  require(unset.failures.size() == 1 &&
              unset.failures[0].code == grpc::StatusCode::FAILED_PRECONDITION &&
              unset.failures[0].error.contains("GRPARSE_UNLIMITED_OCR_TARGET"), "target required");
  for (auto code : {grpc::StatusCode::RESOURCE_EXHAUSTED, grpc::StatusCode::INVALID_ARGUMENT,
                    grpc::StatusCode::ABORTED}) {
    auto events = script();
    events[0].mutable_tokens()->set_first_step(1);
    const auto result = collect(std::move(events), {code, "peer error"});
    require(result.failures.size() == 1 && result.failures[0].id == kId &&
                result.failures[0].code == code && result.failures[0].error.contains("peer error"),
            "peer status wins over protocol error");
  }
  auto events = script();
  events[3].mutable_tokens()->set_first_step(0);
  const auto result = collect(std::move(events));
  require(result.succeeded == 1 && result.document.texts_size() == 2 &&
              result.document.generation_traces_size() == 4 &&
              result.document.generation_traces(0).source().collector() == "other" &&
              result.document.generation_traces(2).first_step() == 0, "additive merge, zero offset");
  const auto offsets = grparse::chunking::derive_offsets(result.document);
  require(offsets.at("#/texts/0").source == parse::TEXT_SOURCE_UNSPECIFIED &&
              offsets.at("#/texts/1").source == parse::TEXT_SOURCE_OCR, "mixed source attribution");
}

void verify_malformed_streams() {
  const auto reject = [](const char* name, auto edit) {
    auto events = script();
    edit(events);
    const auto result = collect(std::move(events));
    require(result.succeeded == 0 && result.failures.size() == 1 &&
                result.failures[0].code == grpc::StatusCode::DATA_LOSS &&
                result.document.texts_size() == 1 && result.document.generation_traces_size() == 1,
            std::string("must reject without merging: ") + name);
  };
  reject("missing failed page", [](auto& e) { e.erase(e.begin() + 3); });
  reject("duplicate trace", [](auto& e) { e[4].mutable_tokens()->set_page_no(2); });
  reject("first offset", [](auto& e) { e[0].mutable_tokens()->set_first_step(1); });
  reject("gap", [](auto& e) { e[4].mutable_tokens()->set_first_step(3); });
  reject("overlap", [](auto& e) { e[4].mutable_tokens()->set_first_step(1); });
  reject("lost EOS", [](auto& e) { e[4].mutable_tokens()->mutable_steps()->RemoveLast(); });
  reject("pages failed", [](auto& e) { e[6].mutable_complete()->set_pages_failed(2); });
  reject("pages ok", [](auto& e) { e[6].mutable_complete()->set_pages_ok(3); });
  reject("missing document", [](auto& e) { e.erase(e.begin() + 5); });
  reject("missing trailer", [](auto& e) { e.pop_back(); });
  reject("duplicate document", [](auto& e) { e.insert(e.begin() + 5, e[5]); });
  reject("event after trailer", [](auto& e) { e.emplace_back().mutable_window_started(); });
}

namespace pdf = ai::protomolt::parse::pdf::v1;

// A real ParseStream transport with a controllable failure at open or render.
// In the rejection case the OCR peer waits for a render to be in flight.
class Backend final : public pdf::PdfBackendService::Service {
 public:
  grpc::Status open_status;
  pdf::RequestOutcome render_status = pdf::REQUEST_OUTCOME_OK;
  std::atomic<bool> rendering{false};

  grpc::Status ParseStream(grpc::ServerContext* context,
      grpc::ServerReaderWriter<pdf::ParseStreamResponse, pdf::ParseStreamRequest>* stream) override {
    pdf::ParseStreamRequest in;
    while (stream->Read(&in)) {
      pdf::ParseStreamResponse out;
      if (in.has_chunk() && in.chunk().last()) {
        if (!open_status.ok()) return open_status;
        auto* caps = out.mutable_parse()->mutable_header()->mutable_capabilities();
        caps->set_load_status(pdf::LOAD_STATUS_OK);
        caps->set_page_count(1);
        stream->Write(out);
        out.Clear();
        out.mutable_request_done()->set_outcome(pdf::REQUEST_OUTCOME_OK);
        stream->Write(out);
      } else if (in.has_render()) {
        rendering = true;
        if (render_status == pdf::REQUEST_OUTCOME_OK) {
          while (!context->IsCancelled()) std::this_thread::sleep_for(5ms);
          return grpc::Status::CANCELLED;
        }
        out.set_request_id(in.render().request_id());
        out.mutable_request_done()->set_outcome(render_status);
        stream->Write(out);
      }
    }
    return grpc::Status::OK;
  }
};

class Admission final : public ocr::UnlimitedOcrService::Service {
 public:
  explicit Admission(Backend& backend) : backend_(backend) {}
  grpc::Status ParseDocument(grpc::ServerContext* context,
      grpc::ServerReaderWriter<Event, ocr::ParseDocumentRequest>* stream) override {
    ocr::ParseDocumentRequest in;
    if (!stream->Read(&in)) return grpc::Status::CANCELLED;
    if (backend_.render_status == pdf::REQUEST_OUTCOME_OK) {
      while (!backend_.rendering && !context->IsCancelled()) std::this_thread::sleep_for(5ms);
      return {grpc::StatusCode::RESOURCE_EXHAUSTED, "no OCR slots"};
    }
    while (stream->Read(&in)) {}
    return grpc::Status::OK;
  }
 private:
  Backend& backend_;
};

void verify_backend_status() {
  const auto run = [](grpc::Status open, pdf::RequestOutcome render, grpc::StatusCode expected) {
    Backend backend;
    backend.open_status = open;
    backend.render_status = render;
    ServerFixture pdf_server(&backend);
    Admission peer(backend);
    ServerFixture ocr_server(&peer);
    grparse::CollectorTargets targets;
    targets.unlimited_ocr = ocr_server.target();
    auto endpoints = std::make_shared<grparse::CollectorEndpoints>(targets);
    ::setenv("GRPARSE_PDF_BACKEND", pdf_server.target().c_str(), 1);
    const auto start = std::chrono::steady_clock::now();
    const auto outcome = grparse::run_remote_collector(
        kId, endpoints, "id", "page.pdf", "application/pdf",
        std::make_shared<const std::string>("%PDF-fake"), {},
        std::chrono::system_clock::now() + 8s);
    ::unsetenv("GRPARSE_PDF_BACKEND");
    require(!outcome.success && outcome.code == expected,
            "expected status " + std::to_string(expected) + ", got " +
                std::to_string(outcome.code) + ": " + outcome.error);
    if (open.ok() && render == pdf::REQUEST_OUTCOME_OK) {
      require(backend.rendering && outcome.error.contains("no OCR slots") &&
                  std::chrono::steady_clock::now() - start < 4s,
              "peer rejection interrupts blocked render and keeps its reason");
    }
  };
  run({grpc::StatusCode::UNAVAILABLE, "backend down"}, pdf::REQUEST_OUTCOME_OK,
      grpc::StatusCode::UNAVAILABLE);
  run({grpc::StatusCode::RESOURCE_EXHAUSTED, "backend busy"}, pdf::REQUEST_OUTCOME_OK,
      grpc::StatusCode::RESOURCE_EXHAUSTED);
  run({}, pdf::REQUEST_OUTCOME_RESOURCE_EXHAUSTED, grpc::StatusCode::RESOURCE_EXHAUSTED);
  run({}, pdf::REQUEST_OUTCOME_DEADLINE_EXCEEDED, grpc::StatusCode::DEADLINE_EXCEEDED);
  run({}, pdf::REQUEST_OUTCOME_CANCELLED, grpc::StatusCode::CANCELLED);
  run({}, pdf::REQUEST_OUTCOME_OK, grpc::StatusCode::RESOURCE_EXHAUSTED);
}

}  // namespace

int main() {
  return grparse_test::run_test_main("unlimited-ocr-test", "all checks passed",
      {verify_conversion, verify_selection_and_status, verify_malformed_streams, verify_backend_status});
}
