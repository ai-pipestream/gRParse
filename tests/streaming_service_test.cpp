#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <print>
#include <stdexcept>
#include <stop_token>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <malloc.h>

#if defined(__SANITIZE_ADDRESS__)
// From the sanitizer runtime's allocator interface; declared here because
// the image toolchain ships the runtime without its headers.
extern "C" std::size_t __sanitizer_get_current_allocated_bytes();
#endif

#include <google/protobuf/util/message_differencer.h>
#include <grpcpp/grpcpp.h>
#include <opencv2/imgcodecs.hpp>

#include "../src/parse_support.h"
#include "../src/render/renderer_base.h"
#include "../src/source_parse.h"
#include "../src/task_registry.h"
#include "../src/targets/bundle.h"
#include "../src/targets/sha256.h"
#include "../src/targets/zip_writer.h"
#include "ai/pipestream/ebcdic/v1/ebcdic_service.grpc.pb.h"
#include "ai/pipestream/email/v1/email_service.grpc.pb.h"
#include "ai/pipestream/enrich/v1/enrich_service.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "ai/pipestream/unlimitedocr/v1/unlimited_ocr.grpc.pb.h"
#include "ai/pipestream/vlm/v1/vlm_convert.grpc.pb.h"
#include "lolhtml/v1/lolhtml_service.grpc.pb.h"
#include "google/rpc/status.pb.h"
#include "grparse/base64.h"
#include "grparse/confluence_storage.h"
#include "grparse/document_assembly.h"
#include "grparse/document_parser_service.h"
#include "grparse/document_render.h"
#include "grparse/layout_engine.h"
#include "grparse/page_scheduler.h"
#include "grparse/service_version.h"
#include "grparse/stream_delta.h"
#include "grparse/structure_rules.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"
#include "support/loopback_http.h"

namespace {

using namespace std::chrono_literals;
namespace docv1 = ai::pipestream::document::v1;
namespace ebcdicv1 = ai::pipestream::ebcdic::v1;
namespace lolv1 = lolhtml::v1;
namespace ocrv1 = ai::pipestream::unlimitedocr::v1;
namespace pdfv1 = ai::pipestream::pdf::v1;
namespace pipestream = ai::pipestream;

using grparse_test::require;
using grparse_test::require_equal;

// Field-wise message equality. Serialized bytes are not a stable identity:
// protobuf map fields (Chunk.metadata, Chunk.typed_metadata) iterate in a
// per-instance randomized order, so two equal messages built separately can
// serialize differently.
bool same_message(const google::protobuf::Message& a, const google::protobuf::Message& b) {
  return google::protobuf::util::MessageDifferencer::Equals(a, b);
}

class FakeSource final : public grparse::PageSource {
 public:
  explicit FakeSource(bool digital = false) : digital_(digital) {}
  int page_count() const override { return 3; }
  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    if (!digital_) return std::nullopt;
    static const std::vector<std::string> text{"", "native-one", "native-two", "native-three"};
    grparse::OcrPage page{100, 200,
                          {{text.at(page_number), {{1, 2}, {20, 2}, {20, 12}, {1, 12}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    return page;
  }
  cv::Mat render_page(int page_number) const override {
    if (digital_) throw std::runtime_error("digital unary page was rasterized");
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }

 private:
  bool digital_;
};

class FakeRecognizer final : public grparse::PageRecognizer {
 public:
  explicit FakeRecognizer(std::chrono::milliseconds delay = 0ms) : delay_(delay) {}

  grparse::OcrPage extract_page(const cv::Mat& image) override {
    calls.fetch_add(1);
    const int page = image.at<unsigned char>(0, 0);
    std::this_thread::sleep_for(delay_);
    if (page == 1) std::this_thread::sleep_for(30ms);
    static const std::vector<std::string> text{"", "one", "two", "three"};
    // A per-line score so the confidence report has an OCR axis to measure.
    return {100, 200, {{text.at(page), {{1, 2}, {20, 2}, {20, 12}, {1, 12}}, 0.95F}}};
  }

  std::atomic<int> calls{0};

 private:
  std::chrono::milliseconds delay_;
};

grparse::CollectorTargets targets_with_remote_services(bool enabled) {
  grparse::CollectorTargets targets;
  targets.enable_remote_services = enabled;
  return targets;
}

class TestServer final {
 public:
  explicit TestServer(std::chrono::milliseconds inference_delay = 0ms, bool digital = false,
                      std::shared_ptr<grparse::EmbeddingEngine> embeddings = {},
                      bool remote_services = false)
      : recognizer_(inference_delay),
        scheduler_(recognizer_, {2, 3, 2, 3, 2, 2, 2},
                   [this, digital](std::shared_ptr<const std::string>, bool, double render_dpi, const std::string&) {
                     last_render_dpi_.store(render_dpi);
                     return std::make_shared<FakeSource>(digital);
                   }),
        parser_service_(scheduler_,
                        std::make_shared<grparse::CollectorEndpoints>(
                            targets_with_remote_services(remote_services)),
                        grparse::CallExecutor::Options{}, grparse::RepairOptions{}, std::move(embeddings)),
        streaming_service_(scheduler_, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{})) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(&parser_service_);
    builder.RegisterService(&streaming_service_);
    server_ = builder.BuildAndStart();
    if (!server_ || port_ == 0) throw std::runtime_error("test server failed to start");
  }

  ~TestServer() {
    server_->Shutdown(std::chrono::system_clock::now() + 2s);
    server_->Wait();
  }

  std::unique_ptr<pipestream::parse::v1::ParseStreamingService::Stub> stub() const {
    return pipestream::parse::v1::ParseStreamingService::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(port_), grpc::InsecureChannelCredentials()));
  }

  std::unique_ptr<pipestream::parse::v1::ParseService::Stub> unary_stub() const {
    return pipestream::parse::v1::ParseService::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(port_), grpc::InsecureChannelCredentials()));
  }

  grparse::PageScheduler::Metrics metrics() const { return scheduler_.metrics(); }
  int recognizer_calls() const { return recognizer_.calls.load(); }
  double last_render_dpi() const { return last_render_dpi_.load(); }

 private:
  std::atomic<double> last_render_dpi_{0.0};
  FakeRecognizer recognizer_;
  grparse::PageScheduler scheduler_;
  grparse::DocumentParserService parser_service_;
  grparse::DocumentStreamingService streaming_service_;
  std::unique_ptr<grpc::Server> server_;
  int port_ = 0;
};

// Reads a server-side gauge at the moment a call's final status is handed
// to the transport. gRPC runs a server interceptor's PRE_SEND_STATUS hook
// inside Finish, before the status is sent, so what the gauge shows there is
// what the server had done before the client could see the call end: ordered
// by construction, not by timing. `read` runs on the thread that finishes
// the call and under whatever locks it holds, so it must take none of them.
class StatusProbe final {
 public:
  // `method` is the bare RPC name; calls to other methods are not probed.
  StatusProbe(std::string method, std::function<size_t()> read)
      : state_(std::make_shared<State>(std::move(method), std::move(read))) {}

  void install(grpc::ServerBuilder* builder) const {
    std::vector<std::unique_ptr<grpc::experimental::ServerInterceptorFactoryInterface>> creators;
    creators.push_back(std::make_unique<Factory>(state_));
    builder->experimental().SetInterceptorCreators(std::move(creators));
  }

  // The gauge as each probed call's status left, in the order they left.
  std::vector<size_t> readings() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->readings;
  }

 private:
  struct State {
    State(std::string probed, std::function<size_t()> gauge)
        : method("/" + std::move(probed)), read(std::move(gauge)) {}
    const std::string method;
    const std::function<size_t()> read;
    std::mutex mutex;
    std::vector<size_t> readings;
  };

  class Hook final : public grpc::experimental::Interceptor {
   public:
    explicit Hook(std::shared_ptr<State> state) : state_(std::move(state)) {}
    void Intercept(grpc::experimental::InterceptorBatchMethods* methods) override {
      if (methods->QueryInterceptionHookPoint(
              grpc::experimental::InterceptionHookPoints::PRE_SEND_STATUS)) {
        const size_t reading = state_->read();
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->readings.push_back(reading);
      }
      methods->Proceed();
    }

   private:
    std::shared_ptr<State> state_;
  };

  class Factory final : public grpc::experimental::ServerInterceptorFactoryInterface {
   public:
    explicit Factory(std::shared_ptr<State> state) : state_(std::move(state)) {}
    grpc::experimental::Interceptor* CreateServerInterceptor(
        grpc::experimental::ServerRpcInfo* info) override {
      if (!std::string_view(info->method()).ends_with(state_->method)) return nullptr;
      return new Hook(state_);
    }

   private:
    std::shared_ptr<State> state_;
  };

  std::shared_ptr<State> state_;
};

// Holds page one back so the pages behind it pile up undelivered, which is what
// exercises the reactor's buffer bound rather than its steady-state path.
class HeadOfLineRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    const int page = image.at<unsigned char>(0, 0);
    if (page == 1) std::this_thread::sleep_for(400ms);
    return {100, 200, {{"page-" + std::to_string(page), {{1, 2}, {20, 2}, {20, 12}, {1, 12}}}}};
  }
};

class WideSource final : public grparse::PageSource {
 public:
  explicit WideSource(int pages) : pages_(pages) {}
  int page_count() const override { return pages_; }
  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }

 private:
  int pages_;
};

// The reactor's stream buffer bound must track the configured page window:
// with a wide window, a slow head-of-line page piling up the pages behind it
// is well-behaved backpressure the stream absorbs, never a
// RESOURCE_EXHAUSTED offense.
void verify_wide_page_window_streams_completely() {
  constexpr int kPages = 8;
  grparse::PageScheduler::Options options{
      .document_queue_capacity = 4,
      .render_queue_capacity = 16,
      .inference_queue_capacity = 16,
      .assembly_queue_capacity = 16,
      .render_workers = 4,
      .inference_workers = 4,
      .assembly_workers = 2,
      .page_window = kPages,
  };

  HeadOfLineRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, options,
                                   [pages = kPages](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<WideSource>(pages);
                                   });
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "wide-window test server failed to start");

  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("wide-window");
  source.set_filename("image.png");
  source.set_content_type("image/png");
  source.set_data("in-memory-source");
  source.set_complete(true);
  require(stream->Write(source), "wide-window client could not write source chunk");
  stream->WritesDone();

  std::vector<int> page_numbers;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_page()) page_numbers.push_back(event.page().page_number());
  }
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();

  require(status.ok(), "wide page window stream failed: " + status.error_message());
  require(page_numbers.size() == static_cast<size_t>(kPages), "wide window page count");
  for (int index = 0; index < kPages; ++index) {
    require(page_numbers.at(index) == index + 1, "wide window pages must stay in document order");
  }
}

pipestream::parse::v1::DocumentChunk chunk(bool complete) {
  pipestream::parse::v1::DocumentChunk value;
  value.set_document_id("contract-test");
  value.set_filename("image.png");
  value.set_content_type("image/png");
  value.set_data("in-memory-source");
  value.set_complete(complete);
  return value;
}

void verify_ordered_page_stream(TestServer* server) {
  auto client = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  require(stream->Write(chunk(true)), "client could not write source chunk");
  stream->WritesDone();

  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) events.push_back(event);
  const grpc::Status status = stream->Finish();
  require(status.ok(), "stream failed: " + status.error_message());
  require(events.size() == 4, "expected three page events and one final event");

  for (int index = 0; index < 3; ++index) {
    const auto& page = events.at(index).page();
    require(events.at(index).total_pages() == 3, "total page count");
    require(page.page_number() == index + 1, "pages must emit in document order");
    require(page.texts_size() == 1 && page.text_offsets_size() == 1, "page text payload");
    require(page.texts(0).text().base().self_ref() == "#/texts/" + std::to_string(index),
            "stable stream reference");
  }
  require(events.at(0).page().text_offsets(0).utf_start() == 0 &&
              events.at(0).page().text_offsets(0).utf_end() == 3,
          "page one offsets");
  require(events.at(1).page().text_offsets(0).utf_start() == 4 &&
              events.at(1).page().text_offsets(0).utf_end() == 7,
          "page two offsets");
  require(events.at(2).page().text_offsets(0).utf_start() == 8 &&
              events.at(2).page().text_offsets(0).utf_end() == 13,
          "page three offsets");
  require(events.back().has_complete(), "terminal metadata event");
  const auto& complete = events.back().complete();
  require(complete.has_confidence(), "the stream reports the CV pages' confidence");
  require(complete.confidence().pages_size() == 3, "the stream's report has one entry per page");
  for (int page_no = 1; page_no <= 3; ++page_no) {
    require(complete.confidence().pages().contains(page_no) &&
                std::abs(complete.confidence().pages().at(page_no).ocr_score() - 0.95) < 1e-6,
            "streamed page entries are keyed by the emitted page number");
  }
}

void verify_data_after_complete_is_rejected(TestServer* server) {
  auto client = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  require(stream->Write(chunk(true)), "client could not write complete chunk");
  stream->Write(chunk(false));
  stream->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent ignored;
  while (stream->Read(&ignored)) {
  }
  const grpc::Status status = stream->Finish();
  require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "data after complete should be INVALID_ARGUMENT");
}

void verify_deadline_cancels_scheduler_work() {
  TestServer server(200ms);
  auto client = server.stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 100ms);
  auto stream = client->StreamProcessDocument(&context);
  require(stream->Write(chunk(true)), "deadline client could not write source chunk");
  stream->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent ignored;
  while (stream->Read(&ignored)) {
  }
  const grpc::Status status = stream->Finish();
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED ||
              status.error_code() == grpc::StatusCode::CANCELLED,
          "deadline should cancel the stream");
  for (int attempt = 0; attempt < 100 && server.metrics().pages_cancelled == 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(server.metrics().pages_cancelled > 0, "deadline did not cancel queued page work");
}

pipestream::parse::v1::ConvertSourceRequest unary_request() {
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("image.png");
  source->set_base64_string("bWVtb3J5");
  request.mutable_request()->mutable_options()->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_TEXT);
  return request;
}

void verify_unary_uses_scheduler_and_shared_assembly(TestServer* server) {
  auto client = server->unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, unary_request(), &response);
  require(status.ok(), "unary conversion failed: " + status.error_message());

  const auto& result = response.response().document();
  require(response.response().status() == pipestream::parse::v1::CONVERSION_STATUS_SUCCESS,
          "unary conversion status");
  require(result.doc().schema_name() == "docling_document_v2" &&
              result.doc().version() == "1.10.0",
          "the merged document carries the fleet-wide schema identity");
  require(result.doc().pages_size() == 3 && result.doc().texts_size() == 3,
          "unary page and text counts");
  require(result.doc().texts(0).text().base().self_ref() == "#/texts/0" &&
              result.doc().texts(2).text().base().self_ref() == "#/texts/2",
          "unary stable references");
  require(result.exports().text() == "one\ntwo\nthree", "unary text export");
  require(response.response().timings().count("total") == 1,
          "unary timings carry the wall-clock total");
  require(response.response().profiling().count("total") == 1,
          "unary profiling carries the matching ProfilingItem");
  const auto& profile = response.response().profiling().at("total");
  require(profile.scope() == pipestream::parse::v1::PROFILING_SCOPE_DOCUMENT,
          "profiling total is document-scoped");
  require(profile.count() == 1 && profile.times_size() == 1,
          "profiling total has one sample");
  require(profile.times(0) == response.response().timings().at("total"),
          "profiling sample matches the timings total");
}

// One StreamDocument call, read to the end.
struct EnvelopeRun {
  std::vector<pipestream::parse::v1::StreamDocumentResponse> envelopes;
  grpc::Status status;
};

EnvelopeRun run_stream_document(pipestream::parse::v1::ParseStreamingService::Stub* client,
                                const pipestream::parse::v1::StreamDocumentRequest& request,
                                std::chrono::milliseconds deadline = 20s) {
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + deadline);
  auto reader = client->StreamDocument(&context, request);
  EnvelopeRun run;
  pipestream::parse::v1::StreamDocumentResponse envelope;
  while (reader->Read(&envelope)) run.envelopes.push_back(envelope);
  run.status = reader->Finish();
  return run;
}

pipestream::parse::v1::StreamDocumentRequest stream_document_request(
    const pipestream::parse::v1::ConvertSourceRequest& convert) {
  pipestream::parse::v1::StreamDocumentRequest request;
  *request.mutable_request() = convert.request();
  return request;
}

// Every envelope echoes the request_id (or carries none when the request
// set none) and the sequence counts 1, 2, 3, ... with no gap.
void require_envelope_order(const EnvelopeRun& run, const std::optional<std::string>& request_id,
                            const std::string& label) {
  uint64_t expected = 0;
  for (const auto& envelope : run.envelopes) {
    ++expected;
    require(envelope.sequence_number() == expected,
            label + ": sequence_number " + std::to_string(envelope.sequence_number()) +
                " where " + std::to_string(expected) + " was due");
    require(envelope.has_request_id() == request_id.has_value() &&
                (!request_id.has_value() || envelope.request_id() == *request_id),
            label + ": every envelope echoes the request_id");
    require(envelope.timestamp_ms() > 0, label + ": every envelope carries its emit time");
  }
}

bool is_status(const pipestream::parse::v1::StreamDocumentResponse& envelope,
               pipestream::parse::v1::StreamStatus::Phase phase) {
  return envelope.has_status() && envelope.status().phase() == phase;
}

// StreamDocument over inline sources: the envelopes run QUEUED, STARTED,
// then per source PROCESSING and either EXPORTING, the final_document, its
// source_outputs and a source_result, or an error with a failed
// source_result, and close with COMPLETED. The final_document and the
// exports are the ones the unary ConvertSource returns for the same bytes
// and options, and a failed source does not stop the next one.
void verify_stream_document_inline_sources(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  auto client = server->stub();
  const auto convert = unary_request();
  grpc::ClientContext unary_context;
  unary_context.set_deadline(std::chrono::system_clock::now() + 10s);
  parsev1::ConvertSourceResponse unary;
  require(server->unary_stub()->ConvertSource(&unary_context, convert, &unary).ok(),
          "the unary conversion the stream is compared with");

  auto request = stream_document_request(convert);
  request.set_request_id("req-377");
  auto* broken = request.mutable_request()->add_sources()->mutable_file();
  broken->set_filename("broken.png");
  broken->set_base64_string("%%%%");
  *request.mutable_request()->add_sources() = convert.request().sources(0);

  const EnvelopeRun run = run_stream_document(client.get(), request);
  require(run.status.ok(), "StreamDocument finishes OK: " + run.status.error_message());
  require_envelope_order(run, "req-377", "inline sources");
  const auto& envelopes = run.envelopes;
  require(envelopes.size() == 16,
          "QUEUED, STARTED, five envelopes for each converted source and three for the "
          "failed one, COMPLETED; got " +
              std::to_string(envelopes.size()));
  require(is_status(envelopes[0], parsev1::StreamStatus::PHASE_QUEUED) &&
              !envelopes[0].has_source_index() && envelopes[0].status().num_docs() == 3,
          "the stream opens QUEUED with the source count");
  require(is_status(envelopes[1], parsev1::StreamStatus::PHASE_STARTED), "then STARTED");
  // Where each source's envelopes start: the failed one in the middle
  // sends no EXPORTING and no source_outputs.
  const size_t first[] = {2, 7, 10};
  for (uint32_t index = 0; index < 3; ++index) {
    const bool converted = index != 1;
    const auto& processing = envelopes[first[index]];
    const auto& outcome = envelopes[first[index] + (converted ? 2 : 1)];
    const auto& result = envelopes[first[index] + (converted ? 4 : 2)];
    const std::string label = "sources[" + std::to_string(index) + "]";
    require(is_status(processing, parsev1::StreamStatus::PHASE_PROCESSING) &&
                processing.source_index() == index &&
                processing.status().num_processed() == index,
            label + " opens with PROCESSING");
    require(outcome.has_source_index() && outcome.source_index() == index &&
                result.has_source_result() && result.source_index() == index &&
                result.source_result().source_index() == index,
            label + "'s envelopes are scoped to it");
    if (index == 1) {
      require(outcome.has_error() && !outcome.error().terminal() &&
                  outcome.error().code() == parsev1::STREAM_ERROR_CODE_INVALID_ARGUMENT &&
                  outcome.error().has_failure() &&
                  outcome.error().failure().category() == parsev1::FAILURE_CATEGORY_POLICY &&
                  !outcome.error().failure().retryable(),
              "an undecodable source fails with a typed, classified error");
      require(!result.source_result().success() && result.source_result().has_error_message() &&
                  result.source_result().filename() == "broken.png",
              "its source_result reports the failure");
      require(result.source_result().status() == parsev1::CONVERSION_STATUS_FAILURE &&
                  result.source_result().collector_failures_size() == 0,
              "and types it: status FAILURE, no Document a collector is missing from");
      continue;
    }
    const auto& exporting = envelopes[first[index] + 1];
    const auto& outputs = envelopes[first[index] + 3];
    require(is_status(exporting, parsev1::StreamStatus::PHASE_EXPORTING) &&
                exporting.source_index() == index,
            label + " reports EXPORTING before its results");
    require(outcome.has_final_document(), label + " streams its final_document");
    require(same_message(outcome.final_document(), unary.response().document().doc()),
            label + "'s final_document is the unary ConvertSource Document");
    require(outputs.has_source_outputs() && outputs.source_index() == index &&
                outputs.source_outputs().exports().text() == "one\ntwo\nthree" &&
                same_message(outputs.source_outputs().exports(),
                             unary.response().document().exports()),
            label + "'s source_outputs carries the unary exports");
    require(result.source_result().success() && result.source_result().filename() == "image.png" &&
                !result.source_result().has_error_message(),
            label + "'s source_result reports success");
    require(result.source_result().status() == parsev1::CONVERSION_STATUS_SUCCESS &&
                result.source_result().collector_failures_size() == 0,
            label + "'s source_result is a full conversion: status SUCCESS, no failed collector");
  }
  const auto& closing = envelopes.back();
  require(is_status(closing, parsev1::StreamStatus::PHASE_COMPLETED) &&
              closing.status().num_processed() == 3 && closing.status().num_succeeded() == 2 &&
              closing.status().num_failed() == 1 && closing.status().progress_percentage() == 1.0F,
          "the stream closes COMPLETED with the counts");

  // No source converted: the stream still runs every source and closes
  // FAILED, OK on the wire; the envelopes carry the failure.
  parsev1::StreamDocumentRequest failing;
  *failing.mutable_request()->add_sources()->mutable_file() = *broken;
  const EnvelopeRun failed = run_stream_document(client.get(), failing);
  require(failed.status.ok(), "a stream whose every source failed still finishes OK");
  require_envelope_order(failed, std::nullopt, "failing source");
  require(failed.envelopes.size() == 6 && failed.envelopes[3].has_error() &&
              is_status(failed.envelopes.back(), parsev1::StreamStatus::PHASE_FAILED) &&
              failed.envelopes.back().status().num_failed() == 1,
          "and closes FAILED");
}

// A source one collector failed on while another converted it is a partial
// conversion, and its source_result says so in typed fields: success stays
// true (a Document was produced), status is PARTIAL_SUCCESS as the unary
// ConvertSource reports it for the same request, and collector_failures
// names the leg with the category the unary ErrorItem carries. The joined
// error_message stays for readers that predate them.
void verify_stream_document_types_a_partial_conversion(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  // The email collector is not configured here, so it fails beside CV.
  auto convert = unary_request();
  convert.mutable_request()->mutable_options()->add_collectors(parsev1::COLLECTOR_GRPARSE_CV);
  convert.mutable_request()->mutable_options()->add_collectors(parsev1::COLLECTOR_EMAIL);
  grpc::ClientContext unary_context;
  unary_context.set_deadline(std::chrono::system_clock::now() + 10s);
  parsev1::ConvertSourceResponse unary;
  require(server->unary_stub()->ConvertSource(&unary_context, convert, &unary).ok(),
          "the unary conversion the stream is compared with");
  require(unary.response().status() == parsev1::CONVERSION_STATUS_PARTIAL_SUCCESS &&
              unary.response().errors_size() == 1 &&
              unary.response().errors(0).module_name() == "collector:email" &&
              unary.response().errors(0).category() == parsev1::FAILURE_CATEGORY_BACKEND_FAILURE,
          "the unary surface reports the failed email leg as a partial success");

  auto client = server->stub();
  const EnvelopeRun run = run_stream_document(client.get(), stream_document_request(convert));
  require(run.status.ok(), "a partial conversion still streams: " + run.status.error_message());
  const parsev1::StreamSourceResult* result = nullptr;
  bool document_sent = false;
  for (const auto& envelope : run.envelopes) {
    if (envelope.has_final_document()) document_sent = true;
    if (envelope.has_source_result()) result = &envelope.source_result();
  }
  require(document_sent && result != nullptr,
          "the surviving collector's Document and the source_result arrive");
  require(result->success(), "success says a Document was produced");
  require_equal(std::string(parsev1::ConversionStatus_Name(result->status())),
                std::string("CONVERSION_STATUS_PARTIAL_SUCCESS"),
                "the source_result's status tells the partial conversion from a full one");
  require_equal(result->collector_failures_size(), 1, "one typed failure for the one failed leg");
  const auto& failure = result->collector_failures(0);
  require(failure.collector() == parsev1::COLLECTOR_EMAIL,
          "the failure names its collector as an enum, not inside a string");
  require(failure.category() == unary.response().errors(0).category(),
          "with the category the unary ErrorItem carries: " +
              parsev1::FailureCategory_Name(failure.category()));
  require_equal(failure.error(), unary.response().errors(0).error_message(),
                "and the collector's own error text");
  require(result->has_error_message() &&
              result->error_message() == "collector:email: " + failure.error(),
          "error_message keeps its line for older readers: " + result->error_message());
  const auto& closing = run.envelopes.back();
  require(is_status(closing, parsev1::StreamStatus::PHASE_COMPLETED) &&
              closing.status().num_partially_succeeded() == 1 &&
              closing.status().num_succeeded() == 0 && closing.status().num_failed() == 0,
          "the closing counts place the source under partially succeeded");
}

// What the stream refuses as a whole is refused before any envelope, with
// the status the unary surface would give.
void verify_stream_document_refuses_requests(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  auto client = server->stub();
  const EnvelopeRun empty = run_stream_document(client.get(), {});
  require(empty.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              empty.envelopes.empty(),
          "a request without a source is refused without an envelope");

  auto targeted = stream_document_request(unary_request());
  targeted.mutable_request()->mutable_target()->mutable_zip();
  const EnvelopeRun target = run_stream_document(client.get(), targeted);
  require(target.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              target.status.error_message().contains("target") && target.envelopes.empty(),
          "a delivery target is refused: " + target.status.error_message());
  // The refusal is typed: a program reads which request field the stream
  // cannot serve without parsing the message.
  google::rpc::Status rich;
  parsev1::OptionRejection rejection;
  require(rich.ParseFromString(target.status.error_details()) && rich.details_size() == 1 &&
              rich.details(0).UnpackTo(&rejection),
          "the target refusal carries an OptionRejection");
  require(rejection.option_path() == "target" &&
              rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED &&
              rejection.rejected_value_raw() == "zip",
          "the OptionRejection names the target and its kind; got " +
              rejection.ShortDebugString());

  auto unsupported = stream_document_request(unary_request());
  unsupported.mutable_request()->mutable_options()->set_ocr_engine(
      parsev1::OCR_ENGINE_EASYOCR);
  grpc::ClientContext unary_context;
  parsev1::ConvertSourceRequest unary;
  *unary.mutable_request() = unsupported.request();
  parsev1::ConvertSourceResponse ignored;
  const grpc::Status unary_status =
      server->unary_stub()->ConvertSource(&unary_context, unary, &ignored);
  const EnvelopeRun options = run_stream_document(client.get(), unsupported);
  require(!options.status.ok() && options.status.error_code() == unary_status.error_code() &&
              options.envelopes.empty(),
          "invalid options are refused as ConvertSource refuses them: " +
              options.status.error_message());
}

// A client that cancels mid-stream ends the call CANCELLED, and the page
// work still queued for it is cancelled rather than run.
void verify_stream_document_cancels_with_the_client() {
  TestServer server(200ms);
  auto client = server.stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto reader = client->StreamDocument(&context, stream_document_request(unary_request()));
  pipestream::parse::v1::StreamDocumentResponse envelope;
  bool processing = false;
  while (!processing && reader->Read(&envelope)) {
    processing = is_status(envelope, pipestream::parse::v1::StreamStatus::PHASE_PROCESSING);
  }
  require(processing, "the stream reaches its first source");
  context.TryCancel();
  bool final_document = false;
  while (reader->Read(&envelope)) final_document = final_document || envelope.has_final_document();
  require(reader->Finish().error_code() == grpc::StatusCode::CANCELLED,
          "a cancelled StreamDocument ends CANCELLED");
  require(!final_document, "no final_document follows the cancel");
  for (int attempt = 0; attempt < 100 && server.metrics().pages_cancelled == 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(server.metrics().pages_cancelled > 0, "the cancel reached the queued page work");
}

void verify_unsupported_options_are_rejected(TestServer* server) {
  auto client = server->unary_stub();
  auto request = unary_request();
  request.mutable_request()->mutable_options()->set_ocr_engine(
      pipestream::parse::v1::OCR_ENGINE_EASYOCR);
  grpc::ClientContext context;
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "unsupported conversion options must be rejected");
  require(status.error_message().contains("ocr_engine") &&
              status.error_message().contains("OCR_ENGINE_EASYOCR"),
          "the rejection must name the unimplemented engine: " + status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->set_ocr_engine(
      pipestream::parse::v1::OCR_ENGINE_TESSERACT_CLI);
  grpc::ClientContext tesseract_cli_context;
  pipestream::parse::v1::ConvertSourceResponse tesseract_cli_response;
  const grpc::Status tesseract_cli_status =
      client->ConvertSource(&tesseract_cli_context, request, &tesseract_cli_response);
  require(tesseract_cli_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "OCR_ENGINE_TESSERACT_CLI must be rejected until hosted");
  require(tesseract_cli_status.error_message().contains("OCR_ENGINE_TESSERACT_CLI"),
          "the rejection must name OCR_ENGINE_TESSERACT_CLI: " +
              tesseract_cli_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->clear_to_formats();
  request.mutable_request()->mutable_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_UNSPECIFIED);
  grpc::ClientContext unspecified_context;
  pipestream::parse::v1::ConvertSourceResponse unspecified_response;
  const grpc::Status unspecified_status =
      client->ConvertSource(&unspecified_context, request, &unspecified_response);
  require(unspecified_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "an unrenderable output format must be rejected");
  require(unspecified_status.error_message().contains("OUTPUT_FORMAT_UNSPECIFIED"),
          "the rejection must name the unrenderable format: " +
              unspecified_status.error_message());
}

void verify_a_calendar_input_is_not_implemented(TestServer* server) {
  auto client = server->unary_stub();
  auto request = unary_request();
  request.mutable_request()->mutable_sources(0)->mutable_file()->set_filename("invite.ics");
  grpc::ClientContext context;
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              status.error_message().contains("INPUT_FORMAT_CALENDAR"),
          "a detected calendar input is refused: " + status.error_message());

  // unary_request names image.png but its bytes are the text "memory", so
  // the sniffed type is text/plain and the detected InputFormat is MD.
  request = unary_request();
  request.mutable_request()->mutable_options()->add_from_formats(
      pipestream::parse::v1::INPUT_FORMAT_IMAGE);
  request.mutable_request()->mutable_options()->add_from_formats(
      pipestream::parse::v1::INPUT_FORMAT_CALENDAR);
  grpc::ClientContext image_only;
  pipestream::parse::v1::ConvertSourceResponse image_only_response;
  const grpc::Status image_only_status =
      client->ConvertSource(&image_only, request, &image_only_response);
  require(image_only_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              image_only_status.error_message().contains("INPUT_FORMAT_MD"),
          "CALENDAR beside IMAGE does not allow the detected markdown bytes: " +
              image_only_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->add_from_formats(
      pipestream::parse::v1::INPUT_FORMAT_MD);
  request.mutable_request()->mutable_options()->add_from_formats(
      pipestream::parse::v1::INPUT_FORMAT_CALENDAR);
  grpc::ClientContext allowed;
  pipestream::parse::v1::ConvertSourceResponse allowed_response;
  const grpc::Status allowed_status =
      client->ConvertSource(&allowed, request, &allowed_response);
  require(allowed_status.ok(),
          "from_formats may name CALENDAR beside the detected format: " +
              allowed_status.error_message());
}

// The docling-serve parity options: the export and heading tunings are
// accepted, a STANDARD pipeline is the default path, and the response carries
// the CV leg's confidence report. Pipelines gRParse has no models for are
// rejected by name; NATIVE on raster input, which has no text layer to take
// as it is, is a precondition failure rather than a modelled document under
// a model-free label; and disagreeing heading switches are rejected.
// A request-named model endpoint is a peer calling an address the caller
// chose, so it is refused until the operator opts in; the refusal names
// the variable that would allow it.
void verify_remote_services_are_opt_in() {
  TestServer server;
  auto client = server.unary_stub();
  const auto refused = [&client](const pipestream::parse::v1::ConvertSourceRequest& request,
                                 const std::string& field) {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
                status.error_message().contains(field) &&
                status.error_message().contains("GRPARSE_ENABLE_REMOTE_SERVICES"),
            field + " must be refused while remote services are off: " +
                status.error_message());
  };
  auto request = unary_request();
  request.mutable_request()->mutable_options()->mutable_picture_description_api()->set_url(
      "http://169.254.169.254/latest/meta-data");
  refused(request, "picture_description_api.url");
  request = unary_request();
  request.mutable_request()->mutable_options()->mutable_vlm_pipeline_model_api()->set_url(
      "http://internal.example:8080/v1");
  refused(request, "vlm_pipeline_model_api.url");
}

void verify_parity_options_and_confidence(TestServer* server) {
  auto client = server->unary_stub();
  auto request = unary_request();
  auto* options = request.mutable_request()->mutable_options();
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_MARKDOWN);
  options->set_pipeline(pipestream::parse::v1::PROCESSING_PIPELINE_STANDARD);
  options->set_include_page_images(false);
  options->set_md_page_break_placeholder("<!-- page -->");
  options->set_md_compact_tables(true);
  options->set_do_pdf_heading_hierarchy(true);
  options->mutable_pdf_heading_hierarchy_options()->set_max_level(3);
  options->set_ocr_engine(pipestream::parse::v1::OCR_ENGINE_RAPIDOCR);
  // This server's scheduler runs no layout, table-structure or figure
  // model, so the two pass switches are populated with the value it can
  // honour. true is turned down here, and accepted where the passes run:
  // verify_an_explicit_request_for_a_disabled_pass_is_rejected and
  // verify_a_disabled_model_pass_is_warned_once_per_document.
  options->set_do_table_structure(false);
  options->set_table_mode(pipestream::parse::v1::TABLE_FORMER_MODE_ACCURATE);
  options->set_do_picture_classification(false);
  options->add_ocr_lang("en");
  options->set_pdf_backend(pipestream::parse::v1::PDF_BACKEND_DOCLING_PARSE);
  options->set_table_cell_matching(true);
  options->set_abort_on_error(false);
  options->set_do_chart_extraction(false);
  options->set_do_picture_description(false);
  options->set_do_code_enrichment(false);
  options->set_do_formula_enrichment(false);
  options->mutable_picture_description_api()->set_url("http://vlm.test:8085");
  options->mutable_picture_description_api()->set_concurrency(2);
  options->mutable_picture_description_api()->set_timeout(3.0);
  options->set_vlm_pipeline_model(pipestream::parse::v1::VLM_MODEL_TYPE_GRANITEDOCLING);
  options->set_ocr_preset("rapidocr");
  // empty ScalarValue map is a no-op; presence of keys is accepted below
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.ok(), "the parity options must be accepted: " + status.error_message());
  const auto& converted = response.response();
  const auto& document = converted.document();
  require(document.doc().pages_size() == 3, "the options do not change the parse itself");
  require(converted.has_confidence(), "a CV conversion reports its confidence");
  const auto& confidence = converted.confidence();
  require(confidence.has_ocr_score() && std::abs(confidence.ocr_score() - 0.95) < 1e-6,
          "the OCR axis is the mean of the recognizer's line scores");
  require(!confidence.has_layout_score() && !confidence.has_table_score(),
          "axes no model measured stay unset rather than reading as zero");
  require(confidence.has_mean_score() && confidence.has_low_score(),
          "the document-level scores are stated");
  require(confidence.mean_grade() == pipestream::parse::v1::QUALITY_GRADE_EXCELLENT &&
              confidence.low_grade() == pipestream::parse::v1::QUALITY_GRADE_EXCELLENT,
          "0.95 grades as excellent on both aggregates");
  require(confidence.pages_size() == 3, "one ConfidenceScores.pages entry per page");
  for (int page_no = 1; page_no <= 3; ++page_no) {
    require(confidence.pages().contains(page_no), "pages are keyed by 1-based page number");
    const auto& page = confidence.pages().at(page_no);
    require(page.has_ocr_score() && std::abs(page.ocr_score() - 0.95) < 1e-6,
            "each page carries its own OCR axis");
    require(!page.has_layout_score() && !page.has_table_score(), "unmeasured page axes stay unset");
    require(page.mean_grade() == pipestream::parse::v1::QUALITY_GRADE_EXCELLENT &&
                page.low_grade() == pipestream::parse::v1::QUALITY_GRADE_EXCELLENT,
            "each page is graded");
    require(page.pages_size() == 0, "page entries are flat");
  }
  require(document.exports().has_md(), "markdown was requested");

  request = unary_request();
  (*request.mutable_request()->mutable_options()->mutable_ocr_custom_config())["lang"]
      .set_string_value("en");
  grpc::ClientContext lang_custom;
  pipestream::parse::v1::ConvertSourceResponse lang_response;
  const grpc::Status lang_status =
      client->ConvertSource(&lang_custom, request, &lang_response);
  require(lang_status.ok(), "an ocr_custom_config.lang the models read must be accepted: " +
                                lang_status.error_message());

  // No OCR engine reads the rest of the map: any other key is turned down by
  // name rather than ignored.
  request = unary_request();
  (*request.mutable_request()->mutable_options()->mutable_ocr_custom_config())["bitmap_area_threshold"]
      .set_double_value(0.05);
  grpc::ClientContext scalar_maps;
  pipestream::parse::v1::ConvertSourceResponse scalar_response;
  const grpc::Status scalar_status =
      client->ConvertSource(&scalar_maps, request, &scalar_response);
  require(scalar_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              scalar_status.error_message().contains("ocr_custom_config.bitmap_area_threshold"),
          "an unread ocr_custom_config key must be rejected by name: " +
              scalar_status.error_message());

  // The maps no leg reads are turned down by name rather than ignored.
  for (const char* unread : {"table_structure_custom_config", "layout_custom_config"}) {
    request = unary_request();
    auto* unread_options = request.mutable_request()->mutable_options();
    auto& map = std::string(unread) == "layout_custom_config"
                    ? *unread_options->mutable_layout_custom_config()
                    : *unread_options->mutable_table_structure_custom_config();
    map["mode"].set_string_value("accurate");
    grpc::ClientContext unread_context;
    pipestream::parse::v1::ConvertSourceResponse unread_response;
    const grpc::Status unread_status =
        client->ConvertSource(&unread_context, request, &unread_response);
    require(unread_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                unread_status.error_message().contains(unread),
            std::string(unread) + " must be rejected by name: " + unread_status.error_message());
  }

  request = unary_request();
  auto* vlm_custom =
      request.mutable_request()->mutable_options()->mutable_vlm_pipeline_custom_config();
  vlm_custom->mutable_engine_options()->set_engine_type(
      pipestream::parse::v1::VLM_ENGINE_TYPE_TRANSFORMERS);
  vlm_custom->mutable_model_spec()->set_name("granite");
  vlm_custom->mutable_model_spec()->set_default_repo_id("ibm-granite/granite-vision");
  grpc::ClientContext typed_vlm;
  pipestream::parse::v1::ConvertSourceResponse typed_vlm_response;
  const grpc::Status typed_vlm_status =
      client->ConvertSource(&typed_vlm, request, &typed_vlm_response);
  require(typed_vlm_status.ok(),
          "typed vlm_pipeline_custom_config must be accepted: " +
              typed_vlm_status.error_message());

  request = unary_request();
  auto* local = request.mutable_request()->mutable_options()->mutable_picture_description_local();
  local->set_repo_id("ibm-granite/granite-vision");
  local->add_classification_allow(pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_PHOTOGRAPH);
  local->set_classification_min_confidence(0.5);
  grpc::ClientContext class_filter;
  pipestream::parse::v1::ConvertSourceResponse class_response;
  const grpc::Status class_status =
      client->ConvertSource(&class_filter, request, &class_response);
  require(class_status.ok(),
          "picture_description_local class filters must be accepted: " +
              class_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->set_vlm_pipeline_model(
      pipestream::parse::v1::VLM_MODEL_TYPE_GRANITEDOCLING);
  request.mutable_request()->mutable_options()->set_vlm_pipeline_preset("vlm-default");
  grpc::ClientContext both_vlm;
  pipestream::parse::v1::ConvertSourceResponse both_vlm_response;
  const grpc::Status both_vlm_status =
      client->ConvertSource(&both_vlm, request, &both_vlm_response);
  require(both_vlm_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              both_vlm_status.error_message().contains("mutually exclusive"),
          "VLM selection fields must not both be set: " + both_vlm_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->mutable_picture_description_local()->set_repo_id(
      "ibm-granite/granite-vision");
  request.mutable_request()->mutable_options()->mutable_picture_description_api()->set_url(
      "http://vlm.test:8085");
  grpc::ClientContext both_engines;
  pipestream::parse::v1::ConvertSourceResponse both_response;
  const grpc::Status both_status =
      client->ConvertSource(&both_engines, request, &both_response);
  require(both_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              both_status.error_message().contains("mutually exclusive"),
          "local and api picture description engines must not both be set: " +
              both_status.error_message());

  // The enrich dial forwards the api's headers, typed params and prompt, so
  // a keyed API is accepted; an untyped param is still refused by name.
  request = unary_request();
  auto* api_opts =
      request.mutable_request()->mutable_options()->mutable_picture_description_api();
  api_opts->set_url("http://vlm.test:8085");
  api_opts->set_prompt("describe");
  (*api_opts->mutable_headers())["Authorization"] = "secret";
  (*api_opts->mutable_params())["model"].set_string_value("granite-vision");
  grpc::ClientContext keyed_context;
  pipestream::parse::v1::ConvertSourceResponse keyed_response;
  const grpc::Status keyed_status =
      client->ConvertSource(&keyed_context, request, &keyed_response);
  require(keyed_status.ok(), "picture_description_api headers, params and prompt must be "
                             "accepted: " + keyed_status.error_message());
  request = unary_request();
  api_opts = request.mutable_request()->mutable_options()->mutable_picture_description_api();
  api_opts->set_url("http://vlm.test:8085");
  (*api_opts->mutable_params())["frequency_penalty"].set_double_value(0.5);
  grpc::ClientContext params_context;
  pipestream::parse::v1::ConvertSourceResponse params_response;
  const grpc::Status params_status =
      client->ConvertSource(&params_context, request, &params_response);
  require(params_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              params_status.error_message().contains(
                  "picture_description_api.params.frequency_penalty"),
          "an untyped picture_description_api param must be rejected by name: " +
              params_status.error_message());

  request = unary_request();
  auto* local_opts =
      request.mutable_request()->mutable_options()->mutable_picture_description_local();
  local_opts->set_repo_id("ibm-granite/granite-vision");
  local_opts->set_prompt("describe");
  (*local_opts->mutable_generation_config())["max_new_tokens"].set_int_value(64);
  grpc::ClientContext gen_context;
  pipestream::parse::v1::ConvertSourceResponse gen_response;
  const grpc::Status gen_status = client->ConvertSource(&gen_context, request, &gen_response);
  require(gen_status.ok(),
          "picture_description_local generation_config must be accepted: " +
              gen_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->set_pipeline(
      pipestream::parse::v1::PROCESSING_PIPELINE_VLM);
  grpc::ClientContext vlm_context;
  pipestream::parse::v1::ConvertSourceResponse vlm_response;
  const grpc::Status vlm_status = client->ConvertSource(&vlm_context, request, &vlm_response);
  require(vlm_status.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
              vlm_status.error_message().contains("GRPARSE_VLM_CONVERT_TARGET"),
          "VLM without a convert peer is rejected by name: " + vlm_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->add_collectors(
      pipestream::parse::v1::COLLECTOR_VLM);
  grpc::ClientContext vlm_collector_context;
  pipestream::parse::v1::ConvertSourceResponse vlm_collector_response;
  const grpc::Status vlm_collector_status =
      client->ConvertSource(&vlm_collector_context, request, &vlm_collector_response);
  require(vlm_collector_status.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
              vlm_collector_status.error_message().contains("GRPARSE_VLM_CONVERT_TARGET"),
          "COLLECTOR_VLM without a convert peer is rejected by name: " +
              vlm_collector_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->add_collectors(
      pipestream::parse::v1::COLLECTOR_VLM);
  request.mutable_request()->mutable_options()->add_collectors(
      pipestream::parse::v1::COLLECTOR_PDF);
  grpc::ClientContext mixed_vlm;
  pipestream::parse::v1::ConvertSourceResponse mixed_vlm_response;
  const grpc::Status mixed_vlm_status =
      client->ConvertSource(&mixed_vlm, request, &mixed_vlm_response);
  require(mixed_vlm_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              mixed_vlm_status.error_message().contains("COLLECTOR_VLM"),
          "COLLECTOR_VLM mixed with other collectors is rejected: " +
              mixed_vlm_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->clear_to_formats();
  request.mutable_request()->mutable_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_CHUNKS);
  request.mutable_request()->mutable_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_TEXT);
  request.mutable_request()->mutable_options()->mutable_hierarchical_chunking()->set_include_raw_text(
      true);
  grpc::ClientContext chunks_context;
  pipestream::parse::v1::ConvertSourceResponse chunks_response;
  const grpc::Status chunks_status =
      client->ConvertSource(&chunks_context, request, &chunks_response);
  require(chunks_status.ok(),
          "OUTPUT_FORMAT_CHUNKS with hierarchical_chunking must succeed: " +
              chunks_status.error_message());
  require(chunks_response.response().chunks_size() > 0,
          "ConvertSource must populate chunks when OUTPUT_FORMAT_CHUNKS is set");
  const auto& offsets = chunks_response.response().text_offsets();
  require(!offsets.empty() &&
              offsets.size() == chunks_response.response().document().doc().texts_size(),
          "ConvertSource returns one offset row per text item");
  // The rows index the real plain-text export, not a copy of its rules:
  // each one slices its own item's text out of exports.text.
  const auto& exported_document = chunks_response.response().document();
  const auto exported = grparse::chunking::decode_utf8(exported_document.exports().text());
  std::uint64_t previous_end = 0;
  for (const auto& row : offsets) {
    require(row.utf_start() >= previous_end && row.utf_end() >= row.utf_start(),
            "offset rows run in stream order");
    const int index = std::stoi(row.self_ref().substr(std::string_view("#/texts/").size()));
    const auto* base = grparse::render::text_base(exported_document.doc().texts(index));
    require(base != nullptr && row.utf_end() <= exported.size() &&
                grparse::chunking::encode_utf8(exported.data() + row.utf_start(),
                                               exported.data() + row.utf_end()) ==
                    base->text(),
            "each offset row slices its item's text out of exports.text");
    require(row.source() == pipestream::parse::v1::TEXT_SOURCE_OCR,
            "the CV path's rows keep how their text was read");
    previous_end = row.utf_end();
  }

  request = unary_request();
  request.mutable_request()->mutable_options()->clear_to_formats();
  request.mutable_request()->mutable_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_DCLX);
  grpc::ClientContext dclx_context;
  pipestream::parse::v1::ConvertSourceResponse dclx_response;
  const grpc::Status dclx_status =
      client->ConvertSource(&dclx_context, request, &dclx_response);
  require(dclx_status.ok(),
          "OUTPUT_FORMAT_DCLX must succeed: " + dclx_status.error_message());
  require(dclx_response.response().document().has_exports() &&
              dclx_response.response().document().exports().has_dclx(),
          "ConvertSource must populate exports.dclx when OUTPUT_FORMAT_DCLX is set");
  {
    const auto& archive = dclx_response.response().document().exports().dclx();
    require(archive.size() >= 4 && archive[0] == 'P' && archive[1] == 'K',
            "exports.dclx must be a ZIP archive");
  }

  request = unary_request();
  request.mutable_request()->mutable_options()->set_chunking_preset("hierarchical");
  grpc::ClientContext preset_without_chunks;
  pipestream::parse::v1::ConvertSourceResponse preset_response;
  const grpc::Status preset_status =
      client->ConvertSource(&preset_without_chunks, request, &preset_response);
  require(preset_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              preset_status.error_message().contains("OUTPUT_FORMAT_CHUNKS"),
          "chunking_preset without CHUNKS format is rejected: " +
              preset_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->set_pipeline(
      pipestream::parse::v1::PROCESSING_PIPELINE_NATIVE);
  grpc::ClientContext native_context;
  pipestream::parse::v1::ConvertSourceResponse native_response;
  const grpc::Status native_status =
      client->ConvertSource(&native_context, request, &native_response);
  require(native_status.error_code() == grpc::StatusCode::FAILED_PRECONDITION,
          "NATIVE on raster input cannot be honoured: " + native_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->set_do_pdf_heading_hierarchy(false);
  request.mutable_request()
      ->mutable_options()
      ->mutable_pdf_heading_hierarchy_options()
      ->set_enabled(true);
  grpc::ClientContext heading_context;
  pipestream::parse::v1::ConvertSourceResponse heading_response;
  const grpc::Status heading_status =
      client->ConvertSource(&heading_context, request, &heading_response);
  require(heading_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              heading_status.error_message().contains("disagree"),
          "contradictory heading switches are rejected: " + heading_status.error_message());
}

// The recognition options are accepted, validated by name, and steer the CV
// leg: do_ocr false yields no text from pages without an embedded layer, and
// render_scale resolves to the DPI the source factory sees.
void verify_recognition_options_steer_the_cv_leg(TestServer* server) {
  auto client = server->unary_stub();

  // do_ocr true and force_ocr true are the recognizing modes; on a source
  // with no embedded layer both convert every page through the recognizer.
  for (const bool force : {false, true}) {
    auto request = unary_request();
    if (force) {
      request.mutable_request()->mutable_options()->set_force_ocr(true);
    } else {
      request.mutable_request()->mutable_options()->set_do_ocr(true);
    }
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.ok(), "a recognizing mode must be accepted: " + status.error_message());
    require(response.response().document().exports().text() == "one\ntwo\nthree",
            "a recognizing mode must deliver recognized text");
  }

  // do_ocr false reads only the embedded layer; these pages have none, so
  // the parse succeeds with pages and no text.
  {
    const int calls_before = server->recognizer_calls();
    auto request = unary_request();
    request.mutable_request()->mutable_options()->set_do_ocr(false);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.ok(), "do_ocr false must be accepted: " + status.error_message());
    require(server->recognizer_calls() == calls_before,
            "do_ocr false must not invoke the recognizer");
    const auto& document = response.response().document().doc();
    require(document.pages_size() == 3 && document.texts_size() == 0,
            "pages without an embedded layer must yield no text under do_ocr false");
    require(response.response().document().exports().text().empty(),
            "the do_ocr false text export must be empty");
  }

  // render_scale is multiples of 72 DPI; 2.0 reaches the source factory as
  // 144, unset keeps the 200 DPI default.
  {
    auto request = unary_request();
    request.mutable_request()->mutable_options()->set_render_scale(2.0);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.ok(), "render_scale 2.0 must be accepted: " + status.error_message());
    require(server->last_render_dpi() == 144.0,
            "render_scale must resolve to multiples of 72 DPI");

    grpc::ClientContext default_context;
    default_context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse default_response;
    const grpc::Status default_status =
        client->ConvertSource(&default_context, unary_request(), &default_response);
    require(default_status.ok(), "default-scale conversion failed");
    require(server->last_render_dpi() == 200.0,
            "an unset render_scale must keep the 200 DPI default");
  }

  // Out-of-range scales and the contradictory mode pair are rejected by name.
  for (const double scale : {0.5, 9.0}) {
    auto request = unary_request();
    request.mutable_request()->mutable_options()->set_render_scale(scale);
    grpc::ClientContext context;
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            "render_scale outside [1.0, 8.0] must be rejected");
    require(status.error_message().contains("render_scale"),
            "the rejection must name render_scale: " + status.error_message());
  }
  {
    auto request = unary_request();
    request.mutable_request()->mutable_options()->set_do_ocr(false);
    request.mutable_request()->mutable_options()->set_force_ocr(true);
    grpc::ClientContext context;
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            "do_ocr false with force_ocr true must be rejected");
    require(status.error_message().contains("do_ocr") &&
                status.error_message().contains("force_ocr"),
            "the rejection must name both options: " + status.error_message());
  }
}

// Every requested output format renders in one response; leaving to_formats
// empty keeps the plain-text default alone.
void verify_unary_multi_format_exports(TestServer* server) {
  auto client = server->unary_stub();
  auto request = unary_request();
  auto* options = request.mutable_request()->mutable_options();
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_MARKDOWN);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_HTML);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_JSON);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_DOCTAGS);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_DOCLANG);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_VTT);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_HTML_SPLIT_PAGE);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_YAML);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_CANONICAL_JSON);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_GDOCS_JSON);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.ok(), "multi-format conversion failed: " + status.error_message());

  const auto& exports = response.response().document().exports();
  require(exports.text() == "one\ntwo\nthree", "multi-format text export");
  require(exports.has_md() && exports.md() == "one\n\ntwo\n\nthree",
          "multi-format markdown export: " + exports.md());
  require(exports.has_html() &&
              exports.html().contains("<p>one</p>") &&
              exports.html().starts_with("<!DOCTYPE html>"),
          "multi-format html export: " + exports.html());
  require(exports.has_json() &&
              exports.json().contains("\"texts\"") &&
              exports.json().contains("\"self_ref\""),
          "multi-format json export");
  // The CV pages carry provenance, so the doctags text items may carry loc
  // tokens between the tag and the content.
  require(exports.has_doctags() && exports.doctags().starts_with("<doctag>") &&
              exports.doctags().contains("one</text>"),
          "multi-format doctags export: " + exports.doctags());
  require(exports.has_doclang() &&
              exports.doclang().starts_with(
                  "<doclang xmlns=\"http://docling-project.org/ns/doclang/v1\">"),
          "multi-format doclang export: " + exports.doclang());
  require(exports.has_vtt() && exports.vtt() == "WEBVTT",
          "an untimed document's vtt export is the bare header: " + exports.vtt());
  require(exports.has_html_split_page() &&
              exports.html_split_page().contains("<div class='page'>"),
          "multi-format split-page export");
  require(exports.has_yaml() && exports.yaml().contains("texts:"),
          "multi-format yaml export: " + exports.yaml().substr(0, 200));
  require(exports.has_canonical_json() &&
              exports.canonical_json().contains("\"DoclingDocument\"") &&
              exports.canonical_json().contains("\"$ref\""),
          "multi-format canonical export: " +
              exports.canonical_json().substr(0, 200));
  require(exports.has_gdocs_json() &&
              exports.gdocs_json().contains("\"namedStyleType\": \"NORMAL_TEXT\"") &&
              exports.gdocs_json().contains("\"inlineImagePlaceholders\""),
          "multi-format Docs export: " + exports.gdocs_json().substr(0, 200));

  auto default_request = unary_request();
  default_request.mutable_request()->mutable_options()->clear_to_formats();
  grpc::ClientContext default_context;
  default_context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse default_response;
  const grpc::Status default_status =
      client->ConvertSource(&default_context, default_request, &default_response);
  require(default_status.ok(),
          "default-format conversion failed: " + default_status.error_message());
  const auto& default_exports = default_response.response().document().exports();
  require(default_exports.has_text() && !default_exports.has_md() &&
              !default_exports.has_html() && !default_exports.has_json() &&
              !default_exports.has_doctags() && !default_exports.has_doclang() &&
              !default_exports.has_vtt() && !default_exports.has_html_split_page() &&
              !default_exports.has_yaml() && !default_exports.has_gdocs_json(),
          "empty to_formats must keep the plain-text default alone");
}

// A ZipTarget is additive delivery: the archive rides beside a response body
// that is still complete, and two identical conversions produce the same
// archive bytes.
void verify_unary_zip_target_delivers_an_archive(TestServer* server) {
  auto client = server->unary_stub();
  auto request = unary_request();
  request.mutable_request()->mutable_target()->mutable_zip();

  const auto convert = [&client, &request] {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.ok(), "zip-target conversion failed: " + status.error_message());
    return response;
  };

  const auto response = convert();
  require(response.response().has_target_result(), "a zip target must deliver a result");
  const auto& delivered = response.response().target_result();
  require(delivered.has_archive(), "a zip target delivers an archive");
  require(delivered.archive().starts_with("PK\x03\x04"),
          "the archive must be a ZIP");
  require(delivered.objects().empty(), "a zip target writes no objects");
  require(response.response().document().doc().texts_size() == 3 &&
              response.response().document().exports().text() == "one\ntwo\nthree",
          "the response body stays complete beside the archive");

  require(convert().response().target_result().archive() == delivered.archive(),
          "two identical conversions must deliver identical archives");

  // The archive is the bundle of the very response the caller holds, status
  // and errors included: whoever reads the delivered bundle and whoever
  // reads the RPC response are told the same thing about the conversion.
  require(response.response().status() == pipestream::parse::v1::CONVERSION_STATUS_SUCCESS,
          "the conversion succeeded");
  pipestream::parse::v1::TargetResult rebuilt;
  require(grparse::targets::write_zip(
              grparse::targets::build_bundle(response.response(), &rebuilt)) ==
              delivered.archive(),
          "the delivered archive must be the bundle of the response the caller received");
}

// The repository target is an add-on: a server with no repository configured
// turns it down by name before it converts anything, and a configured
// repository that cannot be reached costs the caller the save, never the
// conversion, and never reads as a save.
void verify_unary_repository_target_is_refused_or_reported(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  auto client = server->unary_stub();
  auto request = unary_request();
  auto* repository = request.mutable_request()->mutable_target()->mutable_repository();
  repository->set_account_id("acme");
  repository->set_datasource_id("contracts");
  repository->set_doc_id("doc-1");
  repository->set_create(true);
  {
    ::unsetenv("GRPARSE_REPOSITORY_TARGET");
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            "a repository target on a server with no repository must be refused; got " +
                status.error_message());
    google::rpc::Status rich;
    parsev1::OptionRejection rejection;
    require(rich.ParseFromString(status.error_details()) && rich.details_size() == 1 &&
                rich.details(0).UnpackTo(&rejection),
            "the repository refusal carries an OptionRejection");
    require(rejection.option_path() == "target.repository" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_ALLOWED,
            "the OptionRejection names the repository target as not allowed; got " +
                rejection.ShortDebugString());
  }
  // Nothing listens on loopback's discard port.
  ::setenv("GRPARSE_REPOSITORY_TARGET", "127.0.0.1:9", 1);
  ::setenv("GRPARSE_REPOSITORY_TIMEOUT_SECONDS", "5", 1);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 30s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  ::unsetenv("GRPARSE_REPOSITORY_TARGET");
  ::unsetenv("GRPARSE_REPOSITORY_TIMEOUT_SECONDS");
  require(status.ok(), "an unreachable repository must not fail the conversion: " +
                           status.error_message());
  const auto& converted = response.response();
  require(converted.document().doc().texts_size() == 3 &&
              converted.document().exports().text() == "one\ntwo\nthree",
          "the response body stays complete when the save did not commit");
  require(converted.status() == pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS,
          "a save that did not commit makes the conversion a partial success");
  bool reported = false;
  for (const auto& error : converted.errors()) {
    reported = reported ||
               (error.module_name() == "target-delivery" &&
                error.category() == pipestream::parse::v1::FAILURE_CATEGORY_TARGET_UNAVAILABLE);
  }
  require(reported, "the failed save is an error item of category TARGET_UNAVAILABLE");
  const auto& delivered = converted.target_result();
  require(!delivered.has_repository() && delivered.objects().empty(),
          "a save that did not commit reports no accession and no objects");
  require(delivered.has_repository_failure(), "the response says why the save did not commit");
  const auto reason = delivered.repository_failure().reason();
  require(reason == parsev1::REPOSITORY_FAILURE_REASON_UNREACHABLE ||
              reason == parsev1::REPOSITORY_FAILURE_REASON_DEADLINE_EXCEEDED,
          "an unreachable repository is reported as unreachable; got " +
              delivered.repository_failure().ShortDebugString());
  require(!delivered.repository_failure().operation_id().empty(),
          "the failure names the operation id an outcome lookup needs");
}

// The targets the wire declares but this server does not serve say so by
// name, and the ones it treats as the default deliver nothing extra.
void verify_unary_unimplemented_targets_are_refused(TestServer* server) {
  auto client = server->unary_stub();
  const auto refuse = [&client](auto&& select, const std::string& name) {
    auto request = unary_request();
    select(request.mutable_request()->mutable_target());
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::UNIMPLEMENTED,
            "target '" + name + "' must be refused as unimplemented, not answered");
    require(status.error_message().contains(name),
            "the refusal names the target: " + status.error_message());
  };
  refuse([](pipestream::parse::v1::Target* target) { target->mutable_put()->set_url("http://sink"); },
         "put");
  refuse([](pipestream::parse::v1::Target* target) { target->mutable_presigned_url(); },
         "presigned_url");

  auto inbody = unary_request();
  inbody.mutable_request()->mutable_target()->mutable_inbody();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, inbody, &response);
  require(status.ok(), "an inbody target is the default: " + status.error_message());
  require(!response.response().has_target_result(),
          "an inbody target delivers nothing beside the response body");
}

void verify_unary_digital_path_bypasses_ocr() {
  TestServer server(0ms, true);
  auto client = server.unary_stub();
  grpc::ClientContext context;
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, unary_request(), &response);
  require(status.ok(), "digital unary conversion failed: " + status.error_message());
  require(server.recognizer_calls() == 0, "unary conversion bypassed the scheduler digital path");
  require(response.response().document().exports().text() ==
              "native-one\nnative-two\nnative-three",
          "digital unary text export");

  auto stream_client = server.stub();
  grpc::ClientContext stream_context;
  auto stream = stream_client->StreamProcessDocument(&stream_context);
  require(stream->Write(chunk(true)), "digital stream could not write source chunk");
  stream->WritesDone();
  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) events.push_back(event);
  const grpc::Status stream_status = stream->Finish();
  require(stream_status.ok(), "digital stream failed: " + stream_status.error_message());
  require(events.size() == 4 && events.back().has_complete(), "digital stream event count");
  require(server.recognizer_calls() == 0, "digital unary or stream conversion entered RapidOCR");

  const auto& unary_document = response.response().document().doc();
  uint64_t expected_offset = 0;
  for (int page_index = 0; page_index < 3; ++page_index) {
    const auto& streamed_page = events.at(page_index).page();
    require(streamed_page.texts_size() == 1 && streamed_page.text_offsets_size() == 1,
            "digital stream page payload");
    require(same_message(streamed_page.texts(0), unary_document.texts(page_index)),
            "unary and stream core text fidelity differs");
    const auto& offset = streamed_page.text_offsets(0);
    require(offset.utf_start() == expected_offset, "digital stream offset start");
    expected_offset = offset.utf_end() + (page_index == 2 ? 0 : 1);
    require(offset.source() == pipestream::parse::v1::TEXT_SOURCE_DIGITAL_PDF,
            "digital stream source metadata");
  }
  require(expected_offset == grparse::utf8_codepoint_count(
                                 response.response().document().exports().text()),
          "stream offsets do not cover the unary text export");
}

// A weak embedded layer over a renderable page: selective recognition would
// merge, recognition off keeps the native line alone, and forced recognition
// replaces it with the recognizer's text.
class WeakDigitalSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 3; }

  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    static const std::vector<std::string> text{"", "native-one", "native-two", "native-three"};
    grparse::OcrPage page{100, 200,
                          {{text.at(page_number), {{1, 30}, {20, 30}, {20, 40}, {1, 40}},
                            std::nullopt, grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = false;
    return page;
  }

  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

pipestream::parse::v1::DocumentChunk recognition_chunk(const std::string& data, bool complete) {
  pipestream::parse::v1::DocumentChunk value;
  value.set_document_id("recognition-stream");
  value.set_filename("image.png");
  value.set_content_type("image/png");
  value.set_data(data);
  value.set_complete(complete);
  return value;
}

struct StreamRun {
  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  grpc::Status status;
};

StreamRun run_chunks(pipestream::parse::v1::ParseStreamingService::Stub* client,
                     std::vector<pipestream::parse::v1::DocumentChunk> chunks) {
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  for (auto& value : chunks) {
    require(stream->Write(value), "recognition stream could not write a chunk");
  }
  stream->WritesDone();
  StreamRun run;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) run.events.push_back(event);
  run.status = stream->Finish();
  return run;
}

// A weak embedded layer whose source, like a PDF backend that skipped part
// of the page, has a typed warning about its read of every page.
class WarnedDigitalSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 2; }

  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    grparse::OcrPage page{100, 200,
                          {{"native-" + std::to_string(page_number),
                            {{1, 30}, {20, 30}, {20, 40}, {1, 40}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    return page;
  }

  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }

  std::vector<grparse::Warning> page_warnings(int page_number) const override {
    return {grparse::Warning(docv1::WARNING_CODE_BACKEND_CONTENT_SKIPPED,
                             "PDF backend skipped content on page " + std::to_string(page_number))
                .on_page(page_number)};
  }
};

// What a page's source says about its read of the page reaches the stream's
// caller on the complete event, typed and with its page: the streamed pages
// have no warning slot of their own.
void verify_stream_carries_source_warnings_typed() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<WarnedDigitalSource>();
      });
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "source-warning test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  const StreamRun run = run_chunks(client.get(), {recognition_chunk("in-memory-source", true)});
  require(run.status.ok(), "warned stream failed: " + run.status.error_message());
  require(!run.events.empty() && run.events.back().has_complete(),
          "the warned stream closes with the complete event");
  const auto& complete = run.events.back().complete();
  for (int page_number = 1; page_number <= 2; ++page_number) {
    const bool carried =
        std::ranges::any_of(complete.typed_warnings(), [&](const docv1::CollectorWarning& warning) {
          return warning.code() == docv1::WARNING_CODE_BACKEND_CONTENT_SKIPPED &&
                 warning.has_page_no() && warning.page_no() == page_number;
        });
    require(carried, "the complete event carries page " + std::to_string(page_number) +
                         "'s source warning, typed and on its page");
  }
  server->Shutdown();
}

// One raster page holding a four-row table: a header row, a body row, and
// two more body rows the structure model below never reaches.
class LongTableSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  cv::Mat render_page(int page_number) const override {
    return cv::Mat(500, 700, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

class LongTableRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override {
    const auto word = [](std::string text, int left, int top, int width) {
      return grparse::OcrLine{std::move(text),
                              {{left, top}, {left + width, top}, {left + width, top + 20},
                               {left, top + 20}},
                              0.95F};
    };
    return {700, 500,
            {word("Model", 100, 100, 60), word("MSE", 300, 100, 40), word("MAE", 440, 100, 40),
             word("ETT", 100, 140, 40), word("0.429", 290, 140, 50), word("0.421", 430, 140, 50),
             word("ECL", 100, 180, 40), word("0.154", 300, 180, 50), word("0.153", 440, 180, 50),
             word("Avg", 100, 220, 40), word("0.240", 300, 220, 50), word("0.241", 445, 220, 50)}};
  }
};

class LongTableDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    return {grparse::LayoutRegion{"table", 0.9F, 80, 80, 600, 400}};
  }
};

// The structure model's answer for that table, in crop coordinates: the
// header row and the first body row. `truncated` is what the engine sets
// when its decode used every step without reaching eos.
class TwoRowStructurer final : public grparse::TableStructurer {
 public:
  explicit TwoRowStructurer(bool truncated) : truncated_(truncated) {}
  grparse::TableStructure recognize(const cv::Mat&) override {
    grparse::TableStructure structure;
    structure.rows = 2;
    structure.cols = 3;
    structure.score = 0.9F;
    structure.cells = {{0, 0, 1, 1, true, 10, 15, 120, 45},   {0, 1, 1, 1, true, 200, 15, 300, 45},
                       {0, 2, 1, 1, true, 340, 15, 440, 45},  {1, 0, 1, 1, false, 10, 55, 120, 85},
                       {1, 1, 1, 1, false, 160, 55, 220, 85}, {1, 2, 1, 1, false, 300, 55, 360, 85}};
    structure.truncated = truncated_;
    return structure;
  }

 private:
  bool truncated_;
};

struct LongTableRun {
  docv1::TableItem table;
  pipestream::parse::v1::DocumentComplete complete;
};

LongTableRun stream_long_table(bool truncated) {
  LongTableRecognizer recognizer;
  LongTableDetector detector;
  TwoRowStructurer structurer(truncated);
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<LongTableSource>();
      },
      &detector, &structurer);
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "long-table test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  const StreamRun run = run_chunks(client.get(), {recognition_chunk("in-memory-source", true)});
  server->Shutdown();
  require(run.status.ok(), "long-table stream failed: " + run.status.error_message());
  require(!run.events.empty() && run.events.back().has_complete(),
          "the long-table stream closes with the complete event");
  LongTableRun out;
  out.complete = run.events.back().complete();
  for (const auto& event : run.events) {
    if (event.has_page() && event.page().tables_size() == 1) out.table = event.page().tables(0);
  }
  return out;
}

// A table longer than the structure model's decode: the model's cells stop
// part way down and the rows under them are placed from line geometry. The
// caller must be told so, typed, by page and by table: the item alone reads
// like a complete decode. A decode that reached its end says nothing.
void verify_a_cut_off_table_structure_decode_reaches_the_caller_typed() {
  const LongTableRun cut = stream_long_table(/*truncated=*/true);
  require(cut.table.self_ref() == "#/tables/0" && cut.table.data().num_rows() == 4,
          "the cut-off table is extended from its lines to four rows: " +
              std::to_string(cut.table.data().num_rows()));
  std::vector<docv1::CollectorWarning> found;
  for (const docv1::CollectorWarning& warning : cut.complete.typed_warnings()) {
    if (warning.code() == docv1::WARNING_CODE_TABLE_STRUCTURE_TRUNCATED) found.push_back(warning);
  }
  require(found.size() == 1,
          "the cut-off decode is one typed warning on the complete event: " +
              std::to_string(found.size()) + " of " +
              std::to_string(cut.complete.typed_warnings_size()) + " typed warnings");
  require(found[0].has_page_no() && found[0].page_no() == 1 && found[0].has_item_ref() &&
              found[0].item_ref() == "#/tables/0" && found[0].source().collector() == "grparse-cv",
          "the warning names its page and the table item: " + found[0].ShortDebugString());
  require(std::ranges::find(cut.complete.warnings(), found[0].message()) !=
              cut.complete.warnings().end(),
          "the same words ride the string list");
  require(cut.table.source_size() == 2 &&
              cut.table.source(0).collector().model() == "slanet-plus" &&
              cut.table.source(1).collector().model() == "geometry",
          "the table names both producers of its cells: " +
              std::to_string(cut.table.source_size()) + " sources");

  const LongTableRun whole = stream_long_table(/*truncated=*/false);
  require(whole.table.data().num_rows() == 2 && whole.table.source_size() == 1 &&
              whole.table.source(0).collector().model() == "slanet-plus",
          "a decode that reached its end stands as the model gave it");
  for (const docv1::CollectorWarning& warning : whole.complete.typed_warnings()) {
    require(warning.code() != docv1::WARNING_CODE_TABLE_STRUCTURE_TRUNCATED,
            "a decode that reached its end raises no cut-off warning");
  }
}

// The streaming chunk fields do_ocr, force_ocr, and render_scale resolve from
// the first chunk that sets each one, steer the CV leg exactly like the unary
// options, and fail the stream by name when invalid.
void verify_stream_resolves_recognition_options() {
  FakeRecognizer recognizer;
  std::atomic<double> factory_dpi{0.0};
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [&factory_dpi](std::shared_ptr<const std::string>, bool, double render_dpi, const std::string&) {
        factory_dpi.store(render_dpi);
        return std::make_shared<WeakDigitalSource>();
      });
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "recognition test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  // force_ocr on the first chunk: every page is recognized and the native
  // lines are gone from the delivered text.
  {
    auto first = recognition_chunk("in-memory", false);
    first.set_force_ocr(true);
    const StreamRun run =
        run_chunks(client.get(), {first, recognition_chunk("-source", true)});
    require(run.status.ok(), "forced stream failed: " + run.status.error_message());
    require(run.events.size() == 4 && run.events.back().has_complete(),
            "forced stream event count");
    require(recognizer.calls.load() == 3, "forced stream must recognize every page");
    for (int index = 0; index < 3; ++index) {
      const auto& page = run.events.at(index).page();
      require(page.texts_size() == 1 &&
                  !page.texts(0).text().base().text().starts_with("native-"),
              "forced stream text must come from recognition, not the embedded layer");
    }
  }

  // do_ocr false, set on a later chunk: the first chunk that sets a field
  // wins wherever it sits, and only the embedded layer is delivered.
  {
    const int calls_before = recognizer.calls.load();
    auto last = recognition_chunk("-source", true);
    last.set_do_ocr(false);
    const StreamRun run =
        run_chunks(client.get(), {recognition_chunk("in-memory", false), last});
    require(run.status.ok(), "recognition-off stream failed: " + run.status.error_message());
    require(recognizer.calls.load() == calls_before,
            "recognition-off stream must not invoke the recognizer");
    static const std::vector<std::string> native{"native-one", "native-two", "native-three"};
    for (int index = 0; index < 3; ++index) {
      const auto& page = run.events.at(index).page();
      require(page.texts_size() == 1 &&
                  page.texts(0).text().base().text() == native.at(index),
              "recognition-off stream must deliver the embedded layer alone");
    }
  }

  // render_scale resolves to multiples of 72 DPI at the source factory.
  {
    auto first = recognition_chunk("in-memory-source", true);
    first.set_render_scale(3.0);
    const StreamRun run = run_chunks(client.get(), {first});
    require(run.status.ok(), "scaled stream failed: " + run.status.error_message());
    require(factory_dpi.load() == 216.0,
            "the streamed render_scale must reach the source factory as DPI");
  }

  // Invalid values fail the stream by name, the contradiction even when its
  // halves arrive on different chunks.
  {
    auto first = recognition_chunk("in-memory-source", true);
    first.set_render_scale(9.0);
    const StreamRun run = run_chunks(client.get(), {first});
    require(run.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                run.status.error_message().contains("render_scale"),
            "an out-of-range streamed render_scale must be rejected by name: " +
                run.status.error_message());
  }
  {
    auto first = recognition_chunk("in-memory", false);
    first.set_do_ocr(false);
    auto last = recognition_chunk("-source", true);
    last.set_force_ocr(true);
    const StreamRun run = run_chunks(client.get(), {first, last});
    require(run.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                run.status.error_message().contains("do_ocr") &&
                run.status.error_message().contains("force_ocr"),
            "a cross-chunk mode contradiction must be rejected by name: " +
                run.status.error_message());
  }

  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

// One text-layer PDF page with a chart on it. The embedded layer settles
// the page, so recognition reads only the chart, which the detector below
// finds as a picture.
class ChartPdfSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    grparse::OcrPage page{200, 200,
                          {{"Quarterly results", {{4, 4}, {120, 4}, {120, 16}, {4, 16}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    return page;
  }
  cv::Mat render_page(int) const override { return cv::Mat(200, 200, CV_8UC3, cv::Scalar(255)); }
};

// The same PDF opened a second time at the OCR image DPI: the render the
// chart was to be read from, which the backend either gives or refuses.
class SharperChartPdfSource final : public grparse::PageSource {
 public:
  explicit SharperChartPdfSource(bool fails) : fails_(fails) {}
  int page_count() const override { return 1; }
  cv::Mat render_page(int) const override {
    if (fails_) throw std::runtime_error("render refused at 300 DPI");
    return cv::Mat(300, 300, CV_8UC3, cv::Scalar(255));
  }

 private:
  bool fails_;
};

class ChartDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    return {grparse::LayoutRegion{"picture", 0.9F, 20, 40, 120, 140}};
  }
};

class ChartLabelRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    return {image.cols, image.rows, {{"Revenue", {{6, 6}, {40, 6}, {40, 16}, {6, 16}}, 0.9F}}};
  }
};

pipestream::parse::v1::DocumentComplete stream_chart_pdf(bool sharper_render_fails) {
  ChartLabelRecognizer recognizer;
  ChartDetector detector;
  grparse::PageScheduler::Options options{2, 3, 2, 3, 2, 2, 2};
  options.ocr_image_dpi = 300.0;
  grparse::PageScheduler scheduler(
      recognizer, options,
      [sharper_render_fails](std::shared_ptr<const std::string>, bool, double render_dpi,
                             const std::string&) -> std::shared_ptr<grparse::PageSource> {
        if (render_dpi > grparse::kDefaultRenderDpi) {
          return std::make_shared<SharperChartPdfSource>(sharper_render_fails);
        }
        return std::make_shared<ChartPdfSource>();
      },
      &detector);
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "chart test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("chart-stream");
  source.set_filename("chart.pdf");
  source.set_content_type("application/pdf");
  source.set_data("%PDF-chart-fixture");
  source.set_complete(true);
  const StreamRun run = run_chunks(client.get(), {source});
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(run.status.ok(), "chart stream failed: " + run.status.error_message());
  require(run.events.size() == 2 && run.events.front().has_page() &&
              run.events.front().page().pictures_size() == 1 &&
              run.events.front().page().pictures(0).self_ref() == "#/pictures/0" &&
              run.events.back().has_complete(),
          "the chart stream is one page with its picture, then the complete event");
  return run.events.back().complete();
}

// The chart on a text-layer PDF page is read from a sharper render of the
// page. When the backend refuses that render the chart is still read, from
// the page raster, and nothing about the picture item shows it. The caller
// must be told, typed, by page and by picture; a render that worked says
// nothing.
void verify_a_failed_sharper_picture_render_reaches_the_caller_typed() {
  const pipestream::parse::v1::DocumentComplete failed =
      stream_chart_pdf(/*sharper_render_fails=*/true);
  std::vector<docv1::CollectorWarning> found;
  for (const docv1::CollectorWarning& warning : failed.typed_warnings()) {
    if (warning.code() == docv1::WARNING_CODE_PICTURE_OCR_AT_PAGE_RESOLUTION) found.push_back(warning);
  }
  require(found.size() == 1,
          "the failed sharper render is one typed warning on the complete event: " +
              std::to_string(found.size()) + " of " + std::to_string(failed.typed_warnings_size()) +
              " typed warnings");
  require(found[0].has_page_no() && found[0].page_no() == 1 && found[0].has_item_ref() &&
              found[0].item_ref() == "#/pictures/0" &&
              found[0].source().collector() == "grparse-cv",
          "the warning names its page and the picture item: " + found[0].ShortDebugString());
  require(found[0].message().contains("render refused at 300 DPI"),
          "its words carry the backend's reason: " + found[0].message());
  require(std::ranges::find(failed.warnings(), found[0].message()) != failed.warnings().end(),
          "the same words ride the string list");

  const pipestream::parse::v1::DocumentComplete sharp =
      stream_chart_pdf(/*sharper_render_fails=*/false);
  for (const docv1::CollectorWarning& warning : sharp.typed_warnings()) {
    require(warning.code() != docv1::WARNING_CODE_PICTURE_OCR_AT_PAGE_RESOLUTION,
            "a sharper render that worked raises no warning: " + warning.message());
  }
}

// A storage body small enough to pin exactly: one heading, one paragraph
// with inline formatting, one task.
constexpr char kStorageBody[] =
    "<h1>Runbook</h1><p>step <strong>one</strong></p>"
    "<ac:task-list><ac:task><ac:task-status>complete</ac:task-status>"
    "<ac:task-body>done</ac:task-body></ac:task></ac:task-list>";

void verify_unary_storage_suffix_routes_in_process(TestServer* server) {
  // No collector endpoint is configured on this server, so a document that
  // reaches its handler at all proves the route is in process.
  auto client = server->unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("handbook.confluence");
  source->set_base64_string(
      grparse::encode_base64(kStorageBody, sizeof(kStorageBody) - 1));
  request.mutable_request()->mutable_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_TEXT);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.ok(), "storage conversion failed: " + status.error_message());
  require(response.response().status() == pipestream::parse::v1::CONVERSION_STATUS_SUCCESS,
          "the storage parse is a full success");

  const auto& document = response.response().document().doc();
  require(document.origin().mimetype() == grparse::kConfluenceStorageMimetype,
          "the origin carries the storage content type: " +
              document.origin().mimetype());
  require(document.origin().filename() == "handbook.confluence" &&
              document.name() == "handbook.confluence",
          "identity comes from the request filename");
  require(document.texts_size() == 3, "heading, paragraph and task");
  require(document.texts(0).section_header().level() == 1,
          "the heading kept its level through the service");
  require(document.texts(0).section_header().base().source_size() == 1 &&
              document.texts(0).section_header().base().source(0).collector().collector() ==
                  "confluence-storage",
          "items are attributed to the storage handler");
  require(response.response().document().exports().text() == "Runbook\nstep one\ndone",
          "the text export of the storage body: " +
              response.response().document().exports().text());
}

// A storage body no rendering carries whole. 65 x 64 is past the storage
// handler's grid ceiling, so the table keeps its flat cells and every
// renderer places them itself. Its one cell spans the whole table and is
// 17,000 bytes long: repeating it at 4,160 positions is over the document's
// budget for repeated cell text, so each rendering places it once.
std::string wide_span_storage() {
  std::string storage = "<p>before</p><table><tbody><tr><td rowspan=\"65\" colspan=\"64\">" +
                        std::string(17000, 'x') + "</td></tr>";
  for (int row = 1; row < 65; ++row) storage += "<tr></tr>";
  storage += "</tbody></table>";
  return storage;
}

pipestream::parse::v1::Source storage_source(const std::string& body) {
  pipestream::parse::v1::Source source;
  source.mutable_file()->set_filename("wide.confluence");
  source.mutable_file()->set_base64_string(grparse::encode_base64(body.data(), body.size()));
  return source;
}

// The report every rendering of wide_span_storage owes: one span placed
// once, in a table that was not cut, named by its self_ref.
void require_the_span(const pipestream::parse::v1::RenderOmissions& omissions,
                      const std::string& where) {
  require(omissions.spans_not_repeated() == 1 && omissions.tables_cut() == 0 &&
              omissions.tables_size() == 1 && omissions.tables(0).item_ref() == "#/tables/0" &&
              omissions.tables(0).spans_not_repeated() == 1 &&
              omissions.tables(0).declared_rows() == 65 &&
              omissions.tables(0).declared_cols() == 64 &&
              omissions.tables(0).kept_rows() == 65 && omissions.tables(0).kept_cols() == 64,
          where + " names the table and the span it placed once: " +
              omissions.ShortDebugString());
}

// The request both conversion surfaces answer for wide_span_storage: three
// exports that lay the table out, one that does not, and the chunks.
pipestream::parse::v1::ConvertSourceRequest wide_span_request() {
  pipestream::parse::v1::ConvertSourceRequest convert;
  *convert.mutable_request()->add_sources() = storage_source(wide_span_storage());
  auto* options = convert.mutable_request()->mutable_options();
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_TEXT);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_MARKDOWN);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_HTML);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_LATEX);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_CHUNKS);
  options->set_md_compact_tables(true);
  return convert;
}

// Each export that lays the table out reports it under its format, in
// render order; the text export has nothing to report.
void require_the_export_omissions(const pipestream::parse::v1::DocumentExports& exports,
                                  const std::string& where) {
  require(exports.omissions_size() == 3,
          where + ": each export that lays the table out reports it, the text export has " +
              "nothing to: " + std::to_string(exports.omissions_size()) + " entries");
  const pipestream::parse::v1::OutputFormat formats[] = {
      pipestream::parse::v1::OUTPUT_FORMAT_MARKDOWN,
      pipestream::parse::v1::OUTPUT_FORMAT_HTML,
      pipestream::parse::v1::OUTPUT_FORMAT_LATEX,
  };
  for (int index = 0; index < 3; ++index) {
    const auto& entry = exports.omissions(index);
    require(entry.format() == formats[index],
            where + ": the entries follow the formats in render order: " +
                pipestream::parse::v1::OutputFormat_Name(entry.format()));
    require_the_span(entry.omissions(),
                     where + "'s " + pipestream::parse::v1::OutputFormat_Name(entry.format()) +
                         " export");
  }
}

// A rendering that reached a budget says so on the wire, typed, beside the
// export or the chunks it describes: before, only the service's stderr did.
void verify_render_omissions_reach_the_caller(TestServer* server) {
  const std::string storage = wide_span_storage();
  auto client = server->unary_stub();

  pipestream::parse::v1::ConvertSourceRequest convert = wide_span_request();
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, convert, &response);
    require(status.ok(), "the wide table converts: " + status.error_message());
    const auto& data = response.response().document().doc().tables(0).data();
    require(data.num_rows() == 65 && data.num_cols() == 64 && data.grid_size() == 0,
            "the storage table keeps its flat cells");
    const auto& exports = response.response().document().exports();
    require(exports.has_text() && exports.has_md() && exports.has_html() && exports.has_latex(),
            "every requested export is rendered");
    require_the_export_omissions(exports, "ConvertSource");
    require(response.response().has_chunk_omissions(),
            "ConvertSource says what its chunks left out");
    require_the_span(response.response().chunk_omissions(), "ConvertSource's chunk list");
  }

  pipestream::parse::v1::ChunkHierarchicalSourceRequest chunk;
  *chunk.mutable_request()->add_sources() = storage_source(storage);
  chunk.mutable_request()->set_include_converted_doc(true);
  chunk.mutable_request()->mutable_convert_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_HTML);
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ChunkHierarchicalSourceResponse response;
    const grpc::Status status = client->ChunkHierarchicalSource(&context, chunk, &response);
    require(status.ok(), "the wide table chunks: " + status.error_message());
    require(response.response().has_chunk_omissions(),
            "ChunkHierarchicalSource says what its chunks left out");
    require_the_span(response.response().chunk_omissions(), "the hierarchical chunk list");
    require(response.response().documents_size() == 1 &&
                response.response().documents(0).content().exports().omissions_size() == 1,
            "the converted document's export reports its own omissions");
    require_the_span(response.response().documents(0).content().exports().omissions(0).omissions(),
                     "the converted document's HTML export");
  }

  pipestream::parse::v1::ChunkHybridSourceRequest hybrid;
  *hybrid.mutable_request()->add_sources() = storage_source(storage);
  hybrid.mutable_request()->mutable_chunking_options()->set_max_tokens(64);
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ChunkHybridSourceResponse response;
    const grpc::Status status = client->ChunkHybridSource(&context, hybrid, &response);
    require(status.ok(), "the wide table chunks under a budget: " + status.error_message());
    require(response.response().has_chunk_omissions(),
            "ChunkHybridSource says what its chunks left out");
    require_the_span(response.response().chunk_omissions(), "the hybrid chunk list");
  }

  pipestream::parse::v1::StreamChunksRequest stream;
  *stream.mutable_hierarchical() = chunk.request();
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto reader = client->StreamChunks(&context, stream);
    pipestream::parse::v1::StreamChunksResponse message;
    pipestream::parse::v1::StreamChunksSummary summary;
    while (reader->Read(&message)) {
      if (message.has_summary()) summary = message.summary();
    }
    const grpc::Status status = reader->Finish();
    require(status.ok(), "the wide table streams its chunks: " + status.error_message());
    require(summary.has_chunk_omissions(), "the StreamChunks summary carries the report");
    require_the_span(summary.chunk_omissions(), "the streamed chunk list");
  }

  // A document every rendering carries whole reports nothing anywhere.
  convert.mutable_request()->clear_sources();
  *convert.mutable_request()->add_sources() =
      storage_source(std::string(kStorageBody, sizeof(kStorageBody) - 1));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse whole;
  const grpc::Status status = client->ConvertSource(&context, convert, &whole);
  require(status.ok(), "the small body converts: " + status.error_message());
  require(whole.response().chunks_size() > 0 &&
              whole.response().document().exports().omissions_size() == 0 &&
              !whole.response().has_chunk_omissions(),
          "complete renderings carry no omissions");
}

// StreamDocument answers the same request with the same reports, through
// the code ConvertSource fills its response with: what the exports left out
// rides inside source_outputs.exports, what the chunks left out beside them.
void verify_stream_document_reports_render_omissions(TestServer* server) {
  auto client = server->stub();
  pipestream::parse::v1::ConvertSourceRequest convert = wide_span_request();
  const auto outputs_of = [&client](const pipestream::parse::v1::ConvertSourceRequest& request,
                                    const std::string& what) {
    const EnvelopeRun run = run_stream_document(client.get(), stream_document_request(request));
    require(run.status.ok(), what + " streams: " + run.status.error_message());
    const auto outputs = std::ranges::find_if(
        run.envelopes, [](const auto& envelope) { return envelope.has_source_outputs(); });
    require(outputs != run.envelopes.end(), what + " sends its source_outputs");
    return outputs->source_outputs();
  };

  const auto sent = outputs_of(convert, "the wide table");
  require(sent.exports().has_md() && sent.chunks_size() > 0,
          "the stream carries the exports and the chunks");
  require_the_export_omissions(sent.exports(), "StreamDocument");
  require(sent.has_chunk_omissions(), "StreamDocument says what its chunks left out");
  require_the_span(sent.chunk_omissions(), "StreamDocument's chunk list");

  convert.mutable_request()->clear_sources();
  *convert.mutable_request()->add_sources() =
      storage_source(std::string(kStorageBody, sizeof(kStorageBody) - 1));
  const auto whole = outputs_of(convert, "the small body");
  require(whole.chunks_size() > 0 && whole.exports().omissions_size() == 0 &&
              !whole.has_chunk_omissions(),
          "complete renderings carry no omissions on the stream either");
}

void verify_stream_storage_content_type_routes_in_process(TestServer* server) {
  auto client = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("storage-test");
  source.set_filename("page.bin");
  source.set_content_type(grparse::kConfluenceStorageMimetype);
  source.set_data(kStorageBody);
  source.set_complete(true);
  require(stream->Write(source), "storage client could not write source chunk");
  stream->WritesDone();

  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) events.push_back(event);
  const grpc::Status status = stream->Finish();
  require(status.ok(), "storage stream failed: " + status.error_message());
  require(events.size() == 2, "one collector document and the terminal event");
  require(events.at(0).has_collector_document(),
          "the content type routed to a collector, not the CV path");
  require(events.at(0).collector_document().collector() ==
              pipestream::parse::v1::COLLECTOR_CONFLUENCE,
          "the storage content type routes to the storage handler");
  const auto& document = events.at(0).collector_document().document();
  require(document.texts_size() == 3, "the streamed parse has the same shape");
  require(document.texts(2).list_item().base().label() ==
              docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED,
          "the completed task survived the stream");
  require(events.at(1).has_complete(), "terminal metadata event");
}

// The structural rules reach the wire on both surfaces: REPORT returns
// exactly the findings the library computes on the returned document,
// ENFORCE fails exactly when there are any, the default leaves the response
// without findings, and a contradictory option is refused by name.
std::vector<std::pair<int, std::string>> local_findings(const docv1::Document& document) {
  std::vector<std::pair<int, std::string>> out;
  for (const auto& finding : grparse::docling_structure_findings(document)) {
    out.emplace_back(static_cast<int>(finding.rule), finding.self_ref);
  }
  return out;
}

std::vector<std::pair<int, std::string>> wire_findings(
    const google::protobuf::RepeatedPtrField<pipestream::parse::v1::StructureFinding>& findings) {
  std::vector<std::pair<int, std::string>> out;
  for (const auto& finding : findings) out.emplace_back(finding.rule(), finding.self_ref());
  return out;
}

grpc::Status convert_storage(TestServer* server,
                             const pipestream::parse::v1::ConvertDocumentOptions& options,
                             pipestream::parse::v1::ConvertSourceResponse* response) {
  auto client = server->unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("handbook.confluence");
  source->set_base64_string(grparse::encode_base64(kStorageBody, sizeof(kStorageBody) - 1));
  *request.mutable_request()->mutable_options() = options;
  return client->ConvertSource(&context, request, response);
}

void verify_structure_validation_on_the_wire(TestServer* server) {
  pipestream::parse::v1::ConvertSourceResponse plain;
  require(convert_storage(server, {}, &plain).ok(), "the plain conversion succeeds");
  require(plain.response().structure_findings().empty(), "validation is off by default");

  pipestream::parse::v1::ConvertDocumentOptions report;
  report.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
  pipestream::parse::v1::ConvertSourceResponse reported;
  require(convert_storage(server, report, &reported).ok(), "REPORT succeeds");
  const auto expected = local_findings(reported.response().document().doc());
  require(wire_findings(reported.response().structure_findings()) == expected,
          "REPORT returns the findings of the returned document");

  pipestream::parse::v1::ConvertDocumentOptions enforce;
  enforce.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_ENFORCE);
  pipestream::parse::v1::ConvertSourceResponse enforced;
  const grpc::Status status = convert_storage(server, enforce, &enforced);
  require(expected.empty() ? status.ok()
                           : status.error_code() == grpc::StatusCode::FAILED_PRECONDITION,
          "ENFORCE fails exactly when the document breaks a rule: " + status.error_message());

  pipestream::parse::v1::ConvertDocumentOptions contradictory;
  contradictory.add_structure_validation_rules(pipestream::parse::v1::STRUCTURE_RULE_EMPTY_GROUP);
  pipestream::parse::v1::ConvertSourceResponse refused;
  const grpc::Status rejected = convert_storage(server, contradictory, &refused);
  require(rejected.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              rejected.error_message().contains("structure_validation_rules"),
          "a rule filter without validation is refused: " + rejected.error_message());

  // The stream attaches REPORT findings to each collector document.
  auto client = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("structure-test");
  source.set_filename("page.bin");
  source.set_content_type(grparse::kConfluenceStorageMimetype);
  source.set_data(kStorageBody);
  source.set_complete(true);
  source.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
  require(stream->Write(source), "could not write the structure chunk");
  stream->WritesDone();
  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) events.push_back(event);
  require(stream->Finish().ok(), "the REPORT stream succeeds");
  require(!events.empty() && events.at(0).has_collector_document(), "a collector document");
  const auto& streamed = events.at(0).collector_document();
  require(wire_findings(streamed.structure_findings()) == local_findings(streamed.document()),
          "the stream reports the findings of the document it emits");
}

// The table cell limits reach the wire on both surfaces: unary through
// ConvertDocumentOptions.structure_table_cell_limits (field 66), the stream
// through DocumentChunk.structure_table_cell_limits (field 14). A 2x2 table
// is over a per-table limit of 3 (TABLE_CELLS_OVER_LIMIT) and over a total
// limit of 3 with a per-table limit of 10 (TOTAL_TABLE_CELLS_OVER_LIMIT);
// the default limits find nothing.
constexpr char kStorageTable[] =
    "<p>before</p><table><tbody><tr><th>a</th><th>b</th></tr>"
    "<tr><td>c</td><td>d</td></tr></tbody></table>";

std::vector<int> rules_on_the_wire(
    const google::protobuf::RepeatedPtrField<pipestream::parse::v1::StructureFinding>& findings) {
  std::vector<int> out;
  for (const auto& finding : findings) {
    if (finding.rule() == pipestream::parse::v1::STRUCTURE_RULE_TABLE_CELLS_OVER_LIMIT ||
        finding.rule() == pipestream::parse::v1::STRUCTURE_RULE_TOTAL_TABLE_CELLS_OVER_LIMIT) {
      out.push_back(finding.rule());
    }
  }
  return out;
}

void verify_table_cell_limits_on_the_wire(TestServer* server) {
  struct Case {
    std::optional<uint64_t> per_table;
    std::optional<uint64_t> total;
    std::vector<int> expected;
  };
  const Case cases[] = {
      {std::nullopt, std::nullopt, {}},
      {3, std::nullopt, {pipestream::parse::v1::STRUCTURE_RULE_TABLE_CELLS_OVER_LIMIT}},
      {10, 3, {pipestream::parse::v1::STRUCTURE_RULE_TOTAL_TABLE_CELLS_OVER_LIMIT}},
  };
  for (const Case& c : cases) {
    pipestream::parse::v1::StructureTableCellLimits limits;
    if (c.per_table) limits.set_max_table_cells(*c.per_table);
    if (c.total) limits.set_max_total_table_cells(*c.total);
    const bool set = c.per_table.has_value() || c.total.has_value();
    const std::string label = "limits " + std::to_string(c.per_table.value_or(0)) + "/" +
                              std::to_string(c.total.value_or(0));

    pipestream::parse::v1::ConvertDocumentOptions options;
    options.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
    if (set) *options.mutable_structure_table_cell_limits() = limits;
    auto client = server->unary_stub();
    grpc::ClientContext unary_context;
    unary_context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceRequest request;
    auto* file = request.mutable_request()->add_sources()->mutable_file();
    file->set_filename("table.confluence");
    file->set_base64_string(grparse::encode_base64(kStorageTable, sizeof(kStorageTable) - 1));
    *request.mutable_request()->mutable_options() = options;
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&unary_context, request, &response);
    require(status.ok(), "unary " + label + ": " + status.error_message());
    require(response.response().document().doc().tables_size() == 1,
            "the storage table converts to one table");
    require(rules_on_the_wire(response.response().structure_findings()) == c.expected,
            "unary field 66 decides the cell findings: " + label);

    auto stub = server->stub();
    grpc::ClientContext stream_context;
    stream_context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = stub->StreamProcessDocument(&stream_context);
    pipestream::parse::v1::DocumentChunk chunk;
    chunk.set_document_id("cell-limits");
    chunk.set_filename("table.bin");
    chunk.set_content_type(grparse::kConfluenceStorageMimetype);
    chunk.set_data(kStorageTable);
    chunk.set_complete(true);
    chunk.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
    if (set) *chunk.mutable_structure_table_cell_limits() = limits;
    require(stream->Write(chunk), "could not write the cell-limits chunk");
    stream->WritesDone();
    std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
    pipestream::parse::v1::DocumentStreamEvent event;
    while (stream->Read(&event)) events.push_back(event);
    const grpc::Status finished = stream->Finish();
    require(finished.ok(), "stream " + label + ": " + finished.error_message());
    require(!events.empty() && events.at(0).has_collector_document(), "a collector document");
    require(rules_on_the_wire(events.at(0).collector_document().structure_findings()) ==
                c.expected,
            "DocumentChunk field 14 decides the cell findings: " + label);
  }

  // ENFORCE with a per-table limit the table breaks fails the stream.
  auto stub = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = stub->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk chunk;
  chunk.set_document_id("cell-limits-enforce");
  chunk.set_filename("table.bin");
  chunk.set_content_type(grparse::kConfluenceStorageMimetype);
  chunk.set_data(kStorageTable);
  chunk.set_complete(true);
  chunk.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_ENFORCE);
  chunk.mutable_structure_table_cell_limits()->set_max_table_cells(3);
  require(stream->Write(chunk), "could not write the enforce chunk");
  stream->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
  }
  const grpc::Status enforced = stream->Finish();
  require(enforced.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
              enforced.error_message().contains("table_cells_over_limit"),
          "ENFORCE with field 14 fails the stream: " + enforced.error_message());
}

// Element-wise same_message over two repeated fields.
template <typename Message>
bool same_messages(const google::protobuf::RepeatedPtrField<Message>& a,
                   const google::protobuf::RepeatedPtrField<Message>& b) {
  return std::ranges::equal(a, b, [](const Message& left, const Message& right) {
    return same_message(left, right);
  });
}

// StreamDocument delivers the conversion ConvertSource returns, not the
// Document alone: after an EXPORTING status, each converted source sends its
// final_document and then a source_outputs envelope with the exports, the
// chunks, the structure findings, the confidence and the offset table of
// the unary response for the same source and options. The two sources
// cover both kinds of content: a storage page whose table breaks the cell
// limit (findings, no CV page to grade) and a raster the CV path reads
// (confidence, no finding).
void verify_stream_document_sends_the_whole_conversion(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  parsev1::StreamDocumentRequest request;
  auto* table = request.mutable_request()->add_sources()->mutable_file();
  table->set_filename("table.confluence");
  table->set_base64_string(grparse::encode_base64(kStorageTable, sizeof(kStorageTable) - 1));
  *request.mutable_request()->add_sources() = unary_request().request().sources(0);
  auto* options = request.mutable_request()->mutable_options();
  options->add_to_formats(parsev1::OUTPUT_FORMAT_MARKDOWN);
  options->add_to_formats(parsev1::OUTPUT_FORMAT_CHUNKS);
  options->set_structure_validation(parsev1::STRUCTURE_VALIDATION_REPORT);
  options->mutable_structure_table_cell_limits()->set_max_table_cells(3);

  auto client = server->stub();
  const EnvelopeRun run = run_stream_document(client.get(), request);
  require(run.status.ok(), "the stream finishes OK: " + run.status.error_message());
  require_envelope_order(run, std::nullopt, "whole conversion");
  const auto& envelopes = run.envelopes;
  const auto outputs_sent = std::ranges::count_if(
      envelopes, [](const auto& envelope) { return envelope.has_source_outputs(); });
  require(outputs_sent == 2,
          "each of the two converted sources sends its source_outputs; got " +
              std::to_string(outputs_sent));
  require(envelopes.size() == 13,
          "QUEUED, STARTED, two sources of five envelopes, COMPLETED; got " +
              std::to_string(envelopes.size()));

  for (uint32_t index = 0; index < 2; ++index) {
    const std::string label = "sources[" + std::to_string(index) + "]";
    parsev1::ConvertSourceRequest convert;
    *convert.mutable_request()->add_sources() = request.request().sources(static_cast<int>(index));
    *convert.mutable_request()->mutable_options() = request.request().options();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    parsev1::ConvertSourceResponse unary;
    const grpc::Status converted = server->unary_stub()->ConvertSource(&context, convert, &unary);
    require(converted.ok(), label + " converts over ConvertSource: " + converted.error_message());
    const auto& expected = unary.response();

    const auto& processing = envelopes[2 + index * 5];
    const auto& exporting = envelopes[3 + index * 5];
    const auto& document = envelopes[4 + index * 5];
    const auto& outputs = envelopes[5 + index * 5];
    const auto& result = envelopes[6 + index * 5];
    require(is_status(processing, parsev1::StreamStatus::PHASE_PROCESSING) &&
                processing.source_index() == index,
            label + " opens with PROCESSING");
    require(is_status(exporting, parsev1::StreamStatus::PHASE_EXPORTING) &&
                exporting.source_index() == index && exporting.status().num_processed() == index,
            label + " reports EXPORTING once it parsed");
    require(document.has_final_document() &&
                same_message(document.final_document(), expected.document().doc()),
            label + "'s final_document is the unary Document");
    require(outputs.has_source_outputs() && outputs.source_index() == index,
            label + "'s source_outputs follows its final_document");
    require(result.has_source_result() && result.source_result().success(),
            label + " closes with its source_result");

    const auto& sent = outputs.source_outputs();
    require(sent.exports().has_md() && !sent.exports().md().empty() &&
                same_message(sent.exports(), expected.document().exports()),
            label + "'s exports are the unary exports");
    require(sent.chunks_size() > 0 && same_messages(sent.chunks(), expected.chunks()),
            label + "'s chunks are the unary chunks; got " + std::to_string(sent.chunks_size()) +
                " where " + std::to_string(expected.chunks_size()) + " were due");
    require(same_messages(sent.structure_findings(), expected.structure_findings()),
            label + "'s structure findings are the unary findings");
    require(sent.has_confidence() == expected.has_confidence() &&
                same_message(sent.confidence(), expected.confidence()),
            label + "'s confidence is the unary confidence");
    require(sent.text_offsets_size() > 0 &&
                same_messages(sent.text_offsets(), expected.text_offsets()),
            label + "'s offset table is the unary offset table");
    // Each kind of content reaches the comparison non-empty on one source.
    if (index == 0) {
      require(rules_on_the_wire(sent.structure_findings()) ==
                  std::vector<int>{parsev1::STRUCTURE_RULE_TABLE_CELLS_OVER_LIMIT} &&
                  !sent.has_confidence(),
              "the storage table's cell finding streams, with no CV confidence");
    } else {
      require(sent.has_confidence() && sent.structure_findings().empty(),
              "the raster's confidence streams, with no finding");
    }
  }
}

// An option the server accepts and does not apply as named is named on the
// response of every surface that takes ConvertDocumentOptions, typed and
// the same everywhere: the unary conversion, StreamDocument's source_outputs
// (its completion of a source), both chunk RPCs' response and StreamChunks'
// summary. A request that sets none of them carries no notice.
void verify_ignored_options_are_noticed_on_every_surface(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  parsev1::ConvertDocumentOptions options;
  options.set_table_mode(parsev1::TABLE_FORMER_MODE_ACCURATE);
  options.set_pdf_backend(parsev1::PDF_BACKEND_DLPARSE_V4);
  options.mutable_picture_description_local()->set_repo_id("HuggingFaceTB/SmolVLM-256M-Instruct");
  options.mutable_picture_description_local()->set_prompt("Describe this image.");
  (*options.mutable_picture_classification_custom_config())["threshold"].set_double_value(0.5);
  parsev1::Source source;
  source.mutable_file()->set_filename("handbook.confluence");
  source.mutable_file()->set_base64_string(
      grparse::encode_base64(kStorageBody, sizeof(kStorageBody) - 1));

  const auto paths = [](const google::protobuf::RepeatedPtrField<parsev1::OptionNotice>& sent) {
    std::string joined;
    for (const auto& notice : sent) joined += notice.option_path() + ";";
    return joined;
  };
  const std::string expected_paths =
      "pdf_backend;table_mode;picture_description_local.prompt;"
      "picture_classification_custom_config.threshold;";

  auto client = server->unary_stub();
  parsev1::ConvertSourceRequest convert;
  *convert.mutable_request()->add_sources() = source;
  *convert.mutable_request()->mutable_options() = options;
  parsev1::ConvertSourceResponse unary;
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    const grpc::Status status = client->ConvertSource(&context, convert, &unary);
    require(status.ok(), "a request with ignored options still converts: " + status.error_message());
  }
  const auto& notices = unary.response().option_notices();
  require(paths(notices) == expected_paths,
          "ConvertSource names every ignored option, in field order; got '" + paths(notices) + "'");
  require(notices.Get(0).reason() ==
                  parsev1::OPTION_NOTICE_REASON_IGNORED_SINGLE_IMPLEMENTATION &&
              notices.Get(2).reason() == parsev1::OPTION_NOTICE_REASON_IGNORED_NOT_FORWARDED &&
              notices.Get(3).reason() == parsev1::OPTION_NOTICE_REASON_READ_BY_ANOTHER_STAGE,
          "each notice carries its typed reason");

  {
    parsev1::StreamDocumentRequest request;
    *request.mutable_request() = convert.request();
    auto stream_client = server->stub();
    const EnvelopeRun run = run_stream_document(stream_client.get(), request);
    require(run.status.ok(), "the stream finishes OK: " + run.status.error_message());
    const auto outputs = std::ranges::find_if(
        run.envelopes, [](const auto& envelope) { return envelope.has_source_outputs(); });
    require(outputs != run.envelopes.end(), "the stream sends the source's outputs");
    require(same_messages(outputs->source_outputs().option_notices(), notices),
            "StreamDocument's source_outputs carries the unary notices; got '" +
                paths(outputs->source_outputs().option_notices()) + "'");
  }
  {
    parsev1::ChunkHierarchicalSourceRequest request;
    *request.mutable_request()->add_sources() = source;
    *request.mutable_request()->mutable_convert_options() = options;
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    parsev1::ChunkHierarchicalSourceResponse response;
    const grpc::Status status = client->ChunkHierarchicalSource(&context, request, &response);
    require(status.ok(), "the hierarchical chunks: " + status.error_message());
    require(same_messages(response.response().option_notices(), notices),
            "ChunkHierarchicalSource carries the unary notices; got '" +
                paths(response.response().option_notices()) + "'");
  }
  {
    parsev1::ChunkHybridSourceRequest request;
    *request.mutable_request()->add_sources() = source;
    *request.mutable_request()->mutable_convert_options() = options;
    request.mutable_request()->mutable_chunking_options()->set_max_tokens(64);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    parsev1::ChunkHybridSourceResponse response;
    const grpc::Status status = client->ChunkHybridSource(&context, request, &response);
    require(status.ok(), "the hybrid chunks: " + status.error_message());
    require(same_messages(response.response().option_notices(), notices),
            "ChunkHybridSource carries the unary notices; got '" +
                paths(response.response().option_notices()) + "'");
  }
  {
    parsev1::StreamChunksRequest request;
    *request.mutable_hierarchical()->add_sources() = source;
    *request.mutable_hierarchical()->mutable_convert_options() = options;
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto reader = client->StreamChunks(&context, request);
    parsev1::StreamChunksResponse message;
    std::optional<parsev1::StreamChunksSummary> summary;
    while (reader->Read(&message)) {
      if (message.has_summary()) summary = message.summary();
    }
    const grpc::Status status = reader->Finish();
    require(status.ok() && summary.has_value(),
            "StreamChunks ends with its summary: " + status.error_message());
    require(same_messages(summary->option_notices(), notices),
            "StreamChunks' summary carries the unary notices; got '" +
                paths(summary->option_notices()) + "'");
  }
  {
    convert.mutable_request()->clear_options();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    parsev1::ConvertSourceResponse plain;
    const grpc::Status status = client->ConvertSource(&context, convert, &plain);
    require(status.ok(), "the plain request converts: " + status.error_message());
    require(plain.response().option_notices().empty(),
            "a request that sets no ignored option carries no notice; got '" +
                paths(plain.response().option_notices()) + "'");
  }
}

void verify_get_service_info(TestServer* server) {
  auto client = server->unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::GetServiceInfoResponse response;
  const grpc::Status status =
      client->GetServiceInfo(&context, pipestream::parse::v1::GetServiceInfoRequest{}, &response);
  require(status.ok(), "GetServiceInfo failed: " + status.error_message());
  require(response.name() == "gRParse", "GetServiceInfo name");
  // The served version is "grparse-<CMake project version>-<ORT flavor>";
  // both halves reach this test through the same compile definitions the
  // server was built with, so a hand-edited version string cannot drift
  // from the one release bump in CMakeLists.txt.
  const std::string expected_version =
      std::string("grparse-") + GRPARSE_VERSION + "-" + GRPARSE_ORT_PACKAGE_NAME;
  require(response.version() == expected_version,
          "GetServiceInfo version " + response.version() + " != " + expected_version);
  require(response.ui().title() == "gRParse" && response.ui().path() == "/ui/grparse" &&
              !response.ui().description().empty(),
          "GetServiceInfo ui advertisement");
}

class SinglePageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  cv::Mat render_page(int) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(1)).clone();
  }
};

// Holds every recognition until `expected` of them are in flight, and records
// the peak overlap. One page per document means the overlap it measures is the
// number of unary calls being parsed at once, not pipeline depth inside one
// document. The wait is bounded so a server that serializes conversions fails
// on the peak instead of hanging the suite.
class RendezvousRecognizer final : public grparse::PageRecognizer {
 public:
  explicit RendezvousRecognizer(int expected) : expected_(expected) {}

  grparse::OcrPage extract_page(const cv::Mat&) override {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      ++in_flight_;
      peak_ = std::max(peak_, in_flight_);
      if (in_flight_ >= expected_) opened_ = true;
      arrived_.notify_all();
      // A latch, not a barrier: once open it stays open, so the threads that
      // leave first cannot push the others back below the threshold.
      arrived_.wait_for(lock, 10s, [this] { return opened_; });
      --in_flight_;
    }
    return {100, 200, {{"page", {{1, 2}, {20, 2}, {20, 12}, {1, 12}}}}};
  }

  int peak() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return peak_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable arrived_;
  const int expected_;
  int in_flight_ = 0;
  int peak_ = 0;
  bool opened_ = false;
};

// The unary surfaces run on gRPC's callback API, so a parse blocks a
// CallExecutor worker and never the thread that reacted to the call. Four
// conversions issued at once must therefore be parsed at once: under the old
// sync handlers the same proof would need four free sync-server threads, and
// under an inline callback handler it could not hold at all.
void verify_unary_callback_path_admits_concurrent_conversions() {
  constexpr int kCalls = 4;
  grparse::PageScheduler::Options options{
      .document_queue_capacity = 8,
      .render_queue_capacity = 8,
      .inference_queue_capacity = 8,
      .assembly_queue_capacity = 8,
      .render_workers = kCalls,
      .inference_workers = kCalls,
      .assembly_workers = 2,
      .page_window = 4,
  };
  RendezvousRecognizer recognizer(kCalls);
  grparse::PageScheduler scheduler(recognizer, options,
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<SinglePageSource>();
                                   });
  grparse::DocumentParserService service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}),
      {.workers = kCalls, .queue_capacity = 8});
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "concurrency test server failed to start");

  const auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port),
                                           grpc::InsecureChannelCredentials());
  std::vector<std::thread> callers;
  std::vector<grpc::Status> results(kCalls);
  std::vector<std::string> texts(kCalls);
  callers.reserve(kCalls);
  for (int call = 0; call < kCalls; ++call) {
    callers.emplace_back([&, call] {
      auto client = pipestream::parse::v1::ParseService::NewStub(channel);
      grpc::ClientContext context;
      context.set_deadline(std::chrono::system_clock::now() + 30s);
      pipestream::parse::v1::ConvertSourceResponse response;
      results.at(call) = client->ConvertSource(&context, unary_request(), &response);
      texts.at(call) = response.response().document().exports().text();
    });
  }
  for (auto& caller : callers) caller.join();
  for (int call = 0; call < kCalls; ++call) {
    require(results.at(call).ok(),
            "concurrent conversion failed: " + results.at(call).error_message());
    require(texts.at(call) == "page", "concurrent conversion text export");
  }
  require(recognizer.peak() >= kCalls,
          "the callback path must parse conversions concurrently; peak overlap was " +
              std::to_string(recognizer.peak()));
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

// A deadline and a client cancel each end their call cleanly, cancel the
// scheduler work behind it, and leave the service serving: the reactor still
// finishes exactly once, so nothing is left holding the call or the worker.
void verify_unary_cancellation_finishes_without_wedging() {
  TestServer server(400ms);
  auto client = server.unary_stub();

  grpc::ClientContext deadline_context;
  deadline_context.set_deadline(std::chrono::system_clock::now() + 80ms);
  pipestream::parse::v1::ConvertSourceResponse deadline_response;
  const grpc::Status deadline_status =
      client->ConvertSource(&deadline_context, unary_request(), &deadline_response);
  require(deadline_status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED ||
              deadline_status.error_code() == grpc::StatusCode::CANCELLED,
          "an exceeded deadline must end the unary call");

  grpc::ClientContext cancel_context;
  cancel_context.set_deadline(std::chrono::system_clock::now() + 30s);
  std::thread canceller([&cancel_context] {
    std::this_thread::sleep_for(60ms);
    cancel_context.TryCancel();
  });
  pipestream::parse::v1::ConvertSourceResponse cancelled_response;
  const grpc::Status cancelled_status =
      client->ConvertSource(&cancel_context, unary_request(), &cancelled_response);
  canceller.join();
  require(cancelled_status.error_code() == grpc::StatusCode::CANCELLED,
          "a client cancel must end the unary call as CANCELLED");

  for (int attempt = 0; attempt < 200 && server.metrics().pages_cancelled == 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(server.metrics().pages_cancelled > 0,
          "an abandoned unary call must cancel its queued page work");

  grpc::ClientContext survivor_context;
  survivor_context.set_deadline(std::chrono::system_clock::now() + 30s);
  pipestream::parse::v1::ConvertSourceResponse survivor_response;
  const grpc::Status survivor_status =
      client->ConvertSource(&survivor_context, unary_request(), &survivor_response);
  require(survivor_status.ok(),
          "the service must keep serving after a cancelled call: " +
              survivor_status.error_message());
  require(survivor_response.response().document().exports().text() == "one\ntwo\nthree",
          "the call after a cancellation must convert normally");
}

}  // namespace

// ---- pdf inspector routing ---------------------------------------------------

namespace {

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
  // Page labels the fold writes onto Document.pages, the catalog field the
  // CV path cannot read from pixels.
  void set_page_labels(bool labels) { page_labels_ = labels; }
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
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        emit_document = request.options().emit_document();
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
UnaryPdfRun run_unary_pdf(const std::string& pdf_target, bool page_images = false,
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

// Collector values validate like the unary options do.
void verify_stream_rejects_invalid_collectors(TestServer* server) {
  auto client = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  auto source = chunk(true);
  source.add_collectors(static_cast<pipestream::parse::v1::Collector>(999));
  require(stream->Write(source), "client could not write source chunk");
  stream->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent ignored;
  while (stream->Read(&ignored)) {
  }
  const grpc::Status status = stream->Finish();
  require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              status.error_message().contains("999"),
          "an unknown collector value is INVALID_ARGUMENT naming it: " + status.error_message());
}

// document_timeout bounds the in-process CV leg too, not only dialed legs.
void verify_document_timeout_bounds_the_cv_leg() {
  TestServer server(500ms);
  auto client = server.unary_stub();
  auto request = unary_request();
  request.mutable_request()->mutable_options()->set_document_timeout(0.1);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
          "document_timeout must stop the CV leg: " + status.error_message());
}

// StreamProcessDocument honours options.document_timeout the same way.
void verify_stream_document_timeout_bounds_the_cv_leg() {
  TestServer server(2500ms);
  auto client = server.stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = client->StreamProcessDocument(&context);
  auto source = chunk(true);
  source.mutable_options()->set_document_timeout(1);
  require(stream->Write(source), "timeout stream client could not write the source chunk");
  stream->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent ignored;
  while (stream->Read(&ignored)) {
  }
  const grpc::Status status = stream->Finish();
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
          "stream document_timeout must stop the CV leg: " + status.error_message());
}

class FivePageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 5; }
  std::optional<grparse::OcrPage> extract_digital_page(int) const override { return std::nullopt; }
  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

class FivePageRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    const int page = image.at<unsigned char>(0, 0);
    return {100, 200, {{"page-" + std::to_string(page), {{1, 2}, {20, 2}, {20, 12}, {1, 12}}, 0.95F}}};
  }
};

void verify_stream_page_range_emits_original_numbers() {
  FivePageRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<FivePageSource>();
      });
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "page_range stream server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  auto source = chunk(true);
  source.mutable_options()->mutable_page_range()->set_start(2);
  source.mutable_options()->mutable_page_range()->set_end(3);
  require(stream->Write(source), "page_range stream client could not write the source chunk");
  stream->WritesDone();
  std::vector<int> pages;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_page()) pages.push_back(event.page().page_number());
  }
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(status.ok(), "page_range stream failed: " + status.error_message());
  require(pages.size() == 2 && pages[0] == 2 && pages[1] == 3,
          "page_range {2,3} emits exactly pages 2 and 3 with their original numbers");
}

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

void verify_stream_rejects_scalar_and_options_conflicts(TestServer* server) {
  auto client = server->stub();
  const auto rejected = [&](pipestream::parse::v1::DocumentChunk source, const char* first,
                            const char* second) {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    require(stream->Write(source), "conflict stream client could not write the source chunk");
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains(first) && status.error_message().contains(second),
            std::string("conflict must name both ") + first + " and " + second + ": " +
                status.error_message());
  };

  auto dual_ocr = chunk(true);
  dual_ocr.set_do_ocr(false);
  dual_ocr.mutable_options()->set_do_ocr(false);
  rejected(dual_ocr, "do_ocr", "options.do_ocr");

  auto dual_force = chunk(true);
  dual_force.set_force_ocr(true);
  dual_force.mutable_options()->set_force_ocr(true);
  rejected(dual_force, "force_ocr", "options.force_ocr");

  auto dual_scale = chunk(true);
  dual_scale.set_render_scale(2.0);
  dual_scale.mutable_options()->set_render_scale(2.0);
  rejected(dual_scale, "render_scale", "options.render_scale");

  auto dual_collectors = chunk(true);
  dual_collectors.add_collectors(pipestream::parse::v1::COLLECTOR_GRPARSE_CV);
  dual_collectors.mutable_options()->add_collectors(pipestream::parse::v1::COLLECTOR_GRPARSE_CV);
  rejected(dual_collectors, "collectors", "options.collectors");

  auto dual_structure = chunk(true);
  dual_structure.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
  dual_structure.mutable_options()->set_structure_validation(
      pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
  rejected(dual_structure, "structure_validation", "options.structure_validation");

  auto formats = chunk(true);
  formats.mutable_options()->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_MARKDOWN);
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    require(stream->Write(formats), "to_formats stream client could not write the source chunk");
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("to_formats"),
            "non-empty options.to_formats is rejected naming the field: " + status.error_message());
  }

  auto chunking = chunk(true);
  chunking.mutable_options()->set_chunking_preset("hierarchical");
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    require(stream->Write(chunking), "chunking stream client could not write the source chunk");
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("chunking_preset"),
            "options.chunking_preset is rejected naming the field: " + status.error_message());
  }

  auto hierarchical = chunk(true);
  hierarchical.mutable_options()->mutable_hierarchical_chunking();
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    require(stream->Write(hierarchical),
            "hierarchical_chunking stream client could not write the source chunk");
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("hierarchical_chunking"),
            "options.hierarchical_chunking is rejected naming the field: " +
                status.error_message());
  }
}

// The in-flight byte budget refuses a unary request or a stream chunk that
// would pass it, admits what fits, and gets every charge back.
void verify_inflight_byte_budget() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  const auto endpoints = std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{});
  const auto request = unary_request();
  // Room for one request (the wire message and the copy its base64 decodes
  // to), not for one stream chunk past that.
  const uint64_t one_request =
      request.ByteSizeLong() + grparse::decoded_source_bytes(request.request().sources());
  const auto inflight = std::make_shared<grparse::InflightBytes>(one_request);
  grparse::DocumentParserService parser_service(scheduler, endpoints, grparse::CallExecutor::Options{},
                                                grparse::RepairOptions{}, {}, {}, inflight);
  grparse::DocumentStreamingService streaming_service(scheduler, endpoints,
                                                      grparse::RepairOptions{}, inflight);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "budget test server failed to start");
  const auto channel =
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());
  auto unary = pipestream::parse::v1::ParseService::NewStub(channel);
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = unary->ConvertSource(&context, request, &response);
    require(status.ok(), "a request within the budget is admitted: " + status.error_message());
  }
  {
    auto larger = request;
    larger.mutable_request()->mutable_sources(0)->mutable_file()->set_filename("larger-image.png");
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = unary->ConvertSource(&context, larger, &response);
    require(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED &&
                status.error_message().contains("GRPARSE_MAX_INFLIGHT_BYTES"),
            "a request past the budget is refused: " + status.error_message());
  }
  {
    auto stream_client = pipestream::parse::v1::ParseStreamingService::NewStub(channel);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = stream_client->StreamProcessDocument(&context);
    auto source = chunk(true);
    source.set_data(std::string(one_request + 1, 'x'));
    stream->Write(source);
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED &&
                status.error_message().contains("GRPARSE_MAX_INFLIGHT_BYTES"),
            "a stream chunk past the budget is refused: " + status.error_message());
  }
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  {
    // The decoded copy counts: a budget that fits the wire message alone
    // refuses the request.
    const auto wire_only = std::make_shared<grparse::InflightBytes>(request.ByteSizeLong());
    grparse::DocumentParserService wire_service(scheduler, endpoints,
                                                grparse::CallExecutor::Options{},
                                                grparse::RepairOptions{}, {}, {}, wire_only);
    int wire_port = 0;
    grpc::ServerBuilder wire_builder;
    wire_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &wire_port);
    wire_builder.RegisterService(&wire_service);
    auto wire_server = wire_builder.BuildAndStart();
    require(wire_server && wire_port != 0, "wire-only budget server failed to start");
    auto wire_stub = pipestream::parse::v1::ParseService::NewStub(grpc::CreateChannel(
        "127.0.0.1:" + std::to_string(wire_port), grpc::InsecureChannelCredentials()));
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = wire_stub->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED,
            "the decoded copy is charged beside the wire size: " + status.error_message());
    wire_server->Shutdown(std::chrono::system_clock::now() + 2s);
    wire_server->Wait();
  }
  // A unary charge goes back when the worker drops the finished task, a
  // moment after the call itself completes.
  for (int attempt = 0; attempt < 100 && inflight->in_use() != 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(inflight->in_use() == 0, "every charge is returned");
}

// A wiki storage page long enough to chunk into hundreds of messages.
std::string handbook_body() {
  std::string body = "<h1>Handbook</h1>";
  const std::string paragraph = "<p>" + std::string(4000, 'x') + "</p>";
  for (int index = 0; index < 400; ++index) body += paragraph;
  return body;
}

// A remote source's request is small and its document is only known once
// fetched: a loopback origin serving image.png ("memory"), large.png and
// handbook.confluence (handbook_body()).
class RemoteSourceOrigin final {
 public:
  RemoteSourceOrigin()
      : origin_([](const grparse_test::LoopbackHttp::Request& request) {
          if (request.target == "/image.png") {
            return grparse_test::LoopbackHttp::response(200, "memory");
          }
          if (request.target == "/large.png") {
            return grparse_test::LoopbackHttp::response(200, std::string(4096, 'x'));
          }
          if (request.target == "/handbook.confluence") {
            return grparse_test::LoopbackHttp::response(200, handbook_body());
          }
          return grparse_test::LoopbackHttp::response(404, "missing");
        }) {
    ::setenv("GRPARSE_STORAGE_ALLOW_PRIVATE_ENDPOINTS", "1", 1);
    ::unsetenv("GRPARSE_ALLOWED_SOURCE_TYPES");
  }
  ~RemoteSourceOrigin() { ::unsetenv("GRPARSE_STORAGE_ALLOW_PRIVATE_ENDPOINTS"); }

  std::string url(const std::string& path) const { return origin_.base() + path; }

  pipestream::parse::v1::ConvertSourceRequest request(const std::string& path) const {
    pipestream::parse::v1::ConvertSourceRequest request;
    request.mutable_request()->add_sources()->mutable_http()->set_url(origin_.base() + path);
    request.mutable_request()->mutable_options()->add_to_formats(
        pipestream::parse::v1::OUTPUT_FORMAT_TEXT);
    return request;
  }

  int connections() const { return origin_.connections(); }

 private:
  grparse_test::LoopbackHttp origin_;
};

// One ParseService over a fake CV scheduler, with the budget and fetch slots
// a test hands it.
class BudgetedParseServer final {
 public:
  BudgetedParseServer(std::shared_ptr<grparse::InflightBytes> inflight,
                      std::shared_ptr<grparse::RemoteFetchSlots> slots,
                      std::chrono::milliseconds inference_delay = 0ms,
                      std::optional<grparse::TaskRegistryOptions> tasks = std::nullopt,
                      const StatusProbe* probe = nullptr)
      : recognizer_(inference_delay),
        scheduler_(recognizer_, {2, 3, 2, 3, 2, 2, 2},
                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                     return std::make_shared<FakeSource>();
                   }),
        service_(scheduler_,
                 std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}),
                 grparse::CallExecutor::Options{}, grparse::RepairOptions{}, {}, {},
                 std::move(inflight)) {
    service_.set_remote_fetch_slots(std::move(slots));
    if (tasks.has_value()) service_.set_task_options(*tasks);
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(&service_);
    if (probe != nullptr) probe->install(&builder);
    server_ = builder.BuildAndStart();
    require(server_ && port_ != 0, "budgeted parse server failed to start");
    stub_ = pipestream::parse::v1::ParseService::NewStub(
        grpc::CreateChannel(target(), grpc::InsecureChannelCredentials()));
  }

  std::string target() const { return "127.0.0.1:" + std::to_string(port_); }

  ~BudgetedParseServer() {
    server_->Shutdown(std::chrono::system_clock::now() + 2s);
    server_->Wait();
  }

  grpc::Status convert(const pipestream::parse::v1::ConvertSourceRequest& request,
                       std::chrono::milliseconds deadline = 10s) {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + deadline);
    pipestream::parse::v1::ConvertSourceResponse response;
    return stub_->ConvertSource(&context, request, &response);
  }

  pipestream::parse::v1::ParseService::Stub& stub() { return *stub_; }
  grparse::DocumentParserService& service() { return service_; }

 private:
  FakeRecognizer recognizer_;
  grparse::PageScheduler scheduler_;
  grparse::DocumentParserService service_;
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
  std::unique_ptr<pipestream::parse::v1::ParseService::Stub> stub_;
};

// Polls `done` until it holds, failing with `label` after ten seconds.
void wait_until(const std::function<bool()>& done, const std::string& label) {
  for (int attempt = 0; attempt < 10000 && !done(); ++attempt) {
    std::this_thread::sleep_for(1ms);
  }
  require(done(), label);
}

void wait_for_charges_returned(const grparse::InflightBytes& inflight, const std::string& label) {
  for (int attempt = 0; attempt < 200 && inflight.in_use() != 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(inflight.in_use() == 0, label);
}

// A remote source is charged for what it fetched once the fetch returns:
// the base64 copy and the bytes it decodes to, held while the parse runs
// and returned after it. A fetched copy the budget has no room for is
// refused with RESOURCE_EXHAUSTED before anything parses it, on the chunk
// surfaces as on ConvertSource, though its small request was admitted.
void verify_remote_source_is_charged_after_the_fetch() {
  RemoteSourceOrigin origin;
  const auto request = origin.request("/image.png");
  require(grparse::decoded_source_bytes(request.request().sources()) == 0,
          "admission charges a remote source for its request alone");
  const std::string encoded = grparse::encode_base64("memory", 6);
  const uint64_t fetched = encoded.size() + encoded.size() / 4 * 3 + 3;
  // Room for the request and its fetched copy, and not a byte more.
  const auto inflight = std::make_shared<grparse::InflightBytes>(request.ByteSizeLong() + fetched);
  BudgetedParseServer server(inflight, std::make_shared<grparse::RemoteFetchSlots>(4), 200ms);

  grpc::Status status;
  std::thread call([&] { status = server.convert(request); });
  uint64_t peak = 0;
  for (int attempt = 0; attempt < 500 && peak < inflight->limit(); ++attempt) {
    peak = std::max(peak, inflight->in_use());
    std::this_thread::sleep_for(2ms);
  }
  call.join();
  require(status.ok(), "a fetched source that fits is parsed: " + status.error_message());
  require(peak == inflight->limit(),
          "the parse holds the request and the fetched copy: peak " + std::to_string(peak) +
              " of " + std::to_string(inflight->limit()));
  wait_for_charges_returned(*inflight, "the fetched copy's charge is returned with the call's");

  const auto large = origin.request("/large.png");
  require(large.ByteSizeLong() == request.ByteSizeLong(), "the two requests weigh the same");
  status = server.convert(large);
  require(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED &&
              status.error_message().contains("fetched") &&
              status.error_message().contains("GRPARSE_MAX_INFLIGHT_BYTES"),
          "a fetched copy past the budget is refused: " + status.error_message());
  wait_for_charges_returned(*inflight, "a refused fetched copy leaves nothing charged");
  require(server.convert(request).ok(), "the budget admits the small source again");
  wait_for_charges_returned(*inflight, "every charge is returned");

  // The chunk surfaces also charge the sources they copy on admission, so
  // their budget has room for that and the small fetched copy alone.
  pipestream::parse::v1::ChunkHierarchicalSourceRequest chunk;
  *chunk.mutable_request()->mutable_sources() = large.request().sources();
  const auto chunk_inflight = std::make_shared<grparse::InflightBytes>(
      chunk.ByteSizeLong() + chunk.request().sources(0).ByteSizeLong() + fetched);
  BudgetedParseServer chunk_server(chunk_inflight,
                                   std::make_shared<grparse::RemoteFetchSlots>(4));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ChunkHierarchicalSourceResponse response;
  const grpc::Status chunked =
      chunk_server.stub().ChunkHierarchicalSource(&context, chunk, &response);
  require(chunked.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED &&
              chunked.error_message().contains("fetched") &&
              chunked.error_message().contains("GRPARSE_MAX_INFLIGHT_BYTES"),
          "the chunk surfaces charge the fetched copy too: " + chunked.error_message());
  wait_for_charges_returned(*chunk_inflight, "the chunk surface returns every charge");
}

// StreamChunks writes its messages after the work returns, one at a time
// as the reader takes them, and they are as large as what the parse held:
// a remote source's fetched copy stays charged until the stream is done,
// not just until the parse is.
void verify_stream_chunks_holds_the_fetched_charge_until_written() {
  RemoteSourceOrigin origin;
  const auto inflight = std::make_shared<grparse::InflightBytes>(256ULL << 20U);
  BudgetedParseServer server(inflight, std::make_shared<grparse::RemoteFetchSlots>(4));
  grpc::ChannelArguments arguments;
  arguments.SetInt(GRPC_ARG_HTTP2_BDP_PROBE, 0);
  arguments.SetMaxReceiveMessageSize(64 << 20);
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateCustomChannel(server.target(), grpc::InsecureChannelCredentials(), arguments));

  pipestream::parse::v1::StreamChunksRequest request;
  request.mutable_hierarchical()->add_sources()->mutable_http()->set_url(
      origin.url("/handbook.confluence"));
  const uint64_t admitted =
      request.ByteSizeLong() + request.hierarchical().sources(0).ByteSizeLong();
  const std::string body = handbook_body();
  const std::string encoded = grparse::encode_base64(body.data(), body.size());
  const uint64_t fetched = encoded.size() + encoded.size() / 4 * 3 + 3;

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto reader = client->StreamChunks(&context, request);
  pipestream::parse::v1::StreamChunksResponse first;
  if (!reader->Read(&first)) {
    const grpc::Status failed = reader->Finish();
    require(false, "the stream starts with a chunk: " + failed.error_message());
  }
  require(first.has_chunk(), "the stream starts with a chunk");
  require(inflight->in_use() == admitted + fetched,
          "the unread stream holds its request and the fetched copy: " +
              std::to_string(inflight->in_use()) + " of " + std::to_string(admitted + fetched));
  context.TryCancel();
  pipestream::parse::v1::StreamChunksResponse rest;
  while (reader->Read(&rest)) {
  }
  require(reader->Finish().error_code() == grpc::StatusCode::CANCELLED,
          "a cancelled reader sees CANCELLED");
  wait_for_charges_returned(*inflight, "the stream returns the fetched copy's charge in OnDone");
}

// GRPARSE_REMOTE_FETCH_CONCURRENCY bounds the fetches running at once: a
// remote source waits for a free slot, gives up without fetching when its
// call goes away, and fetches once a slot frees. The slots themselves admit
// exactly their count.
void verify_remote_fetches_wait_for_a_slot() {
  {
    grparse::RemoteFetchSlots slots(2);
    auto first = slots.acquire([] { return true; });
    auto second = slots.acquire([] { return true; });
    require(first.held() && second.held() && slots.in_use() == 2,
            "free slots are taken without waiting");
    int asked = 0;
    require(!slots.acquire([&asked] { return ++asked == 3; }).held() && asked == 3,
            "a full set waits, asking stop each time, and gives up when told");
    grparse::RemoteFetchSlots::Slot third;
    // Gives up when the thread is asked to stop, so a failed check below is
    // reported by name instead of leaving a joinable thread to terminate on.
    std::jthread waiter([&](std::stop_token stop) {
      third = slots.acquire([&stop] { return stop.stop_requested(); });
    });
    wait_until([&] { return slots.waiting() == 1; }, "the third acquire waits");
    require(slots.in_use() == 2, "the waiter holds nothing while every slot is taken");
    first.reset();
    waiter.join();
    require(third.held() && slots.in_use() == 2, "a freed slot goes to the waiter");
    second.reset();
    third.reset();
    require(slots.in_use() == 0, "every slot is returned");
  }

  RemoteSourceOrigin origin;
  const auto inflight = std::make_shared<grparse::InflightBytes>(64ULL << 20U);
  const auto slots = std::make_shared<grparse::RemoteFetchSlots>(1);
  BudgetedParseServer server(inflight, slots);
  auto held = slots->acquire([] { return true; });
  require(held.held(), "the test holds the only fetch slot");
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 20s);
    pipestream::parse::v1::ConvertSourceResponse response;
    grpc::Status waited;
    // A stop request cancels the call, so the thread ends on every exit path.
    std::jthread call([&](std::stop_token stop) {
      const std::stop_callback cancel(stop, [&context] { context.TryCancel(); });
      waited = server.stub().ConvertSource(&context, origin.request("/image.png"), &response);
    });
    wait_until([&] { return slots->waiting() == 1; }, "the remote source waits for the slot");
    context.TryCancel();
    call.join();
    require(waited.error_code() == grpc::StatusCode::CANCELLED,
            "the cancelled call ends while it waits: " + waited.error_message());
  }
  // The parse gives up on its own once it sees the cancel; only then is the
  // slot freed, so a parse that was still waiting could not take it.
  wait_until([&] { return slots->waiting() == 0; }, "the cancelled parse stops waiting");
  held.reset();
  require(origin.connections() == 0, "the call that went away never fetched");
  const grpc::Status fetched = server.convert(origin.request("/image.png"));
  require(fetched.ok(), "a free slot lets the fetch run: " + fetched.error_message());
  require(origin.connections() == 1, "the source was fetched once");
  require(slots->in_use() == 0, "the fetch returned its slot");
  wait_for_charges_returned(*inflight, "every charge is returned");
}

// A StreamDocument service over a fake CV scheduler, with the budget and
// fetch slots a test hands it.
class BudgetedStreamServer final {
 public:
  BudgetedStreamServer(std::shared_ptr<grparse::InflightBytes> inflight,
                       std::shared_ptr<grparse::RemoteFetchSlots> slots)
      : scheduler_(recognizer_, {2, 3, 2, 3, 2, 2, 2},
                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                     return std::make_shared<FakeSource>();
                   }),
        service_(scheduler_,
                 std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}),
                 grparse::RepairOptions{}, std::move(inflight)) {
    service_.set_remote_fetch_slots(std::move(slots));
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(&service_);
    server_ = builder.BuildAndStart();
    require(server_ && port_ != 0, "budgeted stream server failed to start");
    stub_ = pipestream::parse::v1::ParseStreamingService::NewStub(grpc::CreateChannel(
        "127.0.0.1:" + std::to_string(port_), grpc::InsecureChannelCredentials()));
  }

  ~BudgetedStreamServer() {
    server_->Shutdown(std::chrono::system_clock::now() + 2s);
    server_->Wait();
  }

  pipestream::parse::v1::ParseStreamingService::Stub& stub() { return *stub_; }

 private:
  FakeRecognizer recognizer_;
  grparse::PageScheduler scheduler_;
  grparse::DocumentStreamingService service_;
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
  std::unique_ptr<pipestream::parse::v1::ParseStreamingService::Stub> stub_;
};

// StreamDocument fetches a remote source the way ConvertSource does: behind
// a fetch slot (a call that goes away while it waits never fetches) and
// charged to the in-flight budget, every charge returned with the call.
void verify_stream_document_fetches_remote_sources() {
  RemoteSourceOrigin origin;
  const auto inflight = std::make_shared<grparse::InflightBytes>(64ULL << 20U);
  const auto slots = std::make_shared<grparse::RemoteFetchSlots>(1);
  BudgetedStreamServer server(inflight, slots);
  const auto request = stream_document_request(origin.request("/image.png"));

  auto held = slots->acquire([] { return true; });
  require(held.held(), "the test holds the only fetch slot");
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 20s);
    auto reader = server.stub().StreamDocument(&context, request);
    wait_until([&] { return slots->waiting() == 1; }, "the remote source waits for the slot");
    context.TryCancel();
    pipestream::parse::v1::StreamDocumentResponse ignored;
    while (reader->Read(&ignored)) {
    }
    require(reader->Finish().error_code() == grpc::StatusCode::CANCELLED,
            "the cancelled stream ends while it waits");
  }
  wait_until([&] { return slots->waiting() == 0; }, "the cancelled parse stops waiting");
  held.reset();
  require(origin.connections() == 0, "the stream that went away never fetched");

  const EnvelopeRun run = run_stream_document(&server.stub(), request);
  require(run.status.ok(), "a fetched source streams: " + run.status.error_message());
  require_envelope_order(run, std::nullopt, "fetched source");
  require(origin.connections() == 1, "the source was fetched once");
  const auto final_document =
      std::ranges::find_if(run.envelopes, [](const auto& envelope) {
        return envelope.has_final_document();
      });
  require(final_document != run.envelopes.end() &&
              final_document->final_document().texts_size() == 3,
          "the fetched source's Document streams whole");
  require(slots->in_use() == 0, "the fetch returned its slot");
  wait_for_charges_returned(*inflight, "every charge the stream took is returned");

  // A fetched copy past the budget is that source's failure, typed.
  const auto small = std::make_shared<grparse::InflightBytes>(request.ByteSizeLong() * 3);
  BudgetedStreamServer tight(small, std::make_shared<grparse::RemoteFetchSlots>(1));
  const EnvelopeRun refused =
      run_stream_document(&tight.stub(), stream_document_request(origin.request("/large.png")));
  require(refused.status.ok(), "the stream reports the refused fetch on its envelopes");
  const auto error = std::ranges::find_if(
      refused.envelopes, [](const auto& envelope) { return envelope.has_error(); });
  require(error != refused.envelopes.end() &&
              error->error().code() ==
                  pipestream::parse::v1::STREAM_ERROR_CODE_RESOURCE_EXHAUSTED &&
              error->error().failure().retryable() &&
              error->error().message().contains("GRPARSE_MAX_INFLIGHT_BYTES"),
          "a fetched copy past the budget is a RESOURCE_EXHAUSTED source error");
  wait_for_charges_returned(*small, "the refused stream returns every charge");
}


pipestream::parse::v1::TaskStatusPollResponse poll_task(pipestream::parse::v1::ParseService::Stub& client,
                                          const std::string& task_id, double wait_time,
                                          grpc::Status* status) {
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 30s);
  pipestream::parse::v1::PollTaskStatusRequest request;
  request.mutable_request()->set_task_id(task_id);
  request.mutable_request()->set_wait_time(wait_time);
  pipestream::parse::v1::PollTaskStatusResponse response;
  *status = client.PollTaskStatus(&context, request, &response);
  return response.response();
}

// Polls with a wait until the task is terminal.
pipestream::parse::v1::TaskStatusPollResponse poll_until_finished(pipestream::parse::v1::ParseService::Stub& client,
                                                    const std::string& task_id,
                                                    const std::string& label) {
  for (int attempt = 0; attempt < 20; ++attempt) {
    grpc::Status status;
    const auto polled = poll_task(client, task_id, 5.0, &status);
    require(status.ok(), label + ": poll failed: " + status.error_message());
    require(polled.task_id() == task_id, label + ": the poll names its task");
    if (polled.task_status() == pipestream::parse::v1::TASK_STATUS_SUCCESS ||
        polled.task_status() == pipestream::parse::v1::TASK_STATUS_FAILURE) {
      return polled;
    }
  }
  require(false, label + ": the task never finished");
  return {};
}

grpc::Status convert_async(pipestream::parse::v1::ParseService::Stub& client,
                           const pipestream::parse::v1::ConvertDocumentRequest& convert,
                           pipestream::parse::v1::TaskStatusPollResponse* accepted) {
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceAsyncRequest request;
  *request.mutable_request() = convert;
  pipestream::parse::v1::ConvertSourceAsyncResponse response;
  const grpc::Status status = client.ConvertSourceAsync(&context, request, &response);
  *accepted = response.response();
  return status;
}

grpc::Status convert_result(pipestream::parse::v1::ParseService::Stub& client, const std::string& task_id,
                            pipestream::parse::v1::ConvertDocumentResponse* result) {
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::GetConvertResultRequest request;
  request.mutable_request()->set_task_id(task_id);
  pipestream::parse::v1::GetConvertResultResponse response;
  const grpc::Status status = client.GetConvertResult(&context, request, &response);
  *result = response.response();
  return status;
}

// What two conversions of the same bytes and options share: everything
// but the wall-clock fields.
void require_same_conversion(pipestream::parse::v1::ConvertDocumentResponse a,
                             pipestream::parse::v1::ConvertDocumentResponse b, const std::string& label) {
  for (auto* response : {&a, &b}) {
    response->clear_processing_time();
    response->clear_timings();
    response->clear_profiling();
  }
  require(same_message(a, b), label);
}

// Submit, poll, fetch: ConvertSourceAsync answers at once with a pending
// task, PollTaskStatus follows it to SUCCESS, and GetConvertResult returns
// what the unary ConvertSource returns for the same bytes and options. The
// result stays readable until cleared, an unknown id is NOT_FOUND, and the
// other kind's result RPC is refused.
void verify_convert_task_matches_the_unary_conversion(TestServer* server) {
  auto client = server->unary_stub();
  const auto request = unary_request();
  grpc::ClientContext unary_context;
  unary_context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse unary;
  require(client->ConvertSource(&unary_context, request, &unary).ok(), "the unary conversion");

  pipestream::parse::v1::TaskStatusPollResponse accepted;
  const grpc::Status submitted = convert_async(*client, request.request(), &accepted);
  require(submitted.ok(), "ConvertSourceAsync accepts the request: " + submitted.error_message());
  require(!accepted.task_id().empty() && accepted.task_kind() == pipestream::parse::v1::TASK_TYPE_CONVERT &&
              accepted.task_type() == "convert" &&
              accepted.task_status() == pipestream::parse::v1::TASK_STATUS_PENDING &&
              accepted.has_task_position() && accepted.task_meta().num_docs() == 1,
          "the submission answers with the pending task");
  const auto finished = poll_until_finished(*client, accepted.task_id(), "convert task");
  require(finished.task_status() == pipestream::parse::v1::TASK_STATUS_SUCCESS &&
              finished.task_meta().num_succeeded() == 1 && !finished.has_failure(),
          "the task succeeds: " + finished.error_message());
  for (int read = 0; read < 2; ++read) {
    pipestream::parse::v1::ConvertDocumentResponse result;
    const grpc::Status fetched = convert_result(*client, accepted.task_id(), &result);
    require(fetched.ok(), "GetConvertResult returns the result: " + fetched.error_message());
    require_same_conversion(result, unary.response(),
                            "the task's result is the unary ConvertSource response");
  }

  grpc::ClientContext chunk_context;
  pipestream::parse::v1::GetChunkResultRequest chunk_request;
  chunk_request.mutable_request()->set_task_id(accepted.task_id());
  pipestream::parse::v1::GetChunkResultResponse chunk_response;
  const grpc::Status wrong_kind = client->GetChunkResult(&chunk_context, chunk_request, &chunk_response);
  require(wrong_kind.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              wrong_kind.error_message().contains("GetConvertResult"),
          "a convert task's result is not a chunk result");

  grpc::Status unknown;
  poll_task(*client, "no-such-task", 0, &unknown);
  require(unknown.error_code() == grpc::StatusCode::NOT_FOUND, "an unknown task id is NOT_FOUND");

  grpc::ClientContext converters_context;
  pipestream::parse::v1::ClearConvertersResponse converters;
  require(client->ClearConverters(&converters_context, {}, &converters).ok() &&
              converters.response().status() == "ok",
          "ClearConverters acknowledges");
  grpc::ClientContext clear_context;
  pipestream::parse::v1::ClearResultsRequest clear;
  clear.set_older_than(0);
  pipestream::parse::v1::ClearResultsResponse cleared;
  require(client->ClearResults(&clear_context, clear, &cleared).ok() &&
              cleared.response().status() == "ok",
          "ClearResults acknowledges");
  {
    // Extraction is typed on the wire and UNIMPLEMENTED until a collector
    // exists, for a full request as for an empty one.
    pipestream::parse::v1::ExtractSourceRequest extract;
    auto* spec = extract.mutable_request()->mutable_extraction_spec();
    (*spec->mutable_json_schema()->mutable_fields())["type"].set_string_value("object");
    spec->set_instructions("totals only");
    extract.mutable_request()->mutable_options()->set_extraction_preset(
        pipestream::parse::v1::EXTRACTION_PRESET_NUEXTRACT_2B);
    extract.set_accept_extraction_version("1.0.0");
    const pipestream::parse::v1::ExtractSourceRequest empty;
    const pipestream::parse::v1::ExtractSourceRequest& full = extract;
    for (const pipestream::parse::v1::ExtractSourceRequest* request : {&full, &empty}) {
      grpc::ClientContext extract_context;
      pipestream::parse::v1::ExtractSourceResponse extracted;
      const grpc::Status status = client->ExtractSource(&extract_context, *request, &extracted);
      require(status.error_code() == grpc::StatusCode::UNIMPLEMENTED &&
                  status.error_message().contains("no extraction collector") &&
                  !extracted.has_response(),
              "ExtractSource is UNIMPLEMENTED: " + status.error_message());
    }
  }
  grpc::Status gone;
  poll_task(*client, accepted.task_id(), 0, &gone);
  require(gone.error_code() == grpc::StatusCode::NOT_FOUND,
          "a cleared task is gone: " + gone.error_message());

  // A source that cannot be parsed fails the task, typed and classified;
  // its result RPC answers with that failure.
  auto broken = request.request();
  broken.mutable_sources(0)->mutable_file()->set_base64_string("%%%%");
  require(convert_async(*client, broken, &accepted).ok(), "the broken source is accepted");
  const auto failed = poll_until_finished(*client, accepted.task_id(), "broken task");
  require(failed.task_status() == pipestream::parse::v1::TASK_STATUS_FAILURE && failed.has_error_message() &&
              failed.has_failure() &&
              failed.failure().category() == pipestream::parse::v1::FAILURE_CATEGORY_POLICY &&
              failed.task_meta().num_failed() == 1,
          "the broken source fails its task");
  pipestream::parse::v1::ConvertDocumentResponse none;
  require(convert_result(*client, accepted.task_id(), &none).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT,
          "the failed task's result is its failure");

  // What the synchronous RPC refuses before parsing, the async one refuses
  // before registering a task.
  auto two = request.request();
  *two.add_sources() = two.sources(0);
  require(convert_async(*client, two, &accepted).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT,
          "two sources are refused at submission");
}

// WatchConvertSource submits and streams every status the task takes, in
// order and each once, closing OK after the terminal one; the chunk
// watchers do the same, and their results are the synchronous chunk RPCs'
// chunks. ConvertSourceStream answers with one message, the unary result.
void verify_watch_streams_the_task_to_its_end(TestServer* server) {
  auto client = server->unary_stub();
  const auto request = unary_request();

  const auto check_statuses = [](const std::vector<pipestream::parse::v1::TaskStatusPollResponse>& statuses,
                                 const grpc::Status& status, const std::string& label) {
    require(status.ok(), label + ": the watch closes OK: " + status.error_message());
    require(!statuses.empty() &&
                statuses.back().task_status() == pipestream::parse::v1::TASK_STATUS_SUCCESS,
            label + ": the watch ends with SUCCESS");
    int last = 0;
    for (const auto& status_message : statuses) {
      require(status_message.task_id() == statuses.front().task_id(),
              label + ": every status names the one task");
      const int rank = status_message.task_status();
      require(rank > last, label + ": statuses arrive in order, each once");
      last = rank;
    }
    return statuses.back().task_id();
  };

  grpc::ClientContext watch_context;
  watch_context.set_deadline(std::chrono::system_clock::now() + 30s);
  pipestream::parse::v1::WatchConvertSourceRequest watch;
  *watch.mutable_request() = request.request();
  auto reader = client->WatchConvertSource(&watch_context, watch);
  std::vector<pipestream::parse::v1::TaskStatusPollResponse> statuses;
  pipestream::parse::v1::WatchConvertSourceResponse message;
  while (reader->Read(&message)) statuses.push_back(message.response());
  const std::string task_id = check_statuses(statuses, reader->Finish(), "WatchConvertSource");
  pipestream::parse::v1::ConvertDocumentResponse watched;
  require(convert_result(*client, task_id, &watched).ok(), "the watched task's result");

  grpc::ClientContext stream_context;
  stream_context.set_deadline(std::chrono::system_clock::now() + 30s);
  pipestream::parse::v1::ConvertSourceStreamRequest stream_request;
  *stream_request.mutable_request() = request.request();
  auto stream = client->ConvertSourceStream(&stream_context, stream_request);
  std::vector<pipestream::parse::v1::ConvertSourceStreamResponse> streamed;
  pipestream::parse::v1::ConvertSourceStreamResponse streamed_message;
  while (stream->Read(&streamed_message)) streamed.push_back(streamed_message);
  const grpc::Status stream_status = stream->Finish();
  require(stream_status.ok() && streamed.size() == 1,
          "ConvertSourceStream answers with one message: " + stream_status.error_message());
  require_same_conversion(streamed.front().response(), watched,
                          "ConvertSourceStream's message is the conversion the task stored");

  grpc::ClientContext sync_context;
  pipestream::parse::v1::ChunkHierarchicalSourceRequest sync;
  *sync.mutable_request()->mutable_sources() = request.request().sources();
  pipestream::parse::v1::ChunkHierarchicalSourceResponse sync_response;
  require(client->ChunkHierarchicalSource(&sync_context, sync, &sync_response).ok(),
          "the synchronous hierarchical chunks");
  grpc::ClientContext hierarchical_context;
  hierarchical_context.set_deadline(std::chrono::system_clock::now() + 30s);
  pipestream::parse::v1::WatchChunkHierarchicalSourceRequest hierarchical;
  *hierarchical.mutable_request() = sync.request();
  auto hierarchical_reader = client->WatchChunkHierarchicalSource(&hierarchical_context, hierarchical);
  statuses.clear();
  pipestream::parse::v1::WatchChunkHierarchicalSourceResponse hierarchical_message;
  while (hierarchical_reader->Read(&hierarchical_message)) {
    statuses.push_back(hierarchical_message.response());
  }
  const std::string chunk_task =
      check_statuses(statuses, hierarchical_reader->Finish(), "WatchChunkHierarchicalSource");
  require(statuses.back().task_kind() == pipestream::parse::v1::TASK_TYPE_CHUNK, "a chunk task");
  grpc::ClientContext result_context;
  pipestream::parse::v1::GetChunkResultRequest result_request;
  result_request.mutable_request()->set_task_id(chunk_task);
  pipestream::parse::v1::GetChunkResultResponse result;
  require(client->GetChunkResult(&result_context, result_request, &result).ok(),
          "the chunk task's result");
  require(result.response().chunks_size() == sync_response.response().chunks_size() &&
              result.response().chunks_size() > 0,
          "the chunk task returns the synchronous RPC's chunks");
  for (int index = 0; index < result.response().chunks_size(); ++index) {
    require(same_message(result.response().chunks(index), sync_response.response().chunks(index)),
            "chunk " + std::to_string(index) + " matches the synchronous RPC");
  }

  grpc::ClientContext hybrid_context;
  hybrid_context.set_deadline(std::chrono::system_clock::now() + 30s);
  pipestream::parse::v1::WatchChunkHybridSourceRequest hybrid;
  *hybrid.mutable_request()->mutable_sources() = request.request().sources();
  hybrid.mutable_request()->mutable_chunking_options()->set_max_tokens(64);
  auto hybrid_reader = client->WatchChunkHybridSource(&hybrid_context, hybrid);
  statuses.clear();
  pipestream::parse::v1::WatchChunkHybridSourceResponse hybrid_message;
  while (hybrid_reader->Read(&hybrid_message)) statuses.push_back(hybrid_message.response());
  check_statuses(statuses, hybrid_reader->Finish(), "WatchChunkHybridSource");

  // The hybrid budget is checked at submission, as the synchronous RPC
  // checks it before parsing.
  grpc::ClientContext refused_context;
  pipestream::parse::v1::ChunkHybridSourceAsyncRequest refused;
  *refused.mutable_request()->mutable_sources() = request.request().sources();
  pipestream::parse::v1::ChunkHybridSourceAsyncResponse refused_response;
  require(client->ChunkHybridSourceAsync(&refused_context, refused, &refused_response)
                  .error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "a hybrid task without max_tokens is refused at submission");
}

// The registry's bounds: past GRPARSE_MAX_TASKS a submission is refused
// naming it, past GRPARSE_MAX_WATCHERS a watch is, and a finished task's
// stored result is charged to the in-flight budget until its TTL passes,
// when it expires and the budget is whole again.
void verify_task_registry_bounds() {
  const auto inflight = std::make_shared<grparse::InflightBytes>(64ULL << 20U);
  grparse::TaskRegistryOptions options;
  options.max_tasks = 1;
  options.max_watchers = 1;
  options.result_ttl = 1000ms;
  BudgetedParseServer server(inflight, std::make_shared<grparse::RemoteFetchSlots>(4), 400ms,
                             options);
  auto& client = server.stub();
  const auto request = unary_request();

  pipestream::parse::v1::TaskStatusPollResponse first;
  require(convert_async(client, request.request(), &first).ok(), "the first task is accepted");
  pipestream::parse::v1::TaskStatusPollResponse second;
  const grpc::Status full = convert_async(client, request.request(), &second);
  require(full.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED &&
              full.error_message().contains("GRPARSE_MAX_TASKS"),
          "a task past the cap is refused naming GRPARSE_MAX_TASKS: " + full.error_message());

  // One waiting poll is the one watcher; a watch beside it is refused.
  grpc::Status waited;
  // Joined on every exit path: the poll answers when the task ends, so a
  // failed check below is reported by name rather than by std::terminate.
  std::jthread waiter([&] { poll_task(client, first.task_id(), 20.0, &waited); });
  wait_until([&] { return server.service().tasks().watchers() == 1; }, "the poll waits");
  grpc::ClientContext watch_context;
  pipestream::parse::v1::WatchConvertSourceRequest watch;
  *watch.mutable_request() = request.request();
  auto reader = client.WatchConvertSource(&watch_context, watch);
  pipestream::parse::v1::WatchConvertSourceResponse ignored;
  while (reader->Read(&ignored)) {
  }
  const grpc::Status watch_status = reader->Finish();
  require(watch_status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED,
          "a submission past the task cap fails the watch too: " + watch_status.error_message());
  waiter.join();
  require(waited.ok(), "the waiting poll answers when the task ends");

  const auto finished = poll_until_finished(client, first.task_id(), "bounded task");
  require(finished.task_status() == pipestream::parse::v1::TASK_STATUS_SUCCESS, "the bounded task succeeds");
  require(inflight->in_use() > 0, "the stored result is charged to the in-flight budget");
  wait_until([&] { return inflight->in_use() == 0; },
             "the result expires after its TTL and returns its charge");
  grpc::Status expired;
  poll_task(client, first.task_id(), 0, &expired);
  require(expired.error_code() == grpc::StatusCode::NOT_FOUND, "an expired task is NOT_FOUND");
  require(convert_async(client, request.request(), &second).ok(),
          "the expired task freed its place");
  poll_until_finished(client, second.task_id(), "the next task");

  // The watcher cap, with a watch already open on a running task.
  require(server.service().tasks().watchers() == 0, "no watcher left");
  grparse::TaskRegistry registry(options, inflight);
  const auto created = registry.create(pipestream::parse::v1::TASK_TYPE_CONVERT);
  require(created.has_value(), "a registry task");
  const auto watched = registry.watch(created->task_id(), [](const auto&) {});
  require(watched.has_value(), "the first watcher subscribes");
  const auto refused = registry.watch(created->task_id(), [](const auto&) {});
  require(!refused.has_value() &&
              refused.error().error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED &&
              refused.error().error_message().contains("GRPARSE_MAX_WATCHERS"),
          "a watcher past the cap is refused naming GRPARSE_MAX_WATCHERS");
  registry.unwatch(watched->token);
  require(registry.watchers() == 0, "unwatch removes the subscription");
}

// A watcher gives its place under GRPARSE_MAX_WATCHERS back before the
// client can see its watch or its waiting poll end: the registry drops a
// task's watchers with the terminal status, a watch of a task that already
// finished takes no place, and a poll whose wait ran out leaves the registry
// before it answers. With the cap at 1, watches and waiting polls issued
// back to back are therefore all served. A cancelled one is known to its
// client first, so its place is only required to come back, once.
void verify_finished_watch_frees_its_place_before_its_status_is_sent() {
  {
    grparse::TaskRegistryOptions options;
    options.max_tasks = 2;
    options.max_watchers = 1;
    grparse::TaskRegistry registry(options, nullptr);
    const auto task = registry.create(pipestream::parse::v1::TASK_TYPE_CONVERT);
    const auto other = registry.create(pipestream::parse::v1::TASK_TYPE_CONVERT);
    require(task.has_value() && other.has_value(), "two registry tasks");
    int heard = 0;
    const auto watched = registry.watch(task->task_id(), [&heard](const auto&) { ++heard; });
    require(watched.has_value(), "the watcher subscribes");
    registry.start(task->task_id());
    require(heard == 1 && registry.watchers() == 1, "a running task keeps its watcher");
    registry.fail(task->task_id(), grpc::Status(grpc::StatusCode::INTERNAL, "ended"),
                  pipestream::parse::v1::FAILURE_PHASE_EXECUTION);
    require_equal(heard, 2, "the watcher hears the terminal status");
    require_equal(registry.watchers(), size_t{0},
                  "watchers left in the registry once the task they watched finished");
    const auto next = registry.watch(other->task_id(), [](const auto&) {});
    require(next.has_value(), "the freed place goes to the next watcher");
    // Nothing more will be said about a finished task, so a watch of one is
    // answered with its status and holds no place, at the cap too.
    const auto late = registry.watch(task->task_id(), [&heard](const auto&) { ++heard; });
    require(late.has_value() && grparse::TaskRegistry::terminal(late->current.task_status()),
            "a watch of a finished task is answered with its status at the cap");
    require_equal(registry.watchers(), size_t{1}, "a watch of a finished task takes no place");
    registry.unwatch(late->token);
    registry.unwatch(watched->token);
    require_equal(registry.watchers(), size_t{1}, "a spent token removes nobody else's watcher");
    registry.unwatch(next->token);
    require_equal(registry.watchers(), size_t{0}, "unwatch removes the subscription");
  }

  const auto request = unary_request();
  const auto watch_to_the_end = [&request](pipestream::parse::v1::ParseService::Stub& client) {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 30s);
    pipestream::parse::v1::WatchConvertSourceRequest watch;
    *watch.mutable_request() = request.request();
    auto reader = client.WatchConvertSource(&context, watch);
    pipestream::parse::v1::WatchConvertSourceResponse message;
    bool finished = false;
    while (reader->Read(&message)) {
      finished = grparse::TaskRegistry::terminal(message.response().task_status());
    }
    const grpc::Status status = reader->Finish();
    require(!status.ok() || finished, "a watch that closes OK ended with a terminal status");
    return status;
  };
  {
    const auto inflight = std::make_shared<grparse::InflightBytes>(64ULL << 20U);
    grparse::TaskRegistryOptions options;
    options.max_watchers = 1;
    // Only watches that run to their task's end are probed: nothing is said
    // about a finished task, so no listener can be waiting on the reactor
    // whose Finish reads the registry here.
    BudgetedParseServer* probed = nullptr;
    const StatusProbe probe("WatchConvertSource",
                            [&probed] { return probed->service().tasks().watchers(); });
    BudgetedParseServer server(inflight, std::make_shared<grparse::RemoteFetchSlots>(4), 0ms,
                               options, &probe);
    probed = &server;
    auto& client = server.stub();

    // Watches back to back: each opens the moment the one before closed.
    constexpr int kWatches = 30;
    int refused = 0;
    std::string refusal;
    for (int index = 0; index < kWatches; ++index) {
      const grpc::Status status = watch_to_the_end(client);
      if (status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED) {
        ++refused;
        refusal = status.error_message();
        continue;
      }
      require(status.ok(), "a back-to-back watch closes OK: " + status.error_message());
    }
    require(refused == 0, std::to_string(refused) + " of " + std::to_string(kWatches) +
                              " watches opened right after the one before closed were refused: " +
                              refusal);
    const std::vector<size_t> closed = probe.readings();
    require_equal(closed.size(), static_cast<size_t>(kWatches),
                  "every watch's status passed the probe");
    const auto still_held = std::ranges::count_if(closed, [](size_t places) { return places != 0; });
    require(still_held == 0, std::to_string(still_held) + " of " + std::to_string(closed.size()) +
                                 " watches still held their place when their status was handed "
                                 "to gRPC");

    // A waiting poll the task's end answered, and the polls right behind it.
    for (int round = 0; round < 20; ++round) {
      const std::string label = "waiting poll round " + std::to_string(round);
      pipestream::parse::v1::TaskStatusPollResponse accepted;
      require(convert_async(client, request.request(), &accepted).ok(), label + ": accepted");
      poll_until_finished(client, accepted.task_id(), label);
      require_equal(server.service().tasks().watchers(), size_t{0},
                    label + ": watchers left once the waiting poll has answered");
      for (int again = 0; again < 10; ++again) {
        grpc::Status status;
        poll_task(client, accepted.task_id(), 5.0, &status);
        require(status.ok(), label + ": a waiting poll of a finished task is answered at once: " +
                                 status.error_message());
      }
    }
  }

  // The rest needs a task that is still running when its watcher leaves, so
  // it runs on a server whose pages take long enough to be sure of it.
  const auto inflight = std::make_shared<grparse::InflightBytes>(64ULL << 20U);
  grparse::TaskRegistryOptions options;
  options.max_watchers = 1;
  BudgetedParseServer server(inflight, std::make_shared<grparse::RemoteFetchSlots>(4), 400ms,
                             options);
  auto& client = server.stub();

  // Polls whose wait runs out while the task still runs, back to back.
  int ran_out = 0;
  for (int round = 0; round < 2; ++round) {
    const std::string label = "short poll round " + std::to_string(round);
    pipestream::parse::v1::TaskStatusPollResponse accepted;
    require(convert_async(client, request.request(), &accepted).ok(), label + ": accepted");
    bool finished = false;
    for (int attempt = 0; attempt < 10000 && !finished; ++attempt) {
      grpc::Status status;
      const auto polled = poll_task(client, accepted.task_id(), 0.002, &status);
      require(status.ok(), label + ": the poll right after one whose wait ran out is served: " +
                               status.error_message());
      finished = grparse::TaskRegistry::terminal(polled.task_status());
      if (!finished) ++ran_out;
    }
    require(finished, label + ": the task finishes");
  }
  require(ran_out > 0, "some polls ran out their wait while the task still ran");
  require_equal(server.service().tasks().watchers(), size_t{0}, "no watcher outlives its poll");

  // Cancelled while the task still runs: the client knows first, and the
  // poll's and the watch's places both come back.
  pipestream::parse::v1::TaskStatusPollResponse accepted;
  require(convert_async(client, request.request(), &accepted).ok(), "the slow task is accepted");
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 30s);
    grpc::Status cancelled;
    {
      // The stop request cancels the poll, so the thread ends whichever way
      // this scope is left.
      std::jthread waiter([&](std::stop_token stop) {
        const std::stop_callback cancel(stop, [&context] { context.TryCancel(); });
        pipestream::parse::v1::PollTaskStatusRequest poll;
        poll.mutable_request()->set_task_id(accepted.task_id());
        poll.mutable_request()->set_wait_time(20.0);
        pipestream::parse::v1::PollTaskStatusResponse response;
        cancelled = client.PollTaskStatus(&context, poll, &response);
      });
      wait_until([&] { return server.service().tasks().watchers() == 1; }, "the poll waits");
    }
    require(cancelled.error_code() == grpc::StatusCode::CANCELLED,
            "the cancelled poll ends CANCELLED: " + cancelled.error_message());
    wait_until([&] { return server.service().tasks().watchers() == 0; },
               "a cancelled poll returns its place");
  }
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 30s);
    pipestream::parse::v1::WatchConvertSourceRequest watch;
    *watch.mutable_request() = request.request();
    auto reader = client.WatchConvertSource(&context, watch);
    pipestream::parse::v1::WatchConvertSourceResponse message;
    require(reader->Read(&message), "the watch reports its task");
    require_equal(server.service().tasks().watchers(), size_t{1}, "an open watch holds a place");
    context.TryCancel();
    while (reader->Read(&message)) {
    }
    require(reader->Finish().error_code() == grpc::StatusCode::CANCELLED,
            "the cancelled watch ends CANCELLED");
    wait_until([&] { return server.service().tasks().watchers() == 0; },
               "a cancelled watch returns its place");
  }
  require(watch_to_the_end(client).ok(), "a watch after the cancelled ones is served");
  require_equal(server.service().tasks().watchers(), size_t{0}, "no watcher is left at the end");
}

// The chunk RPCs have nowhere to report a delivery, so a target is refused
// rather than skipped; and a collector that failed beside a surviving one
// shows up even when the converted document was not asked for.
void verify_chunk_rpcs_refuse_targets_and_surface_failures(TestServer* server) {
  auto client = server->unary_stub();
  const auto source_request = [] {
    pipestream::parse::v1::ChunkHierarchicalSourceRequest request;
    auto* source = request.mutable_request()->add_sources()->mutable_file();
    source->set_filename("image.png");
    source->set_base64_string("bWVtb3J5");
    return request;
  };
  {
    auto request = source_request();
    request.mutable_request()->mutable_target()->mutable_zip();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ChunkHierarchicalSourceResponse response;
    const grpc::Status status = client->ChunkHierarchicalSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("target"),
            "a hierarchical chunk target is refused: " + status.error_message());
  }
  {
    pipestream::parse::v1::ChunkHybridSourceRequest request;
    *request.mutable_request()->mutable_sources() = source_request().request().sources();
    request.mutable_request()->mutable_chunking_options()->set_max_tokens(64);
    request.mutable_request()->mutable_target()->mutable_zip();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ChunkHybridSourceResponse response;
    const grpc::Status status = client->ChunkHybridSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("target"),
            "a hybrid chunk target is refused: " + status.error_message());
  }
  {
    // The email collector is not configured here, so it fails beside CV.
    auto request = source_request();
    auto* options = request.mutable_request()->mutable_convert_options();
    options->add_collectors(pipestream::parse::v1::COLLECTOR_GRPARSE_CV);
    options->add_collectors(pipestream::parse::v1::COLLECTOR_EMAIL);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ChunkHierarchicalSourceResponse response;
    const grpc::Status status = client->ChunkHierarchicalSource(&context, request, &response);
    require(status.ok(), "a partial parse still chunks: " + status.error_message());
    require(response.response().chunks_size() == 3, "the surviving collector's chunks");
    require(response.response().documents_size() == 1, "the failures ride a documents entry");
    const auto& entry = response.response().documents(0);
    require(entry.status() == pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS &&
                !entry.has_content() && entry.errors_size() == 1 &&
                entry.errors(0).module_name() == "collector:email",
            "the entry names the failed collector without a document");
  }
}

struct StreamPdfRun {
  grpc::Status status;
  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  int recognizer_calls = 0;
  // DocumentStreamingService::folded_page_events once the stream ended.
  uint64_t folded_page_events = 0;
};

StreamPdfRun run_stream_pdf(
    const std::string& pdf_target, bool capture_page_images = false,
    const std::string& pdf_bytes = "%PDF-in-memory",
    const std::function<void(const pipestream::parse::v1::DocumentStreamEvent&)>& observe = {},
    bool slim_collector_documents = false, std::optional<bool> repair_delta = std::nullopt,
    const std::string& enrich_target = {}, bool chart_passes = false) {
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

// The stream's in-flight charge follows the uploaded bytes, not the call:
// a holder that outlives the call (here the CV leg's page source factory,
// whose argument the test keeps) keeps the charge, and the charge returns
// when the last holder drops the bytes.
void verify_stream_charge_follows_the_bytes() {
  const auto inflight = std::make_shared<grparse::InflightBytes>(1U << 20U);
  const uint64_t charge = chunk(true).data().size();
  std::mutex held_mutex;
  std::shared_ptr<const std::string> held;
  {
    FakeRecognizer recognizer;
    grparse::PageScheduler scheduler(
        recognizer, {2, 3, 2, 3, 2, 2, 2},
        [&held_mutex, &held](std::shared_ptr<const std::string> bytes, bool, double, const std::string&) {
          const std::lock_guard<std::mutex> lock(held_mutex);
          held = std::move(bytes);
          return std::make_shared<FakeSource>();
        });
    grparse::DocumentStreamingService streaming_service(
        scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}),
        grparse::RepairOptions{}, inflight);
    int port = 0;
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(&streaming_service);
    auto server = builder.BuildAndStart();
    require(server && port != 0, "charge test server failed to start");
    auto client = pipestream::parse::v1::ParseStreamingService::NewStub(grpc::CreateChannel(
        "127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    require(stream->Write(chunk(true)), "charge test client could not write");
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.ok(), "the charged stream parses: " + status.error_message());
    server->Shutdown(std::chrono::system_clock::now() + 2s);
    server->Wait();
    require(inflight->in_use() == charge,
            "bytes still held after the call keep their charge, got " +
                std::to_string(inflight->in_use()));
    const std::lock_guard<std::mutex> lock(held_mutex);
    held.reset();
  }
  for (int attempt = 0; attempt < 100 && inflight->in_use() != 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(inflight->in_use() == 0, "the charge returns with the last holder");
}

// Holds the upload until its call is cancelled or a ceiling passes, so a
// test can prove the routing leg's own call ends with the client's.
class HangingPdfInspector final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    received_.store(true);
    const auto ceiling = std::chrono::steady_clock::now() + 5s;
    while (!context->IsCancelled() && std::chrono::steady_clock::now() < ceiling) {
      std::this_thread::sleep_for(1ms);
    }
    cancelled_at_.store(std::chrono::steady_clock::now());
    cancelled_.store(context->IsCancelled());
    finished_.store(true);
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "held until cancelled");
  }

  bool received() const { return received_.load(); }
  bool cancelled() const { return cancelled_.load(); }
  bool finished() const { return finished_.load(); }
  // When the call saw its cancel, to within the 1 ms poll above.
  std::chrono::steady_clock::time_point cancelled_at() const { return cancelled_at_.load(); }

 private:
  std::atomic<bool> received_{false};
  std::atomic<bool> cancelled_{false};
  std::atomic<bool> finished_{false};
  std::atomic<std::chrono::steady_clock::time_point> cancelled_at_{};
};

// Waits up to `limit` for `condition`, polling.
template <typename Condition>
bool wait_for(Condition condition, std::chrono::milliseconds limit) {
  const auto until = std::chrono::steady_clock::now() + limit;
  while (!condition() && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(5ms);
  }
  return condition();
}

// A client that cancels mid-classification cancels the pdf routing leg's
// own call too, like every other remote leg, instead of leaving it to run
// to the call's deadline. The cancel is pushed from the reactor's OnCancel,
// so the inspector sees it within a couple of loopback round trips; the
// 100 ms CancelWatch poll it replaced would miss the bound three times in
// four.
void verify_streaming_pdf_router_cancels_with_the_client() {
  HangingPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<RoutableDigitalSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.pdf = inspector_server.target();
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "pdf cancel stream server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 30s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("pdf-cancel");
  source.set_filename("cancel.pdf");
  source.set_content_type("application/pdf");
  source.set_data("%PDF-in-memory");
  source.set_complete(true);
  require(stream->Write(source), "pdf cancel client could not write the source chunk");
  stream->WritesDone();
  require(wait_for([&inspector] { return inspector.received(); }, 5000ms),
          "the routing leg reaches the inspector");
  const auto cancelled_at = std::chrono::steady_clock::now();
  context.TryCancel();
  pipestream::parse::v1::DocumentStreamEvent ignored;
  while (stream->Read(&ignored)) {
  }
  stream->Finish();
  require(wait_for([&inspector] { return inspector.finished(); }, 6000ms),
          "the inspector call ends");
  require(inspector.cancelled(), "the routing leg's own call is cancelled with the client");
  const auto latency = std::chrono::duration_cast<std::chrono::milliseconds>(
      inspector.cancelled_at() - cancelled_at);
  std::println("pdf router cancel: the inspector saw it {} ms after the client", latency.count());
  require(latency < 25ms, "the cancel reaches the routing leg pushed, not polled: " +
                              std::to_string(latency.count()) + " ms");
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

// Holds every ParsePdf call until released, then fails it, so the routing
// leg falls back to the CV path and the stream still completes.
class GatedPdfInspector final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    std::unique_lock<std::mutex> lock(mutex_);
    ++received_;
    arrived_.notify_all();
    released_cv_.wait_for(lock, 10s, [this, context] { return released_ || context->IsCancelled(); });
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "held until released");
  }

  bool wait_received(int count, std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(mutex_);
    return arrived_.wait_for(lock, limit, [this, count] { return received_ >= count; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      released_ = true;
    }
    released_cv_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable arrived_;
  std::condition_variable released_cv_;
  int received_ = 0;
  bool released_ = false;
};

pipestream::parse::v1::DocumentChunk routed_pdf_chunk(const std::string& id) {
  pipestream::parse::v1::DocumentChunk chunk;
  chunk.set_document_id(id);
  chunk.set_filename(id + ".pdf");
  chunk.set_content_type("application/pdf");
  chunk.set_data("%PDF-in-memory");
  chunk.set_complete(true);
  return chunk;
}

// GRPARSE_MAX_ACTIVE_STREAMS counts open streams server wide: with the cap
// held by streams waiting on a slow collector, one more stream finishes
// RESOURCE_EXHAUSTED naming the variable, and the held ones still complete.
void verify_stream_admission_cap() {
  GatedPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<RoutableDigitalSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.pdf = inspector_server.target();
  grparse::StreamingLimits limits;
  limits.max_active_streams = 2;
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets), grparse::RepairOptions{},
      {}, {}, limits);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "admission stream server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  struct Held {
    grpc::ClientContext context;
    std::unique_ptr<grpc::ClientReaderWriter<pipestream::parse::v1::DocumentChunk,
                                             pipestream::parse::v1::DocumentStreamEvent>>
        stream;
  };
  std::array<Held, 2> held;
  for (size_t index = 0; index < held.size(); ++index) {
    held[index].context.set_deadline(std::chrono::system_clock::now() + 30s);
    held[index].stream = client->StreamProcessDocument(&held[index].context);
    require(held[index].stream->Write(routed_pdf_chunk("held-" + std::to_string(index))),
            "a held stream could not write its chunk");
    held[index].stream->WritesDone();
  }
  require(inspector.wait_received(2, 5000ms), "both admitted streams reach the inspector");
  require(streaming_service.active_streams() == 2, "both streams hold a slot");

  grpc::ClientContext refused_context;
  refused_context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto refused = client->StreamProcessDocument(&refused_context);
  refused->Write(routed_pdf_chunk("refused"));
  refused->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent event;
  int refused_events = 0;
  while (refused->Read(&event)) ++refused_events;
  const grpc::Status refused_status = refused->Finish();
  require(refused_status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED,
          "the stream past the cap is refused: " + refused_status.error_message());
  require(refused_status.error_message().find("GRPARSE_MAX_ACTIVE_STREAMS") != std::string::npos,
          "the refusal names the cap: " + refused_status.error_message());
  require(refused_events == 0, "a refused stream emits nothing");

  inspector.release();
  for (auto& stream : held) {
    bool complete = false;
    while (stream.stream->Read(&event)) {
      if (event.has_complete()) complete = true;
    }
    const grpc::Status status = stream.stream->Finish();
    require(status.ok(), "an admitted stream completes: " + status.error_message());
    require(complete, "an admitted stream ends with its complete event");
  }
  require(wait_for([&streaming_service] { return streaming_service.active_streams() == 0; },
                   5000ms),
          "finished streams return their slots");
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

// One in-process stream, as short as a stream gets: a storage body parsed by
// the compiled-in handler, no collector dialed.
pipestream::parse::v1::DocumentChunk storage_chunk(const std::string& id) {
  pipestream::parse::v1::DocumentChunk chunk;
  chunk.set_document_id(id);
  chunk.set_filename("page.bin");
  chunk.set_content_type(grparse::kConfluenceStorageMimetype);
  chunk.set_data(kStorageBody);
  chunk.add_collectors(pipestream::parse::v1::COLLECTOR_CONFLUENCE);
  chunk.set_complete(true);
  return chunk;
}

// One single-chunk stream run to its status. Unlike run_chunks the write is
// not checked: a stream refused at the cap may be finished before its chunk
// is taken, and the refusal is what the caller wants to read.
StreamRun run_to_status(pipestream::parse::v1::ParseStreamingService::Stub* client,
                        const pipestream::parse::v1::DocumentChunk& chunk) {
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  stream->Write(chunk);
  stream->WritesDone();
  StreamRun run;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) run.events.push_back(event);
  run.status = stream->Finish();
  return run;
}

// A stream gives its GRPARSE_MAX_ACTIVE_STREAMS slot back before its final
// status is handed to gRPC, so a client that has seen its stream end can
// always open the next one. With the cap at 1, streams opened back to back
// are all admitted, whether the one before ended OK or with an error, and
// the gauge read as each status leaves the server is already zero. A
// cancelled stream's client learns of the end before the server does, so
// for it only the server's own order (slot back, then status) is pinned.
// The cap still holds meanwhile: a stream beside an open one is refused.
void verify_finished_stream_frees_its_slot_before_its_status_is_sent() {
  GatedPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<RoutableDigitalSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.pdf = inspector_server.target();
  grparse::StreamingLimits limits;
  limits.max_active_streams = 1;
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets), grparse::RepairOptions{},
      {}, {}, limits);
  const StatusProbe probe("StreamProcessDocument", [&streaming_service] {
    return streaming_service.active_streams();
  });
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  probe.install(&builder);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "slot release stream server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  // Back to back: each stream opens the moment the one before returned its
  // status, which is all the time the server gets to free the slot.
  constexpr int kStreams = 200;
  int refused = 0;
  std::string refusal;
  for (int index = 0; index < kStreams; ++index) {
    const StreamRun run =
        run_to_status(client.get(), storage_chunk("next-" + std::to_string(index)));
    if (run.status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED) {
      ++refused;
      refusal = run.status.error_message();
      continue;
    }
    require(run.status.ok(), "a back-to-back stream completes: " + run.status.error_message());
    require(!run.events.empty() && run.events.back().has_complete(),
            "a back-to-back stream ends with its complete event");
  }
  require(refused == 0, std::to_string(refused) + " of " + std::to_string(kStreams) +
                            " streams opened right after the one before ended were refused: " +
                            refusal);
  constexpr int kFailed = 50;
  for (int index = 0; index < kFailed; ++index) {
    auto truncated = storage_chunk("truncated-" + std::to_string(index));
    truncated.set_complete(false);
    const StreamRun failed = run_to_status(client.get(), truncated);
    require(failed.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            "a stream without its complete chunk fails as such: " + failed.status.error_message());
    const StreamRun next =
        run_to_status(client.get(), storage_chunk("after-error-" + std::to_string(index)));
    require(next.status.ok(),
            "the stream opened right after a failed one is admitted: " + next.status.error_message());
  }
  const std::vector<size_t> finished = probe.readings();
  require_equal(finished.size(), static_cast<size_t>(kStreams + 2 * kFailed),
                "every stream's status passed the probe");
  const auto still_held = std::ranges::count_if(finished, [](size_t slots) { return slots != 0; });
  require(still_held == 0, std::to_string(still_held) + " of " + std::to_string(finished.size()) +
                               " streams still held their slot when their status was handed to gRPC");

  // The cap is still a cap while a stream is open.
  grpc::ClientContext held_context;
  held_context.set_deadline(std::chrono::system_clock::now() + 30s);
  auto held = client->StreamProcessDocument(&held_context);
  require(held->Write(routed_pdf_chunk("held")), "the held stream could not write its chunk");
  held->WritesDone();
  require(inspector.wait_received(1, 5000ms), "the held stream reaches the inspector");
  require_equal(streaming_service.active_streams(), size_t{1}, "an open stream holds the slot");
  const StreamRun beside = run_to_status(client.get(), storage_chunk("beside"));
  require(beside.events.empty(), "a refused stream emits nothing");
  require(beside.status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED &&
              beside.status.error_message().contains("GRPARSE_MAX_ACTIVE_STREAMS"),
          "a stream beside an open one is refused at the cap: " + beside.status.error_message());
  require_equal(probe.readings().back(), size_t{1},
                "the refused stream's status left while the open one held the slot");

  const size_t before_cancel = probe.readings().size();
  held_context.TryCancel();
  pipestream::parse::v1::DocumentStreamEvent ignored;
  while (held->Read(&ignored)) {
  }
  require(held->Finish().error_code() == grpc::StatusCode::CANCELLED,
          "the cancelled stream ends CANCELLED");
  require(wait_for([&probe, before_cancel] { return probe.readings().size() > before_cancel; },
                   5000ms),
          "the server finishes the cancelled stream");
  require_equal(probe.readings().back(), size_t{0},
                "a cancelled stream's slot is back before its status is handed to gRPC");
  const StreamRun after_cancel = run_to_status(client.get(), storage_chunk("after-cancel"));
  require(after_cancel.status.ok(), "a stream opened after the cancelled one finished is admitted: " +
                                        after_cancel.status.error_message());
  inspector.release();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  // Every status has left and the server is down: a slot returned twice
  // on the way would have wrapped the count instead of leaving it at zero.
  require_equal(streaming_service.active_streams(), size_t{0}, "every slot came back exactly once");
}

// A leg the full stream queue refuses fails that collector alone: with one
// worker (running the plan) and a queue of one (taken by the first leg),
// the second leg is a capacity failure on the complete event while the
// first leg's Document still arrives.
void verify_refused_leg_is_a_capacity_failure() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::StreamingLimits limits;
  limits.executor.workers = 1;
  limits.executor.queue_capacity = 1;
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}),
      grparse::RepairOptions{}, {}, {}, limits);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "capacity stream server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("capacity");
  source.set_filename("page.bin");
  source.set_content_type(grparse::kConfluenceStorageMimetype);
  source.set_data(kStorageBody);
  source.add_collectors(pipestream::parse::v1::COLLECTOR_CONFLUENCE);
  source.add_collectors(pipestream::parse::v1::COLLECTOR_EMAIL);
  source.set_complete(true);
  const StreamRun run = run_chunks(client.get(), {source});
  require(run.status.ok(), "one refused leg does not fail the parse: " + run.status.error_message());
  bool storage_document = false;
  for (const auto& event : run.events) {
    if (event.has_collector_document() &&
        event.collector_document().collector() == pipestream::parse::v1::COLLECTOR_CONFLUENCE) {
      storage_document = true;
    }
  }
  require(storage_document, "the admitted leg's Document still arrives");
  require(!run.events.empty() && run.events.back().has_complete(), "the stream completes");
  const auto& failures = run.events.back().complete().collector_failures();
  require(failures.size() == 1 &&
              failures[0].collector() == pipestream::parse::v1::COLLECTOR_EMAIL,
          "the refused leg is the one failure");
  require(failures[0].category() == pipestream::parse::v1::FAILURE_CATEGORY_CAPACITY,
          "a refused leg is a capacity failure");
  require(failures[0].error().find("GRPARSE_STREAM_QUEUE") != std::string::npos,
          "the failure names the queue: " + failures[0].error());
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

// Threads this process runs now, from /proc/self/status.
size_t process_threads() {
  std::ifstream status("/proc/self/status");
  std::string line;
  while (std::getline(status, line)) {
    if (line.starts_with("Threads:")) return std::stoul(line.substr(8));
  }
  return 0;
}

// Holds each ParseEmail call a little, then fails it, so many legs overlap.
class SlowEmailService final : public ai::pipestream::email::v1::EmailParseService::Service {
 public:
  grpc::Status ParseEmail(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::email::v1::ParseEmailResponse,
                               ai::pipestream::email::v1::ParseEmailRequest>* stream) override {
    ai::pipestream::email::v1::ParseEmailRequest request;
    while (stream->Read(&request)) {
    }
    calls.fetch_add(1);
    std::this_thread::sleep_for(100ms);
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, "slow email fake");
  }

  std::atomic<int> calls{0};
};

// The threads a stream costs come out of the stream pool, not the OS: 100
// streams open at once, each with an in-process leg and a remote leg (an
// upload thread, a pushed cancel registration, no watch thread), never
// raise the thread count past the pool's own workers plus one upload per
// running leg and a fixed allowance for gRPC's own threads. The detached
// design this replaced ran 100 x 4 threads here.
void verify_stream_threads_stay_bounded_under_load() {
  SlowEmailService email;
  grpc::ServerBuilder email_builder;
  int email_port = 0;
  email_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &email_port);
  email_builder.RegisterService(&email);
  auto email_server = email_builder.BuildAndStart();
  require(email_server && email_port != 0, "slow email collector failed to start");
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.email = "127.0.0.1:" + std::to_string(email_port);
  constexpr size_t kStreams = 100;
  constexpr size_t kWorkers = 8;
  grparse::StreamingLimits limits;
  limits.max_active_streams = kStreams;
  limits.executor.workers = kWorkers;
  limits.executor.queue_capacity = 4 * kStreams;
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets), grparse::RepairOptions{},
      {}, {}, limits);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "load stream server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  // Warm the channels and gRPC's pools before taking the baseline.
  {
    pipestream::parse::v1::DocumentChunk warm;
    warm.set_document_id("warm");
    warm.set_filename("page.bin");
    warm.set_content_type(grparse::kConfluenceStorageMimetype);
    warm.set_data(kStorageBody);
    warm.add_collectors(pipestream::parse::v1::COLLECTOR_CONFLUENCE);
    warm.add_collectors(pipestream::parse::v1::COLLECTOR_EMAIL);
    warm.set_complete(true);
    require(run_chunks(client.get(), {warm}).status.ok(), "the warm-up stream completes");
  }
  const size_t baseline = process_threads();
  require(baseline > 0, "the thread count is readable");
  std::atomic<size_t> peak{baseline};
  // Stopped and joined on every exit path, so a failed check below is
  // reported by name rather than by std::terminate.
  std::jthread sampler([&peak](std::stop_token stop) {
    while (!stop.stop_requested()) {
      const size_t now = process_threads();
      size_t seen = peak.load();
      while (now > seen && !peak.compare_exchange_weak(seen, now)) {
      }
      std::this_thread::sleep_for(2ms);
    }
  });
  struct Open {
    grpc::ClientContext context;
    std::unique_ptr<grpc::ClientReaderWriter<pipestream::parse::v1::DocumentChunk,
                                             pipestream::parse::v1::DocumentStreamEvent>>
        stream;
  };
  std::vector<std::unique_ptr<Open>> streams;
  for (size_t index = 0; index < kStreams; ++index) {
    auto open = std::make_unique<Open>();
    open->context.set_deadline(std::chrono::system_clock::now() + 60s);
    open->stream = client->StreamProcessDocument(&open->context);
    pipestream::parse::v1::DocumentChunk source;
    source.set_document_id("load-" + std::to_string(index));
    source.set_filename("page.bin");
    source.set_content_type(grparse::kConfluenceStorageMimetype);
    source.set_data(kStorageBody);
    source.add_collectors(pipestream::parse::v1::COLLECTOR_CONFLUENCE);
    source.add_collectors(pipestream::parse::v1::COLLECTOR_EMAIL);
    source.set_complete(true);
    require(open->stream->Write(source), "a load stream could not write its chunk");
    open->stream->WritesDone();
    streams.push_back(std::move(open));
  }
  require(wait_for([&email] { return email.calls.load() >= static_cast<int>(kWorkers); },
                   10000ms),
          "the remote legs run");
  size_t completed = 0;
  pipestream::parse::v1::DocumentStreamEvent event;
  for (auto& open : streams) {
    bool complete = false;
    while (open->stream->Read(&event)) {
      if (event.has_complete()) complete = true;
    }
    const grpc::Status status = open->stream->Finish();
    require(status.ok(), "a load stream completes: " + status.error_message());
    if (complete) ++completed;
  }
  sampler.request_stop();
  sampler.join();
  require(completed == kStreams, "every load stream ends with its complete event");
  require(email.calls.load() == static_cast<int>(kStreams + 1), "every remote leg ran");
  // The stream workers already run in the baseline; what may grow is one
  // upload thread per running remote leg (at most kWorkers), the email
  // fake's per-call server threads (at most kWorkers more) and gRPC's own
  // pools.
  constexpr size_t kGrpcAllowance = 32;
  const size_t ceiling = baseline + 2 * kWorkers + kGrpcAllowance;
  std::println("stream load: {} streams, thread peak {} over a baseline of {} (ceiling {})",
               kStreams, peak.load(), baseline, ceiling);
  require(peak.load() <= ceiling, "threads stayed bounded under load: peak " +
                                      std::to_string(peak.load()) + ", baseline " +
                                      std::to_string(baseline) + ", ceiling " +
                                      std::to_string(ceiling));
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  email_server->Shutdown(std::chrono::system_clock::now() + 2s);
  email_server->Wait();
}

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

// Formula enrichment rewrites formula items, and the inspector's text-layer
// Document has none: a request for it takes the text-based document through
// layout instead of handing back the fold unchanged.
void verify_pdf_formula_enrichment_leaves_a_fold_without_formulas() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                                        {}, false, /*formula_enrichment=*/true);
  require(run.status.ok(), "formula-enrichment parse failed: " + run.status.error_message());
  const auto& document = run.response.response().document().doc();
  require(document.texts_size() > 0, "the layout path produced the document");
  for (const auto& item : document.texts()) {
    require(item.text().base().text() != "from pdf inspector",
            "a fold without formula items is not the parse result of a formula-enrichment request");
  }
}

// True when the document carries a warning from `collector` whose message
// contains `fragment`.
bool warned(const docv1::Document& document, const std::string& collector,
            const std::string& fragment) {
  return std::ranges::any_of(document.warnings(), [&](const docv1::CollectorWarning& warning) {
    return warning.source().collector() == collector && warning.message().contains(fragment);
  });
}


// A one-page text PDF whose fold holds a formula with a box on a sized
// page: the shape the enrich leg crops out of the rendered page.
class FormulaPdfInspector final : public pdfv1::PdfParseService::Service {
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
    event.mutable_info()->set_page_count(1);
    stream->Write(event);
    docv1::Document document;
    document.mutable_body()->set_self_ref("#/body");
    document.mutable_furniture()->set_self_ref("#/furniture");
    auto* text = document.add_texts()->mutable_text()->mutable_base();
    text->set_self_ref("#/texts/0");
    text->mutable_parent()->set_ref("#/body");
    text->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    text->set_text("The energy of a body at rest is given by");
    text->add_prov()->set_page_no(1);
    document.mutable_body()->add_children()->set_ref("#/texts/0");
    auto* formula = document.add_texts()->mutable_formula()->mutable_base();
    formula->set_self_ref("#/texts/1");
    formula->mutable_parent()->set_ref("#/body");
    formula->set_label(docv1::DOC_ITEM_LABEL_FORMULA);
    formula->set_text("E = mc2");
    auto* prov = formula->add_prov();
    prov->set_page_no(1);
    prov->mutable_bbox()->set_l(100);
    prov->mutable_bbox()->set_t(200);
    prov->mutable_bbox()->set_r(300);
    prov->mutable_bbox()->set_b(240);
    prov->mutable_bbox()->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
    document.mutable_body()->add_children()->set_ref("#/texts/1");
    auto& page = (*document.mutable_pages())[1];
    page.set_page_no(1);
    page.mutable_size()->set_width(612);
    page.mutable_size()->set_height(792);
    event.Clear();
    *event.mutable_document() = std::move(document);
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_pages_extracted(1);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// The status and errors of a conversion, for a failed check's message.
std::string said_errors(const pipestream::parse::v1::ConvertDocumentResponse& converted) {
  std::string text = pipestream::parse::v1::ConversionStatus_Name(converted.status());
  for (const auto& error : converted.errors()) text += "; " + error.ShortDebugString();
  return text;
}

// A request that asks for formula enrichment where no enrich service is
// configured gets its document, as a partial conversion that says what was
// not done; a request that does not ask gets a plain success.
void verify_enrichment_without_a_service_is_partial() {
  FormulaPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun asked = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                                          {}, false, /*formula_enrichment=*/true);
  require(asked.status.ok(), "the document is delivered: " + asked.status.error_message());
  const auto& converted = asked.response.response();
  require(converted.status() == pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS &&
              converted.errors_size() == 1 &&
              converted.errors(0).error_message().contains("GRPARSE_ENRICH_TARGET"),
          "the enrichment that could not run is an error naming the setting: " +
              said_errors(converted));
  const UnaryPdfRun plain = run_unary_pdf(inspector_server.target());
  require(plain.status.ok() && plain.response.response().status() ==
                                   pipestream::parse::v1::CONVERSION_STATUS_SUCCESS,
          "nothing asked for, nothing lost");
}

// Formula enrichment reads each formula from a crop of the rendered page.
// When the PDF cannot be opened for that render the formula still goes to
// the enrich service, with its text alone, so the parse must say that the
// crop was missing: one typed warning from gRParse itself, counting the
// items it stands for. The parse is still OK.
void verify_unary_parse_says_when_enrichment_crops_are_missing() {
  // This backend holds no such document, so the crop session cannot open it.
  grparse_test::ScopedPdfBackend pdf_backend;
  FormulaPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RoutableDigitalSource>();
      });
  grparse::CollectorTargets targets;
  targets.pdf = inspector_server.target();
  // A reachable peer is enough to turn the enrich leg on; this one does not
  // serve it, which the leg reports and the parse survives.
  targets.derender.target = inspector_server.target();
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "enrichment crop test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("formula.pdf");
  const std::string bytes = "%PDF-formula-crop-fixture";
  source->set_base64_string(grparse::encode_base64(bytes.data(), bytes.size()));
  request.mutable_request()->mutable_options()->set_do_formula_enrichment(true);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(status.ok(), "a missing crop must not fail the parse: " + status.error_message());
  const auto& document = response.response().document().doc();
  const auto missing =
      std::ranges::find_if(document.warnings(), [](const docv1::CollectorWarning& warning) {
        return warning.code() == docv1::WARNING_CODE_ENRICHMENT_CROP_MISSING;
      });
  require(missing != document.warnings().end(),
          "the document says the formula was enriched without its crop");
  require(missing->source().collector() == "grparse-cv",
          "gRParse renders the crops, so the warning is its own");
  require(missing->has_count() && missing->count() == 1,
          "the one warning counts the one formula left without a crop");
  require(!missing->has_page_no() && !missing->has_item_ref(),
          "a document that never opened names no page and no item");
}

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

void verify_streaming_pdf_fast_path_emits_the_collector_document() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(inspector_server.target());
  require(run.status.ok(), "fast-path stream failed: " + run.status.error_message());
  require(run.recognizer_calls == 0, "the streamed fast path must not touch the recognizer");
  require(run.events.size() == 2, "one collector document event, then the complete event");
  require(run.events.at(0).has_collector_document() &&
              run.events.at(0).collector_document().collector() ==
                  pipestream::parse::v1::COLLECTOR_PDF &&
              run.events.at(0).collector_document().document().texts(0).text().base().text() ==
                  "from pdf inspector",
          "the collector document event carries the inspector's fold");
  require(run.events.at(1).has_complete(), "the stream closes with the complete event");
}

// The routed text PDF must stream like a rasterized one: a page event per
// page carrying the collector's items in reading order, before the whole
// document and the terminal event. A stream consumer that only renders
// pages otherwise sees nothing for every text-based PDF.
void verify_streaming_pdf_fast_path_projects_pages() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(inspector_server.target());
  require(run.status.ok(), "paged fast-path stream failed: " + run.status.error_message());
  require(run.recognizer_calls == 0, "the projected fast path must not touch the recognizer");
  require(run.events.size() == 4,
          "two page events, the collector document, then complete; got " +
              std::to_string(run.events.size()));
  for (const auto& event : run.events) {
    require(event.total_pages() == 2, "every event names the projected page count");
  }
  const auto& first = run.events.at(0);
  require(first.has_page() && first.page().page_number() == 1, "page 1 streams first");
  require(first.page().page_meta().size().width() == 612 &&
              first.page().page_meta().page_no() == 1,
          "page metadata comes from the collector's page map");
  require(first.page().texts_size() == 1 &&
              first.page().texts(0).text().base().text() == "from pdf inspector" &&
              first.page().texts(0).text().base().prov(0).bbox().l() == 10,
          "page 1 carries its text with the collector's box");
  require(first.page().text_offsets_size() == 1 &&
              first.page().text_offsets(0).self_ref() == "#/texts/0" &&
              first.page().text_offsets(0).utf_end() == 18 &&
              first.page().text_offsets(0).source() ==
                  pipestream::parse::v1::TEXT_SOURCE_DIGITAL_PDF,
          "text offsets index the collector's digital text");
  require(first.page().body_order_size() == 1 &&
              first.page().body_order(0).ref() == "#/texts/0",
          "page 1 body order names its one item");
  const auto& second = run.events.at(1);
  require(second.has_page() && second.page().page_number() == 2, "page 2 streams second");
  require(second.page().texts_size() == 1 && second.page().pictures_size() == 1 &&
              second.page().tables_size() == 1,
          "page 2 carries its heading, its picture, and the page-less table that follows them");
  require(second.page().text_offsets(0).utf_start() == 18,
          "offsets continue across pages");
  require(second.page().body_order_size() == 3 &&
              second.page().body_order(0).ref() == "#/texts/1" &&
              second.page().body_order(1).ref() == "#/pictures/0" &&
              second.page().body_order(2).ref() == "#/tables/0",
          "page 2 body order follows the body tree");
  require(run.events.at(2).has_collector_document() &&
              run.events.at(2).collector_document().document().texts_size() == 2,
          "the whole document still follows the pages");
  require(run.events.at(3).has_complete(), "the stream closes with the complete event");
}

// One "<field>: <n> kB" line of /proc/self/status, in bytes.
[[maybe_unused]] uint64_t proc_status_bytes(std::string_view field) {
  std::ifstream status("/proc/self/status");
  std::string line;
  while (std::getline(status, line)) {
    if (line.size() > field.size() && line.starts_with(field) && line[field.size()] == ':') {
      return std::stoull(line.substr(field.size() + 1)) * 1024U;
    }
  }
  throw std::runtime_error("no " + std::string(field) + " line in /proc/self/status");
}

// Resets VmHWM to the current resident set (clear_refs value 5, proc(5)),
// so the peak read later belongs to what ran after this call and not to an
// earlier case in the same process.
[[maybe_unused]] void reset_peak_rss() {
  std::ofstream clear_refs("/proc/self/clear_refs");
  clear_refs << "5";
  clear_refs.flush();
  require(clear_refs.good(), "could not reset the peak RSS through /proc/self/clear_refs");
}

constexpr std::size_t kLargePictureImageBytes = 4U << 20U;
constexpr int kLargePictureTexts = 2000;

// A collector Document dominated by one picture: 4 MiB of image bytes on its
// PictureItem.image beside 2,000 short texts. Nothing is placed on a page,
// so the stream carries it as the collector-document event alone.
docv1::Document large_picture_document() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  for (int i = 0; i < kLargePictureTexts; ++i) {
    const std::string ref = std::format("#/texts/{}", i);
    auto* base = document.add_texts()->mutable_text()->mutable_base();
    base->set_self_ref(ref);
    base->mutable_parent()->set_ref("#/body");
    base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    base->set_text(std::format("caption line {}", i));
    base->add_source()->mutable_collector()->set_collector("pdf");
    document.mutable_body()->add_children()->set_ref(ref);
  }
  auto* picture = document.add_pictures();
  picture->set_self_ref("#/pictures/0");
  picture->mutable_parent()->set_ref("#/body");
  picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  picture->mutable_image()->set_mimetype("image/png");
  picture->mutable_image()->set_data(std::string(kLargePictureImageBytes, 'A'));
  document.mutable_body()->add_children()->set_ref("#/pictures/0");
  return document;
}

// The inspector's fast path with large_picture_document(), held open at the
// end so the test can mark where the coordinator's emission of it begins:
// the handler writes the classification, the Document and the trailer,
// says so, and returns only once the test releases it. The collector call
// ends on that return, and the outcome goes straight on to the stream.
class LargeDocumentInspector final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    {
      pdfv1::ParsePdfResponse event;
      event.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_TEXT_BASED);
      event.mutable_info()->set_page_count(1);
      stream->Write(event);
    }
    {
      // Scoped, so this side's copy is gone before the test resets the peak.
      pdfv1::ParsePdfResponse event;
      *event.mutable_document() = large_picture_document();
      stream->Write(event);
    }
    {
      pdfv1::ParsePdfResponse event;
      event.mutable_status();
      stream->Write(event);
    }
    std::unique_lock<std::mutex> lock(mutex_);
    written_ = true;
    changed_.notify_all();
    changed_.wait_for(lock, 20s, [this] { return released_; });
    return grpc::Status::OK;
  }

  bool wait_until_written(std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, limit, [this] { return written_; });
  }

  void release() {
    std::lock_guard<std::mutex> lock(mutex_);
    released_ = true;
    changed_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool written_ = false;
  bool released_ = false;
};

// A collector that still spells a picture's bytes as a base64 data: URI.
class DataUriPictureInspector final : public pdfv1::PdfParseService::Service {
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
    event.mutable_info()->set_page_count(1);
    stream->Write(event);
    docv1::Document document;
    document.mutable_body()->set_self_ref("#/body");
    document.mutable_furniture()->set_self_ref("#/furniture");
    // Body text, or the inspector's reading is not taken at all.
    auto* text = document.add_texts()->mutable_text()->mutable_base();
    text->set_self_ref("#/texts/0");
    text->mutable_parent()->set_ref("#/body");
    text->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    text->set_text("A figure follows.");
    document.mutable_body()->add_children()->set_ref("#/texts/0");
    auto* picture = document.add_pictures();
    picture->set_self_ref("#/pictures/0");
    picture->mutable_parent()->set_ref("#/body");
    picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
    // "\x89PNG\x00\xff" in base64.
    picture->mutable_image()->set_uri("data:image/png;base64,iVBORwD/");
    document.mutable_body()->add_children()->set_ref("#/pictures/0");
    event.Clear();
    *event.mutable_document() = std::move(document);
    stream->Write(event);
    event.Clear();
    event.mutable_status();
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// The stream answers with held image bytes spelled one way, as the unary
// surface does: a collector Document whose picture still carries a base64
// data: URI goes out with the bytes in ImageRef.data and no URI.
void verify_stream_holds_a_collectors_data_uri_image_as_bytes() {
  DataUriPictureInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(inspector_server.target());
  require(run.status.ok(), "data URI picture stream failed: " + run.status.error_message());
  int pictures = 0;
  for (const auto& event : run.events) {
    if (!event.has_collector_document()) continue;
    for (const auto& picture : event.collector_document().document().pictures()) {
      ++pictures;
      require(picture.image().data() == std::string("\x89PNG\x00\xff", 6),
              "the streamed picture holds the data URI's bytes in ImageRef.data, got " +
                  std::to_string(picture.image().data().size()) + " bytes");
      require(picture.image().uri().empty() && picture.image().mimetype() == "image/png",
              "the data URI is gone and its media type rides beside the bytes, got uri '" +
                  picture.image().uri() + "'");
    }
  }
  require(pictures == 1, "the collector's picture reached the stream, got " +
                             std::to_string(pictures));
}

// A collector Document moves into its collector-document event; it is not
// copied. The peak resident set is reset once the coordinator holds the
// collector's Document and read again after the emission (the event built
// and its write serialized), while the client reads nothing: with BDP
// probing off its stream window stays at the 64 KiB default, so the event
// waits on the server side rather than in the client's transport. The
// write's serialized bytes are one Document's worth of growth; a deep copy
// into the event adds a second Document. Measured (CPU image, 8 runs each):
// 1.04-1.05x the serialized size with the move, 2.30-2.32x with the copy.
// An emission can also touch about 2 MB that the process needs only once: as
// the first one in a fresh process it measured up to 1.54x with the move, and
// a CI run reached 1.55x. The 1.9x line sits at least 1.5 MB clear of either.
// Measuring again and taking the least would not do: a later emission can
// reuse memory that an earlier one left, which hid a copy in 1 of 12 runs.
void verify_collector_document_moves_into_its_event() {
  const uint64_t serialized = large_picture_document().ByteSizeLong();
  LargeDocumentInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RoutableDigitalSource>();
      });
  grparse::CollectorTargets targets;
  targets.pdf = inspector_server.target();
  auto transfer_observer = std::make_shared<grparse::CollectorDocumentTransferObserver>();
  std::atomic<int> transfer_observations{0};
#if defined(__SANITIZE_ADDRESS__)
  uint64_t transfer_baseline = 0;
  std::atomic<uint64_t> transfer_growth{0};
  transfer_observer->before_transfer = [&] {
    transfer_baseline = __sanitizer_get_current_allocated_bytes();
  };
#endif
  transfer_observer->after_transfer = [&] {
#if defined(__SANITIZE_ADDRESS__)
    const uint64_t live = __sanitizer_get_current_allocated_bytes();
    transfer_growth.store(live > transfer_baseline ? live - transfer_baseline : 0);
#endif
    ++transfer_observations;
  };
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets),
      grparse::RepairOptions{}, nullptr, transfer_observer);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "large document stream server failed to start");
  grpc::ChannelArguments arguments;
  arguments.SetInt(GRPC_ARG_HTTP2_BDP_PROBE, 0);
  arguments.SetMaxReceiveMessageSize(64 << 20);
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(grpc::CreateCustomChannel(
      "127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials(), arguments));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk chunk;
  chunk.set_document_id("large-picture");
  chunk.set_filename("large-picture.pdf");
  chunk.set_content_type("application/pdf");
  chunk.set_data("%PDF-in-memory");
  chunk.set_complete(true);
  require(stream->Write(chunk), "large document client could not write the source chunk");
  stream->WritesDone();
  require(inspector.wait_until_written(10s), "the inspector never wrote the large document");
#if !defined(__SANITIZE_ADDRESS__)
  // RSS includes serialization, so measure while the unread client's small
  // HTTP/2 window retains the event. The synchronous ASan transfer probe
  // needs neither these timing assumptions nor malloc_trim.
  std::this_thread::sleep_for(300ms);
  malloc_trim(0);
  reset_peak_rss();
  const uint64_t baseline = proc_status_bytes("VmHWM");
#endif
  inspector.release();
#if !defined(__SANITIZE_ADDRESS__)
  std::this_thread::sleep_for(500ms);
  const uint64_t peak = proc_status_bytes("VmHWM");
  const uint64_t growth = peak > baseline ? peak - baseline : 0;
#endif
  int collector_documents = 0;
  int pages = 0;
  int texts = 0;
  std::size_t image_bytes = 0;
  bool complete = false;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_page()) ++pages;
    if (event.has_complete()) complete = true;
    if (event.has_collector_document()) {
      ++collector_documents;
      const auto& document = event.collector_document().document();
      texts = document.texts_size();
      if (document.pictures_size() == 1) image_bytes = document.pictures(0).image().data().size();
    }
  }
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(status.ok(), "large document stream failed: " + status.error_message());
  require(collector_documents == 1 && pages == 0 && complete,
          "a Document placed on no page streams as one collector-document event, then complete");
  require(texts == kLargePictureTexts && image_bytes == kLargePictureImageBytes,
          "the collector-document event carries the whole Document");
  require(transfer_observations.load() == 1, "the collector transfer was observed exactly once");
#if defined(__SANITIZE_ADDRESS__)
  // Sample synchronously at the assignment, before outcome.document can be
  // destroyed. A copy must coexist with its source here; HTTP/2 backpressure
  // and thread scheduling cannot hide it. Serialization has not started yet,
  // so allow only half a Document of incidental allocations, not the 1.9x
  // RSS allowance (which includes serialized transport bytes).
  const uint64_t growth = transfer_growth.load();
  std::println("collector-document transfer: live heap growth {} bytes, Document serialized {} bytes",
               growth, serialized);
  require(growth < serialized / 2,
          std::format("collector transfer allocated {} live bytes, at least half the Document's "
                      "{} serialized bytes: expected a move, not a copy", growth, serialized));
#elif defined(__SANITIZE_THREAD__)
  // TSan's shadow memory inflates RSS, so peak growth is not a move check.
  // The event still has to carry the whole Document; ASan and the
  // unsanitized run keep the allocation and RSS proofs.
  std::println("collector-document emission: peak RSS growth {} bytes, Document serialized {} bytes",
               growth, serialized);
#else
  std::println("collector-document emission: peak RSS growth {} bytes, Document serialized {} bytes",
               growth, serialized);
  require(growth < serialized * 19 / 10,
          std::format("emitting the collector document grew the peak RSS by {} bytes, at least "
                      "1.9x the Document's {} serialized bytes: the Document was copied into its "
                      "event instead of moved", growth, serialized));
#endif
}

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

// The bytes the preview tests send: the fake PDF backend reads them as two
// Letter pages, so the fast path has something to render.
const std::string kTwoPagePdf = "%PDF-two-page-preview-fixture";

void add_two_page_pdf(grparse_test::FakePdfBackend& backend) {
  backend.add_document(kTwoPagePdf, {grparse_test::text_page({"Hello"}),
                                     grparse_test::text_page({"Hello"})});
}

// With previews on, the routed text PDF streams its pages with a rendered
// preview under the boxes, exactly as the CV path does; the whole document
// that follows carries the same previews on its page map.
void verify_streaming_pdf_fast_path_renders_previews() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_two_page_pdf(pdf_backend.backend());
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run =
      run_stream_pdf(inspector_server.target(), /*capture_page_images=*/true, kTwoPagePdf);
  require(run.status.ok(), "preview fast-path stream failed: " + run.status.error_message());
  require(run.recognizer_calls == 0, "previews never touch the recognizer");
  require(run.events.size() == 4, "two pages, the document, complete");
  for (const int index : {0, 1}) {
    const auto& meta = run.events.at(index).page().page_meta();
    require(meta.has_image() && meta.image().mimetype() == "image/png" &&
                meta.image().size().height() > 0,
            "page " + std::to_string(index + 1) + " streams with its preview");
    require(meta.size().width() == 612, "the collector's page size rides beside the preview");
  }
  const auto& document = run.events.at(2).collector_document().document();
  require(document.pages().at(2).has_image(), "the whole document carries the previews too");
  require(pdf_backend.backend().opens() == 1,
          "both streamed pages share one preview session open");
}

// With previews off nothing is rendered: the fast path stays the fast path.
void verify_streaming_pdf_fast_path_skips_previews_when_off() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_two_page_pdf(pdf_backend.backend());
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run =
      run_stream_pdf(inspector_server.target(), /*capture_page_images=*/false, kTwoPagePdf);
  require(run.status.ok(), "stream failed: " + run.status.error_message());
  require(!run.events.at(0).page().page_meta().has_image(), "no preview was asked for");
  require(pdf_backend.backend().render_calls() == 0, "nothing was rendered");
}

// The typed preview failures among `warnings`: what a caller that asked for
// page images reads to learn which ones it did not get.
std::vector<docv1::CollectorWarning> preview_failures(
    const google::protobuf::RepeatedPtrField<docv1::CollectorWarning>& warnings) {
  std::vector<docv1::CollectorWarning> failures;
  for (const docv1::CollectorWarning& warning : warnings) {
    if (warning.code() == docv1::WARNING_CODE_PAGE_PREVIEW_FAILED) failures.push_back(warning);
  }
  return failures;
}

// A unary parse that asked for page images and lost one says which: the
// response is still OK, the pages that rendered keep their images, and the
// document carries a typed warning naming the page that has none.
void verify_unary_pdf_fast_path_names_the_page_without_a_preview() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_two_page_pdf(pdf_backend.backend());
  pdf_backend.backend().fail_renders_of_page(1);
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run =
      run_unary_pdf(inspector_server.target(), /*page_images=*/true, kTwoPagePdf);
  require(run.status.ok(), "a lost preview must not fail the parse: " + run.status.error_message());
  const auto& document = run.response.response().document().doc();
  require(document.pages().at(1).has_image(), "the page that rendered carries its image");
  require(!document.pages().at(2).has_image(), "the page that failed carries none");
  const auto failures = preview_failures(document.warnings());
  require_equal(failures.size(), size_t{1}, "one typed warning for the one missing page image");
  require(failures.front().has_page_no() && failures.front().page_no() == 2,
          "the warning names the page without an image");
  require(failures.front().source().collector() == "pdf",
          "the warning rides the leg whose document lost the image");
  require(!failures.front().message().empty(), "the warning keeps words for a person");
}

// A unary parse whose document could not be opened for rendering at all is
// told once, about the document, instead of once for every page.
void verify_unary_pdf_fast_path_says_when_no_preview_could_be_rendered() {
  grparse_test::ScopedPdfBackend pdf_backend;
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run =
      run_unary_pdf(inspector_server.target(), /*page_images=*/true, kTwoPagePdf);
  require(run.status.ok(), "missing previews must not fail the parse: " +
                               run.status.error_message());
  const auto& document = run.response.response().document().doc();
  require(!document.pages().at(1).has_image() && !document.pages().at(2).has_image(),
          "no page carries an image");
  const auto failures = preview_failures(document.warnings());
  require_equal(failures.size(), size_t{1}, "one typed warning about the document");
  require(!failures.front().has_page_no(), "a document that never opened names no page");
}

// An encrypted PDF the inspector read with the request's password gets its
// page images rendered with the same password.
void verify_unary_pdf_fast_path_renders_previews_of_an_encrypted_pdf() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_two_page_pdf(pdf_backend.backend());
  pdf_backend.backend().require_password(kTwoPagePdf, "open-sesame");
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target(), /*page_images=*/true,
                                        kTwoPagePdf, "open-sesame");
  require(run.status.ok(), "encrypted fast-path parse failed: " + run.status.error_message());
  const auto& document = run.response.response().document().doc();
  require(preview_failures(document.warnings()).empty(),
          "the request's password opens the document for previews");
  require(document.pages().at(1).has_image() && document.pages().at(2).has_image(),
          "both pages of the encrypted document carry their images");
}

// The streamed fast path reports the same loss: the collector document that
// follows the pages carries the typed warning for the page with no preview.
void verify_streaming_pdf_fast_path_names_the_page_without_a_preview() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_two_page_pdf(pdf_backend.backend());
  pdf_backend.backend().fail_renders_of_page(1);
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run =
      run_stream_pdf(inspector_server.target(), /*capture_page_images=*/true, kTwoPagePdf);
  require(run.status.ok(), "a lost preview must not fail the stream: " +
                               run.status.error_message());
  require(run.events.size() == 4, "two pages, the document, complete");
  require(run.events.at(0).page().page_meta().has_image(), "page one streams with its preview");
  require(!run.events.at(1).page().page_meta().has_image(), "page two streams without one");
  const auto& collector_document = run.events.at(2).collector_document();
  const auto failures = preview_failures(collector_document.typed_warnings());
  require_equal(failures.size(), size_t{1}, "one typed warning for the one missing preview");
  require(failures.front().has_page_no() && failures.front().page_no() == 2,
          "the warning names the page without a preview");
  require(collector_document.warnings_size() == collector_document.typed_warnings_size(),
          "the typed warning has its words beside it");
}

// Serves the inspector's page-document contract for a three-page text
// document: each page's markdown, then its slice of the fold, then the
// whole fold and the trailer. After page one's slice it waits until the
// test says the client has read page one, so a gRParse that buffered the
// fast path until the Document arrived would hold page one behind the wait
// and the gate would time out.
class SlicingPdfInspector final : public pdfv1::PdfParseService::Service {
 public:
  // needs_ocr_page: the one page whose own pass asks for recognition, 0
  // for none.
  explicit SlicingPdfInspector(uint32_t needs_ocr_page = 0) : needs_ocr_page_(needs_ocr_page) {}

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

  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    bool page_documents = false;
    while (stream->Read(&request)) {
      if (request.has_options()) page_documents = request.options().emit_page_documents();
    }
    pdfv1::ParsePdfResponse event;
    event.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_TEXT_BASED);
    event.mutable_info()->set_page_count(3);
    stream->Write(event);
    docv1::Document whole;
    whole.mutable_body()->set_self_ref("#/body");
    whole.mutable_furniture()->set_self_ref("#/furniture");
    for (const uint32_t page_no : {1U, 2U, 3U}) {
      const std::string text = "inspector page " + std::to_string(page_no);
      event.Clear();
      event.mutable_page()->set_page_no(page_no);
      event.mutable_page()->set_markdown(text);
      event.mutable_page()->set_needs_ocr(page_no == needs_ocr_page_);
      stream->Write(event);
      docv1::Document slice;
      slice.mutable_body()->set_self_ref("#/body");
      slice.mutable_furniture()->set_self_ref("#/furniture");
      const std::string self_ref = "#/texts/" + std::to_string(page_no - 1);
      auto* base = slice.add_texts()->mutable_text()->mutable_base();
      base->set_self_ref(self_ref);
      base->mutable_parent()->set_ref("#/body");
      base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
      base->set_text(text);
      base->add_prov()->set_page_no(static_cast<int>(page_no));
      slice.mutable_body()->add_children()->set_ref(self_ref);
      auto& page = (*slice.mutable_pages())[static_cast<int>(page_no)];
      page.set_page_no(static_cast<int>(page_no));
      *whole.add_texts() = slice.texts(0);
      whole.mutable_body()->add_children()->set_ref(self_ref);
      (*whole.mutable_pages())[static_cast<int>(page_no)] = page;
      if (page_documents) {
        event.Clear();
        event.mutable_page_document()->set_page_no(page_no);
        *event.mutable_page_document()->mutable_document() = std::move(slice);
        stream->Write(event);
      }
      if (page_no == 1) {
        std::unique_lock<std::mutex> lock(mutex_);
        opened_ = condition_.wait_for(lock, 5s, [this] { return first_page_read_; });
      }
    }
    event.Clear();
    *event.mutable_document() = std::move(whole);
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_pages_extracted(3);
    if (needs_ocr_page_ != 0) {
      event.mutable_status()->add_extraction_ocr_reasons()->set_page(needs_ocr_page_);
    }
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  const uint32_t needs_ocr_page_;
  std::mutex mutex_;
  std::condition_variable condition_;
  bool first_page_read_ = false;
  bool opened_ = false;
};

// A text PDF's fast path streams page by page: page one reaches the client
// while the inspector is still reading page two, every page goes out once
// with continuous offsets, and the whole Document follows the pages
// without projecting them a second time.
void verify_streaming_pdf_fast_path_streams_page_by_page() {
  SlicingPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(
      inspector_server.target(), false, "%PDF-in-memory",
      [&inspector](const pipestream::parse::v1::DocumentStreamEvent& event) {
        if (event.has_page() && event.page().page_number() == 1) inspector.first_page_read();
      });
  require(run.status.ok(), "streamed fast path failed: " + run.status.error_message());
  require(inspector.opened(), "page one must reach the client while the inspector reads on");
  require(run.recognizer_calls == 0, "the fast path never recognizes");
  require(run.events.size() == 5,
          "three page events, the collector document, then complete; got " +
              std::to_string(run.events.size()));
  uint64_t offset = 0;
  for (int index = 0; index < 3; ++index) {
    const auto& event = run.events.at(index);
    require(event.has_page() && event.page().page_number() == index + 1,
            "the inspector's pages stream in order, once each");
    require(event.total_pages() == 3, "every page event names the document's page count");
    require(event.page().texts_size() == 1 &&
                event.page().texts(0).text().base().text() ==
                    "inspector page " + std::to_string(index + 1),
            "each page carries its own slice");
    require(event.page().text_offsets(0).utf_start() == offset, "offsets continue across pages");
    offset = event.page().text_offsets(0).utf_end();
  }
  require(run.events.at(3).has_collector_document() &&
              run.events.at(3).collector_document().document().texts_size() == 3,
          "the whole document follows the pages");
  require(run.events.at(4).has_complete(), "the stream closes with the complete event");
}

// A page whose own pass asks for recognition ends the run: the pages before
// it have already streamed from the text layer, and recognition takes over
// from it with the next page number, the next free refs and the offsets
// where the run left them. The complete event says which pages came from
// where.
void verify_streaming_pdf_hands_the_rest_to_the_cv_path() {
  SlicingPdfInspector inspector(/*needs_ocr_page=*/2);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(
      inspector_server.target(), false, "%PDF-in-memory",
      [&inspector](const pipestream::parse::v1::DocumentStreamEvent& event) {
        if (event.has_page() && event.page().page_number() == 1) inspector.first_page_read();
      });
  require(run.status.ok(), "the handed-over stream failed: " + run.status.error_message());
  require(inspector.opened(), "page one streamed before the inspector finished");
  require(run.events.size() == 4, "three page events then complete; got " +
                                      std::to_string(run.events.size()));
  const auto& first = run.events.at(0).page();
  require(first.page_number() == 1 && first.texts(0).text().base().text() == "inspector page 1",
          "page one is the inspector's");
  require(first.texts(0).text().base().self_ref() == "#/texts/0", "page one keeps its ref");
  const auto& second = run.events.at(1).page();
  require(second.page_number() == 2 && second.texts_size() >= 1, "page two is recognized");
  require(second.texts(0).text().base().self_ref() == "#/texts/1",
          "recognition takes the next free ref");
  require(second.text_offsets(0).utf_start() >= first.text_offsets(0).utf_end(),
          "recognition continues the offsets");
  const auto& third = run.events.at(2).page();
  require(third.page_number() == 3 && third.texts(0).text().base().text() == "native-three",
          "page three reads its embedded layer on the CV path");
  require(run.recognizer_calls == 1, "only the page that asked for it is recognized");
  for (const auto& event : run.events) {
    require(event.total_pages() == 3, "every event names three pages");
  }
  const auto& complete = run.events.back().complete();
  require(std::ranges::any_of(complete.warnings(),
                              [](const std::string& warning) {
                                return warning.find("pages 1-1 streamed") != std::string::npos;
                              }),
          "the complete event says which pages came from the text layer");
  require(complete.typed_warnings_size() == complete.warnings_size(),
          "every warning on the complete event has its typed twin");
  for (int index = 0; index < complete.warnings_size(); ++index) {
    require(complete.typed_warnings(index).message() == complete.warnings(index),
            "the typed twins keep the order and the words");
    require(complete.typed_warnings(index).source().collector() == "grparse-cv",
            "the CV path is the source of the complete event's warnings");
  }
}

const std::string kThreePagePdf = "%PDF-three-page-preview-fixture";

void add_three_page_pdf(grparse_test::FakePdfBackend& backend) {
  backend.add_document(kThreePagePdf,
                       {grparse_test::text_page({"One"}), grparse_test::text_page({"Two"}),
                        grparse_test::text_page({"Three"})});
}

// Pages that stream one by one as the inspector reads them each ask the
// preview session for their own image; a page that gets none is named on
// the collector document that follows the pages.
void verify_streaming_pdf_page_by_page_names_the_page_without_a_preview() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_three_page_pdf(pdf_backend.backend());
  pdf_backend.backend().fail_renders_of_page(1);
  SlicingPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(
      inspector_server.target(), /*capture_page_images=*/true, kThreePagePdf,
      [&inspector](const pipestream::parse::v1::DocumentStreamEvent& event) {
        if (event.has_page() && event.page().page_number() == 1) inspector.first_page_read();
      });
  require(run.status.ok(), "streamed fast path failed: " + run.status.error_message());
  require(run.events.size() == 5, "three page events, the collector document, then complete");
  require(run.events.at(0).page().page_meta().has_image() &&
              !run.events.at(1).page().page_meta().has_image() &&
              run.events.at(2).page().page_meta().has_image(),
          "pages one and three stream with their previews, page two without");
  const auto failures = preview_failures(run.events.at(3).collector_document().typed_warnings());
  require_equal(failures.size(), size_t{1}, "one typed warning for the one missing preview");
  require(failures.front().has_page_no() && failures.front().page_no() == 2,
          "the warning names the page without a preview");
}

// When recognition takes the document over after a streamed run, the run's
// pages are already on the wire and no collector document follows them: a
// preview one of them lost is said on the complete event instead.
void verify_streaming_pdf_handed_to_the_cv_path_keeps_the_preview_warning() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_three_page_pdf(pdf_backend.backend());
  pdf_backend.backend().fail_renders_of_page(0);
  SlicingPdfInspector inspector(/*needs_ocr_page=*/2);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(
      inspector_server.target(), /*capture_page_images=*/true, kThreePagePdf,
      [&inspector](const pipestream::parse::v1::DocumentStreamEvent& event) {
        if (event.has_page() && event.page().page_number() == 1) inspector.first_page_read();
      });
  require(run.status.ok(), "the handed-over stream failed: " + run.status.error_message());
  require(run.events.size() == 4, "three page events then complete; got " +
                                      std::to_string(run.events.size()));
  require(!run.events.at(0).page().page_meta().has_image(),
          "the streamed page whose render failed carries no preview");
  const auto& complete = run.events.back().complete();
  const auto failures = preview_failures(complete.typed_warnings());
  require_equal(failures.size(), size_t{1}, "one typed warning for the one missing preview");
  require(failures.front().has_page_no() && failures.front().page_no() == 1,
          "the warning names the streamed page without a preview");
  require(complete.typed_warnings_size() == complete.warnings_size(),
          "every warning on the complete event keeps its words beside it");
}

// Streams a three-page text document page by page whose whole-document
// repair has work to do: a running header in the top band of every page,
// and a paragraph the page break splits between pages one and two.
class RepairablePdfInspector final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    bool page_documents = false;
    while (stream->Read(&request)) {
      if (request.has_options()) page_documents = request.options().emit_page_documents();
    }
    pdfv1::ParsePdfResponse event;
    event.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_TEXT_BASED);
    event.mutable_info()->set_page_count(3);
    stream->Write(event);
    docv1::Document whole;
    whole.mutable_body()->set_self_ref("#/body");
    whole.mutable_furniture()->set_self_ref("#/furniture");
    const std::vector<std::vector<std::tuple<std::string, double, double>>> lines{
        {{"ACME REPORT", 20, 40}, {"Minutes of the meeting.", 100, 120},
         {"The committee decided that the", 900, 920}},
        {{"ACME REPORT", 20, 40}, {"budget would be approved.", 100, 120}},
        {{"ACME REPORT", 20, 40}, {"Closing remarks.", 300, 320}}};
    for (const uint32_t page_no : {1U, 2U, 3U}) {
      docv1::Document slice;
      slice.mutable_body()->set_self_ref("#/body");
      slice.mutable_furniture()->set_self_ref("#/furniture");
      std::string markdown;
      for (const auto& [text, top, bottom] : lines.at(page_no - 1)) {
        const std::string self_ref = "#/texts/" + std::to_string(whole.texts_size());
        auto* base = slice.add_texts()->mutable_text()->mutable_base();
        base->set_self_ref(self_ref);
        base->mutable_parent()->set_ref("#/body");
        base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
        base->set_content_layer(docv1::CONTENT_LAYER_BODY);
        base->set_text(text);
        base->add_source()->mutable_collector()->set_collector("pdf");
        auto* prov = base->add_prov();
        prov->set_page_no(static_cast<int>(page_no));
        prov->mutable_bbox()->set_l(60);
        prov->mutable_bbox()->set_t(top);
        prov->mutable_bbox()->set_r(740);
        prov->mutable_bbox()->set_b(bottom);
        prov->mutable_bbox()->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
        slice.mutable_body()->add_children()->set_ref(self_ref);
        *whole.add_texts() = *slice.mutable_texts()->rbegin();
        whole.mutable_body()->add_children()->set_ref(self_ref);
        markdown += text + "\n";
      }
      auto& page = (*slice.mutable_pages())[static_cast<int>(page_no)];
      page.set_page_no(static_cast<int>(page_no));
      page.mutable_size()->set_width(800);
      page.mutable_size()->set_height(1000);
      (*whole.mutable_pages())[static_cast<int>(page_no)] = page;
      event.Clear();
      event.mutable_page()->set_page_no(page_no);
      event.mutable_page()->set_markdown(markdown);
      stream->Write(event);
      if (page_documents) {
        event.Clear();
        event.mutable_page_document()->set_page_no(page_no);
        *event.mutable_page_document()->mutable_document() = std::move(slice);
        stream->Write(event);
      }
    }
    event.Clear();
    *event.mutable_document() = std::move(whole);
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_pages_extracted(3);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// The fields page events plus a repair event rebuild.
docv1::Document rebuilt_part(const docv1::Document& document) {
  docv1::Document part;
  *part.mutable_texts() = document.texts();
  *part.mutable_tables() = document.tables();
  *part.mutable_pictures() = document.pictures();
  *part.mutable_groups() = document.groups();
  *part.mutable_body()->mutable_children() = document.body().children();
  *part.mutable_furniture()->mutable_children() = document.furniture().children();
  *part.mutable_pages() = document.pages();
  return part;
}

// Pages that streamed before the repair pass ran are not the repaired
// Document: the repair event says what changed (the header demoted on
// every page, the split paragraph rejoined and the texts after it
// renumbered), so a client folding the pages and applying it holds exactly
// the collector document. With slim_collector_documents the collector
// document drops what the pages rebuild and keeps the rest.
void verify_streamed_pages_plus_repair_rebuild_the_document() {
  RepairablePdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  docv1::Document whole;
  for (const bool slim : {false, true}) {
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, slim);
    require(run.status.ok(), "repairable stream failed: " + run.status.error_message());
    require(run.events.size() == 6,
            "three pages, the repair event, the collector document, then complete; got " +
                std::to_string(run.events.size()));
    grparse::PageFold fold;
    for (int index = 0; index < 3; ++index) {
      require(run.events.at(index).has_page(), "the pages stream first");
      fold.fold(run.events.at(index).page());
    }
    const auto& repair = run.events.at(3);
    require(repair.has_repair() &&
                repair.repair().collector() == pipestream::parse::v1::COLLECTOR_PDF,
            "the repair event follows the pages, naming the pdf collector");
    require(!repair.repair().renamed_refs().empty(),
            "the rejoined paragraph's renumbering travels as renames");
    require(repair.repair().text_count() == 6, "one of seven texts was merged away");
    require(repair.repair().texts_size() < 6, "renumbered-only texts are not resent");
    const auto& collector = run.events.at(4);
    require(collector.has_collector_document(), "the collector document follows the repair");
    require(run.events.at(5).has_complete(), "the stream closes with the complete event");
    docv1::Document rebuilt = fold.document();
    require(grparse::apply_repair_delta(repair.repair(), &rebuilt), "the repair event applies");
    if (!slim) {
      whole = collector.collector_document().document();
      require(whole.furniture().children_size() == 3, "the header is furniture on every page");
    } else {
      require(collector.collector_document().document().texts_size() == 0 &&
                  collector.collector_document().document().pages().empty() &&
                  collector.collector_document().document().body().children_size() == 0,
              "a slim collector document drops what the pages rebuild");
    }
    google::protobuf::util::MessageDifferencer differencer;
    std::string report;
    differencer.ReportDifferencesToString(&report);
    require(differencer.Compare(rebuilt_part(rebuilt), rebuilt_part(whole)),
            "pages plus the repair event rebuild the collector document: " + report);
  }
}

// ---------------------------------------------------------------------------
// Worker-count invariance. One synthetic 24-page scan whose whole-document
// passes all have work to do: section headers at three heights (levels
// cluster over every page's heights at stream end), a running header in
// the top band of every page (demoted by the repair pass), a paragraph a
// page break splits between pages three and four (rejoined, renumbering
// every text after it), a table spanning pages seven and eight and a list
// running from page twelve onto thirteen. Pixel (0, 0) of each raster is
// its page number, so the recognizer and the detector agree on the page.

constexpr int kInvariancePages = 24;
constexpr int kSyntheticWidth = 600;
constexpr int kSyntheticHeight = 800;

struct SyntheticPage {
  std::vector<grparse::OcrLine> lines;
  std::vector<grparse::LayoutRegion> regions;
};

SyntheticPage synthetic_page(int page) {
  static const std::vector<std::string> names{
      "",        "alpha",  "bravo",  "charlie", "delta",   "echo",    "foxtrot",
      "golf",    "hotel",  "india",  "juliett", "kilo",    "lima",    "mike",
      "november", "oscar", "papa",   "quebec",  "romeo",   "sierra",  "tango",
      "uniform", "victor", "whiskey", "xray"};
  const std::string& name = names.at(page);
  SyntheticPage out;
  const auto line = [&out](std::string text, int left, int top, int right, int bottom) {
    out.lines.push_back(
        {std::move(text), {{left, top}, {right, top}, {right, bottom}, {left, bottom}}, 0.9F});
  };
  const auto region = [&out](std::string label, int left, int top, int right, int bottom) {
    out.regions.push_back({std::move(label), 0.9F, left, top, right, bottom});
  };
  line("SYNTHETIC REPORT", 40, 20, 260, 40);
  // Pages that open on a continuation carry no heading above it, and page
  // one none at all (a first-page heading is a title candidate).
  const bool continues_from_before = page == 4 || page == 8 || page == 13;
  if (page != 1 && !continues_from_before) {
    const int height = page % 6 == 2 ? 40 : (page % 2 == 0 ? 28 : 20);
    const std::string kind = height == 40 ? "Survey " : (height == 28 ? "Method " : "Detail ");
    region("section_header", 36, 316, 400, 320 + height + 4);
    line(kind + name, 40, 320, 360, 320 + height);
  }
  region("text", 36, 396, 564, 450);
  line("Findings for " + name + " open the page body and", 40, 400, 540, 420);
  line("close it again on a second line.", 40, 425, 500, 445);
  if (page == 3) {
    region("text", 36, 646, 564, 674);
    line("The committee decided that the", 40, 650, 400, 670);
  }
  if (page == 4) {
    region("text", 36, 116, 564, 144);
    line("budget would be approved by the board.", 40, 120, 520, 140);
  }
  // The table: three rows at the foot of page seven, two more at the head
  // of page eight, the same two columns.
  if (page == 7 || page == 8) {
    const int top = page == 7 ? 500 : 120;
    const int rows = page == 7 ? 3 : 2;
    region("table", 36, top - 4, 564, top + rows * 60);
    for (int row = 0; row < rows; ++row) {
      const std::string id = std::to_string(page * 10 + row);
      const int y = top + row * 60;
      line("Metric " + id, 40, y, 240, y + 20);
      line("Value " + id, 320, y, 520, y + 20);
    }
  }
  // The list: three items at the foot of page twelve, two at the head of
  // page thirteen.
  if (page == 12 || page == 13) {
    const int top = page == 12 ? 520 : 120;
    const int items = page == 12 ? 3 : 2;
    for (int item = 0; item < items; ++item) {
      const int y = top + item * 50;
      region("list_item", 36, y - 4, 564, y + 24);
      line("• point " + names.at(page + item) + " of the running list", 40, y, 500, y + 20);
    }
  }
  return out;
}

class SyntheticSource final : public grparse::PageSource {
 public:
  int page_count() const override { return kInvariancePages; }
  cv::Mat render_page(int page_number) const override {
    return cv::Mat(kSyntheticHeight, kSyntheticWidth, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

// page_scheduler_test's jitter: within each run of eight pages the later
// ones finish first, so completion order is never document order.
class JitteredRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    const int page = image.at<unsigned char>(0, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds((8 - page % 8) * 2));
    return {kSyntheticWidth, kSyntheticHeight, synthetic_page(page).lines};
  }
};

class SyntheticDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat& image) override {
    return synthetic_page(image.at<unsigned char>(0, 0)).regions;
  }
};

// TestServer's shape with the scheduler's three worker pools chosen by the
// caller (GRPARSE_RENDER_WORKERS, GRPARSE_PAGE_WORKERS and
// GRPARSE_ASSEMBLY_WORKERS in a deployment).
class WorkerCountServer final {
 public:
  WorkerCountServer(size_t render_workers, size_t inference_workers, size_t assembly_workers)
      : scheduler_(recognizer_,
                   grparse::PageScheduler::Options{
                       .render_workers = render_workers,
                       .inference_workers = inference_workers,
                       .assembly_workers = assembly_workers,
                       .page_window = 8,
                   },
                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                     return std::make_shared<SyntheticSource>();
                   },
                   &detector_),
        parser_service_(scheduler_,
                        std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{})),
        streaming_service_(scheduler_,
                           std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{})) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(&parser_service_);
    builder.RegisterService(&streaming_service_);
    server_ = builder.BuildAndStart();
    if (!server_ || port_ == 0) throw std::runtime_error("worker-count server failed to start");
  }

  ~WorkerCountServer() {
    server_->Shutdown(std::chrono::system_clock::now() + 2s);
    server_->Wait();
  }

  std::unique_ptr<pipestream::parse::v1::ParseStreamingService::Stub> stub() const {
    return pipestream::parse::v1::ParseStreamingService::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(port_), grpc::InsecureChannelCredentials()));
  }

  std::unique_ptr<pipestream::parse::v1::ParseService::Stub> unary_stub() const {
    return pipestream::parse::v1::ParseService::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(port_), grpc::InsecureChannelCredentials()));
  }

  uint64_t folded_page_events() const { return streaming_service_.folded_page_events(); }

 private:
  JitteredRecognizer recognizer_;
  SyntheticDetector detector_;
  grparse::PageScheduler scheduler_;
  grparse::DocumentParserService parser_service_;
  grparse::DocumentStreamingService streaming_service_;
  std::unique_ptr<grpc::Server> server_;
  int port_ = 0;
};

// What a client holds once the stream ends: the page events folded, the
// complete event's heading levels applied, then the repair event.
docv1::Document fold_events(const StreamRun& run, const std::string& label) {
  require(run.status.ok(), label + ": stream failed: " + run.status.error_message());
  require(!run.events.empty() && run.events.back().has_complete(),
          label + ": the stream closes with the complete event");
  grparse::PageFold fold;
  int pages = 0;
  int repairs = 0;
  for (const auto& event : run.events) {
    if (event.has_page()) {
      require(event.page().page_number() == ++pages, label + ": pages stream in document order");
      fold.fold(event.page());
    } else if (event.has_repair()) {
      ++repairs;
    }
  }
  require(pages == kInvariancePages, label + ": every page streams once");
  require(repairs == 1, label + ": one repair event; got " + std::to_string(repairs));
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

docv1::Document fold_stream(const WorkerCountServer& server, const std::string& label) {
  auto client = server.stub();
  return fold_events(run_chunks(client.get(), {chunk(true)}), label);
}

docv1::Document convert_unary(const WorkerCountServer& server, const std::string& label) {
  auto client = server.unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, unary_request(), &response);
  require(status.ok(), label + ": unary conversion failed: " + status.error_message());
  return response.response().document().doc();
}

// The final_document StreamDocument sends for the unary request, after
// checking the envelopes around it arrive in sequence.
docv1::Document stream_document(const WorkerCountServer& server, const std::string& label) {
  auto client = server.stub();
  const EnvelopeRun run = run_stream_document(client.get(), stream_document_request(unary_request()));
  require(run.status.ok(), label + ": stream failed: " + run.status.error_message());
  require_envelope_order(run, std::nullopt, label);
  require(run.envelopes.size() == 8 && run.envelopes[4].has_final_document(),
          label + ": QUEUED, STARTED, PROCESSING, EXPORTING, final_document, source_outputs, "
                  "source_result, COMPLETED");
  return run.envelopes[4].final_document();
}

// Where two renderings first part, with a little of each side.
std::string first_difference(const std::string& expected, const std::string& actual) {
  const auto mismatch = std::ranges::mismatch(expected, actual);
  const auto at = static_cast<size_t>(mismatch.in1 - expected.begin());
  const size_t from = at > 160 ? at - 160 : 0;
  return std::format("first difference at byte {} of {} vs {}:\n  expected ...{}\n  actual   ...{}",
                     at, expected.size(), actual.size(), expected.substr(from, 320),
                     actual.substr(from, 320));
}

// Proves the synthetic document reaches every whole-document pass the
// comparison is meant to cover, so the identity below is not vacuous.
void require_synthetic_structure(const docv1::Document& document) {
  std::set<int32_t> levels;
  int headers = 0;
  bool rejoined = false;
  for (const auto& text : document.texts()) {
    if (text.has_section_header()) {
      ++headers;
      levels.insert(text.section_header().level());
    }
    if (text.has_text() &&
        text.text().base().text() == "The committee decided that the budget would be approved by the board.") {
      rejoined = true;
    }
  }
  require(headers == kInvariancePages - 4, "one heading on every page that opens fresh");
  require(levels.size() == 3 && !levels.contains(0),
          "three heading heights cluster into three levels; got " + std::to_string(levels.size()));
  require(rejoined, "the paragraph split across pages three and four is rejoined");
  require(document.furniture().children_size() == kInvariancePages,
          "the running header is furniture on every page; got " +
              std::to_string(document.furniture().children_size()));
  std::set<int> table_pages;
  for (const auto& table : document.tables()) {
    for (const auto& prov : table.prov()) table_pages.insert(prov.page_no());
  }
  require(table_pages == std::set<int>{7, 8}, "the table spans pages seven and eight");
  std::set<int> list_pages;
  bool grouped = false;
  for (const auto& group : document.groups()) {
    if (group.label() == docv1::GROUP_LABEL_LIST) grouped = true;
  }
  for (const auto& text : document.texts()) {
    if (!text.has_list_item()) continue;
    for (const auto& prov : text.list_item().base().prov()) list_pages.insert(prov.page_no());
  }
  require(grouped && list_pages == std::set<int>{12, 13},
          "the list runs from page twelve onto thirteen, grouped");
}

// The scheduler's output must not depend on its worker counts or on the
// order pages finish: three worker configurations, each streamed twice
// against the jittered recognizer, fold to byte-identical canonical JSON,
// and to the unary ConvertSource of the same input. Heading levels
// clustered over every page, the ref cursor that spans the stream and the
// reorder buffer are where an interleaving would show.
void verify_stream_is_invariant_under_worker_counts() {
  struct Workers {
    size_t render;
    size_t inference;
    size_t assembly;
  };
  std::optional<std::string> expected;
  std::string expected_label;
  for (const Workers workers : {Workers{1, 1, 1}, Workers{4, 2, 2}, Workers{2, 4, 1}}) {
    WorkerCountServer server(workers.render, workers.inference, workers.assembly);
    const std::string config = std::format("workers ({},{},{})", workers.render, workers.inference,
                                           workers.assembly);
    for (int attempt = 1; attempt <= 2; ++attempt) {
      const std::string label = std::format("{} run {}", config, attempt);
      const docv1::Document streamed = fold_stream(server, label + " stream");
      if (!expected.has_value()) require_synthetic_structure(streamed);
      const std::string stream_json = grparse::render_canonical_json(rebuilt_part(streamed));
      if (!expected.has_value()) {
        expected = stream_json;
        expected_label = label + " stream";
      }
      require(stream_json == *expected, label + " stream differs from " + expected_label + ": " +
                                            first_difference(*expected, stream_json));
      const std::string unary_json =
          grparse::render_canonical_json(rebuilt_part(convert_unary(server, label + " unary")));
      require(unary_json == *expected, label + " unary differs from " + expected_label + ": " +
                                           first_difference(*expected, unary_json));
      const std::string source_stream_json = grparse::render_canonical_json(
          rebuilt_part(stream_document(server, label + " StreamDocument")));
      require(source_stream_json == *expected,
              label + " StreamDocument differs from " + expected_label + ": " +
                  first_difference(*expected, source_stream_json));
    }
  }
}

// DocumentChunk.repair_delta = false: the client folds no page events, so
// the server keeps no fold of them (the service's fold counter does not
// move), computes and sends no repair event, and says so on the complete
// event. Everything else is the stream the default sends: the same page
// events, the repaired collector document, and the complete event's
// heading levels. Unset or true keeps the repair event and the fold.
void verify_repair_delta_opt_out_keeps_no_fold() {
  using Events = std::vector<pipestream::parse::v1::DocumentStreamEvent>;
  const auto count_repairs = [](const Events& events) {
    return std::ranges::count_if(events, [](const auto& event) { return event.has_repair(); });
  };
  const auto pages_of = [](const Events& events) {
    std::vector<pipestream::parse::v1::PageData> pages;
    for (const auto& event : events) {
      if (event.has_page()) pages.push_back(event.page());
    }
    return pages;
  };
  const auto same_pages = [](const std::vector<pipestream::parse::v1::PageData>& left,
                             const std::vector<pipestream::parse::v1::PageData>& right) {
    if (left.size() != right.size()) return false;
    for (size_t index = 0; index < left.size(); ++index) {
      if (!google::protobuf::util::MessageDifferencer::Equals(left[index], right[index])) {
        return false;
      }
    }
    return true;
  };
  const auto levels_of = [](const pipestream::parse::v1::DocumentComplete& complete) {
    return std::map<std::string, int32_t>(complete.section_header_levels().begin(),
                                          complete.section_header_levels().end());
  };
  {
    // The inspector's streamed fast path, whose pages go out before the
    // repair pass rejoins a paragraph and demotes the running header.
    RepairablePdfInspector inspector;
    PdfInspectorServer inspector_server(&inspector);
    for (const std::optional<bool> wanted : {std::optional<bool>{}, std::optional<bool>{true}}) {
      const std::string label = wanted.has_value() ? "repair_delta = true" : "repair_delta unset";
      const StreamPdfRun run =
          run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false, wanted);
      require(run.status.ok(), label + ": stream failed: " + run.status.error_message());
      require(count_repairs(run.events) == 1, label + ": the repair event is sent");
      require(run.folded_page_events == 3, label + ": the server folds the three streamed pages");
      require(run.events.back().has_complete() &&
                  !run.events.back().complete().repair_delta_omitted(),
              label + ": the complete event reports no omission");
    }
    const StreamPdfRun kept = run_stream_pdf(inspector_server.target());
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false, false);
    require(run.status.ok(), "opted-out stream failed: " + run.status.error_message());
    require(run.events.size() == 5,
            "three pages, the collector document, then complete; got " +
                std::to_string(run.events.size()));
    require(count_repairs(run.events) == 0, "an opted-out stream sends no repair event");
    require(run.folded_page_events == 0, "an opted-out stream keeps no fold of its pages");
    require(same_pages(pages_of(run.events), pages_of(kept.events)),
            "the page events are the ones the default stream sends");
    const auto& collector = run.events.at(3);
    require(collector.has_collector_document() &&
                collector.collector_document().document().furniture().children_size() == 3 &&
                collector.collector_document().document().texts_size() == 6,
            "the collector document is still the repaired one");
    require(run.events.at(4).has_complete() && run.events.at(4).complete().repair_delta_omitted(),
            "the complete event records the requested omission");
  }
  {
    // Pages projected from a finished collector Document build no fold
    // either.
    FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
    PdfInspectorServer inspector_server(&inspector);
    const StreamPdfRun kept = run_stream_pdf(inspector_server.target());
    require(kept.status.ok() && kept.folded_page_events == 2,
            "the default projected stream folds its two pages for the delta");
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false, false);
    require(run.status.ok(), "opted-out projected stream failed: " + run.status.error_message());
    require(run.folded_page_events == 0, "an opted-out projected stream folds nothing");
    require(count_repairs(run.events) == 0 && run.events.size() == 4 &&
                run.events.back().has_complete() &&
                run.events.back().complete().repair_delta_omitted(),
            "two pages, the collector document, then the complete event marking the omission");
  }
  {
    // CV pages: the default folds every page and sends what the list
    // grouping and the repair pass changed; the opt-out (resolved from the
    // first chunk that sets it, so a later true does not undo it) keeps
    // neither, while the heading levels still ship.
    WorkerCountServer server(2, 2, 2);
    auto client = server.stub();
    const StreamRun kept = run_chunks(client.get(), {chunk(true)});
    require(kept.status.ok(), "default CV stream failed: " + kept.status.error_message());
    require(count_repairs(kept.events) == 1, "the default CV stream sends its repair event");
    require(server.folded_page_events() == kInvariancePages,
            "the default CV stream folds every page; got " +
                std::to_string(server.folded_page_events()));
    require(!kept.events.empty() && kept.events.back().has_complete() &&
                !kept.events.back().complete().repair_delta_omitted(),
            "the default reports no omission");
    auto first = chunk(false);
    first.set_repair_delta(false);
    auto last = chunk(true);
    last.set_repair_delta(true);
    const StreamRun run = run_chunks(client.get(), {first, last});
    require(run.status.ok(), "opted-out CV stream failed: " + run.status.error_message());
    require(count_repairs(run.events) == 0, "the opted-out CV stream sends no repair event");
    require(server.folded_page_events() == kInvariancePages,
            "the opted-out CV stream folds no page; the counter moved to " +
                std::to_string(server.folded_page_events()));
    require(pages_of(run.events).size() == static_cast<size_t>(kInvariancePages),
            "every CV page still streams");
    require(!run.events.empty() && run.events.back().has_complete(),
            "the opted-out CV stream closes with the complete event");
    const auto& complete = run.events.back().complete();
    require(complete.repair_delta_omitted(), "the complete event records the omission");
    std::set<int32_t> levels;
    for (const auto& [_, level] : complete.section_header_levels()) levels.insert(level);
    require(complete.section_header_levels_size() == kInvariancePages - 4 && levels.size() == 3,
            "the heading levels still ship with the complete event; got " +
                std::to_string(complete.section_header_levels_size()));
    require(levels_of(complete) == levels_of(kept.events.back().complete()),
            "the levels match the default stream's");
  }
}

// The structural rules reach the CV path, whose pages stream with no
// collector Document behind them. The synthetic scan's running header is
// demoted into the furniture tree, which docling-core's rules call
// deprecated, so the same bytes break a rule on both surfaces: REPORT puts
// on the complete event exactly the findings ConvertSource returns (and the
// library computes on the document a client folds from the stream), ENFORCE
// ends the stream with ConvertSource's status, and a rule filter the
// document passes lets it through. repair_delta = false changes none of
// that: the check needs the folded pages, so only the repair event goes.
void verify_structure_validation_reaches_cv_pages() {
  namespace parsev1 = pipestream::parse::v1;
  WorkerCountServer server(2, 2, 2);
  const auto convert = [&server](parsev1::StructureValidation validation,
                                 parsev1::ConvertSourceResponse* response) {
    auto client = server.unary_stub();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 20s);
    parsev1::ConvertSourceRequest request;
    const std::string bytes = chunk(true).data();
    auto* source = request.mutable_request()->add_sources()->mutable_file();
    source->set_filename(chunk(true).filename());
    source->set_base64_string(grparse::encode_base64(bytes.data(), bytes.size()));
    request.mutable_request()->mutable_options()->set_structure_validation(validation);
    return client->ConvertSource(&context, request, response);
  };
  // What ENFORCE says after the surface's own name.
  const auto verdict = [](const grpc::Status& status) {
    const size_t at = status.error_message().find(": the document breaks");
    return at == std::string::npos ? std::string() : status.error_message().substr(at);
  };
  using Findings = google::protobuf::RepeatedPtrField<parsev1::StructureFinding>;
  const auto same_findings = [](const Findings& left, const Findings& right) {
    if (left.size() != right.size()) return false;
    for (int index = 0; index < left.size(); ++index) {
      if (!same_message(left.Get(index), right.Get(index))) return false;
    }
    return true;
  };

  parsev1::ConvertSourceResponse unary_report;
  const grpc::Status reported = convert(parsev1::STRUCTURE_VALIDATION_REPORT, &unary_report);
  require(reported.ok(), "unary REPORT failed: " + reported.error_message());
  const Findings& expected = unary_report.response().structure_findings();
  require(std::ranges::any_of(expected,
                              [](const auto& finding) {
                                return finding.rule() ==
                                       parsev1::STRUCTURE_RULE_DEPRECATED_FURNITURE_TREE;
                              }),
          "the scan's demoted running header breaks the furniture rule on the unary surface");
  parsev1::ConvertSourceResponse unary_enforce;
  const grpc::Status unary_enforced =
      convert(parsev1::STRUCTURE_VALIDATION_ENFORCE, &unary_enforce);
  require(unary_enforced.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
              !verdict(unary_enforced).empty(),
          "unary ENFORCE fails on the same bytes: " + unary_enforced.error_message());

  auto client = server.stub();
  for (const bool repair_delta : {true, false}) {
    const std::string label = repair_delta ? "repair_delta on" : "repair_delta off";
    auto report = chunk(true);
    report.set_structure_validation(parsev1::STRUCTURE_VALIDATION_REPORT);
    if (!repair_delta) report.set_repair_delta(false);
    const StreamRun run = run_chunks(client.get(), {report});
    require(run.status.ok(), label + ": REPORT stream failed: " + run.status.error_message());
    require(!run.events.empty() && run.events.back().has_complete(),
            label + ": the REPORT stream closes with the complete event");
    const Findings& streamed = run.events.back().complete().structure_findings();
    require(same_findings(streamed, expected),
            label + ": the complete event carries the findings ConvertSource returns; got " +
                std::to_string(streamed.size()) + " of " + std::to_string(expected.size()));
    const auto repairs = std::ranges::count_if(
        run.events, [](const auto& event) { return event.has_repair(); });
    require(repairs == (repair_delta ? 1 : 0), label + ": the repair event follows repair_delta");
    if (repair_delta) {
      require(wire_findings(streamed) == local_findings(fold_events(run, label)),
              "the findings are those of the document the stream folds to");
    }

    auto enforce = chunk(true);
    enforce.set_structure_validation(parsev1::STRUCTURE_VALIDATION_ENFORCE);
    if (!repair_delta) enforce.set_repair_delta(false);
    const StreamRun enforced = run_chunks(client.get(), {enforce});
    require(enforced.status.error_code() == grpc::StatusCode::FAILED_PRECONDITION,
            label + ": ENFORCE fails the stream FAILED_PRECONDITION; got code " +
                std::to_string(enforced.status.error_code()) + " " +
                enforced.status.error_message());
    require(enforced.status.error_message().starts_with("StreamProcessDocument: ") &&
                verdict(enforced.status) == verdict(unary_enforced),
            label + ": the stream's status lists what ConvertSource's does: " +
                enforced.status.error_message());
    require(std::ranges::none_of(enforced.events,
                                 [](const auto& event) { return event.has_complete(); }),
            label + ": a failed check sends no complete event");

    // A rule the document does not break: ENFORCE has nothing to refuse.
    auto filtered = chunk(true);
    filtered.set_structure_validation(parsev1::STRUCTURE_VALIDATION_ENFORCE);
    filtered.add_structure_validation_rules(parsev1::STRUCTURE_RULE_PARENT_MISSING);
    if (!repair_delta) filtered.set_repair_delta(false);
    const StreamRun passed = run_chunks(client.get(), {filtered});
    require(passed.status.ok() && !passed.events.empty() && passed.events.back().has_complete() &&
                passed.events.back().complete().structure_findings().empty(),
            label + ": ENFORCE on a rule the document keeps passes: " +
                passed.status.error_message());
  }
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

// The steps DocumentComplete.omitted_steps names, in wire order.
std::vector<pipestream::parse::v1::StreamOmittedStep> omitted_steps(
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
docv1::Document rebuild_streamed_pdf(const StreamPdfRun& run, const std::string& label) {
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

// A Document's form subtree in one comparable string: every field region
// and field item, and under each item the text its children name, so two
// documents compare equal only when the fields, their keys and their values
// agree.
std::string form_subtree(const docv1::Document& document) {
  const auto text_at = [&document](const std::string& ref) -> std::string {
    constexpr std::string_view prefix = "#/texts/";
    if (!ref.starts_with(prefix)) return ref;
    const int index = std::atoi(ref.c_str() + prefix.size());
    if (index < 0 || index >= document.texts_size()) return ref + " (no such text)";
    return document.texts(index).ShortDebugString();
  };
  std::string out;
  for (const auto& region : document.field_regions()) {
    out += "region " + region.ShortDebugString() + "\n";
  }
  for (const auto& item : document.field_items()) {
    out += "item " + item.ShortDebugString() + "\n";
    for (const auto& child : item.children()) out += "  " + text_at(child.ref()) + "\n";
  }
  return out;
}

// One routed PDF through both surfaces: the inspector classifies it for the
// CV path, and a PDF backend reads one AcroForm widget in it. What
// ConvertSource puts on the Document beside the CV path's items (the
// inspector's source metadata, the route's typed warning) must reach the
// stream's reader as the same typed data on the complete event, and the
// widget must reach it as the same field item, in the repair event that
// brings the folded pages up to the whole document. Both routes are
// covered: the one settled by the inspector's trailer, and the one the
// info event settles while the inspector still reads.
void verify_streamed_cv_route_carries_what_the_unary_route_does() {
  grparse_test::ScopedPdfBackend pdf_backend;
  grparse_test::FakePdfPage form_page = grparse_test::text_page({"Form"});
  grparse_test::pdfv1::FormField field;
  field.set_kind(grparse_test::pdfv1::FORM_FIELD_KIND_TEXT);
  field.set_name("customer_name");
  field.set_value("Jordan Example");
  field.mutable_rect()->set_x0(300);
  field.mutable_rect()->set_y0(300);
  field.mutable_rect()->set_x1(450);
  field.mutable_rect()->set_y1(320);
  form_page.form_fields.push_back(field);
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {form_page, grparse_test::text_page({"Two"}), grparse_test::text_page({"Three"})});

  for (const bool settled_on_info : {false, true}) {
    const std::string route =
        settled_on_info ? "route settled on the info event" : "route settled on the trailer";
    FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
    // A recommendation that gives no reason covers the whole document, so
    // the stream submits the CV run before the inspector's trailer.
    if (settled_on_info) inspector.set_ocr_recommended(true);
    PdfInspectorServer inspector_server(&inspector);
    const UnaryPdfRun unary = run_unary_pdf(inspector_server.target());
    require(unary.status.ok(), route + ": unary parse failed: " + unary.status.error_message());
    const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
    require(stream.status.ok(), route + ": stream failed: " + stream.status.error_message());
    require_equal(stream.recognizer_calls, unary.recognizer_calls,
                  route + ": both surfaces recognize the same pages");
    require(!stream.events.empty() && stream.events.back().has_complete(),
            route + ": the stream closes with the complete event");
    for (const auto& event : stream.events) {
      require(!event.has_collector_document(),
              route + ": no collector document stands for the CV pages");
    }
    const docv1::Document& document = unary.response.response().document().doc();
    const auto& complete = stream.events.back().complete();

    require(document.source_meta().language() == "fr-FR",
            route + ": the unary Document takes the inspector's source metadata");
    require(complete.has_source_meta(),
            route + ": the complete event carries the inspector's source metadata");
    require_equal(complete.source_meta().ShortDebugString(),
                  document.source_meta().ShortDebugString(),
                  route + ": the stream's source metadata is the unary Document's");

    require(std::ranges::any_of(document.warnings(),
                                [](const docv1::CollectorWarning& warning) {
                                  return warning.code() == docv1::WARNING_CODE_ROUTED_TO_CV;
                                }),
            route + ": the unary Document says the inspector routed it to the CV path");
    require_equal(complete.typed_warnings_size(), document.warnings_size(),
                  route + ": the complete event carries as many typed warnings as the unary "
                          "Document");
    require_equal(complete.warnings_size(), complete.typed_warnings_size(),
                  route + ": the string list stays in step with the typed one");
    for (int index = 0; index < document.warnings_size(); ++index) {
      // The one field that differs by design is the source: the unary
      // Document files a routed leg's warnings under the planned collector
      // (pdf), the complete event files all of its warnings under the CV
      // collector whose pages it closes.
      docv1::CollectorWarning expected = document.warnings(index);
      require_equal(expected.source().collector(), "pdf",
                    route + ": the unary Document files the routed leg's warnings under pdf");
      expected.mutable_source()->set_collector("grparse-cv");
      require_equal(complete.typed_warnings(index).ShortDebugString(),
                    expected.ShortDebugString(),
                    route + ": typed warning " + std::to_string(index) +
                        " is the unary Document's, code and message included");
      require_equal(complete.warnings(index), document.warnings(index).message(),
                    route + ": the string list carries the same message");
    }

    require_equal(document.field_items_size(), 1,
                  route + ": the unary Document holds the AcroForm widget");
    const docv1::Document streamed = rebuild_streamed_pdf(stream, route);
    require_equal(streamed.field_items_size(), 1,
                  route + ": the stream delivers the AcroForm widget as a field item");
    require_equal(form_subtree(streamed), form_subtree(document),
                  route + ": the streamed form subtree is the unary Document's");
    require(std::ranges::any_of(streamed.body().children(),
                                [&streamed](const docv1::RefItem& child) {
                                  return child.ref() == streamed.field_regions(0).self_ref();
                                }),
            route + ": the field region sits in the streamed body");
    require(omitted_steps(complete).empty(),
            route + ": the stream ran the widget step, so it names no step it left out");

    // A client that opts out of the repair event has nothing that could
    // carry a field item, so for it the step is still named as left out.
    const StreamPdfRun without_delta = run_stream_pdf(
        inspector_server.target(), false, "%PDF-in-memory", {}, false, /*repair_delta=*/false);
    require(without_delta.status.ok(),
            route + ": stream without the repair event failed: " +
                without_delta.status.error_message());
    require(omitted_steps(without_delta.events.back().complete()) ==
                std::vector{pipestream::parse::v1::STREAM_OMITTED_STEP_FORM_FIELDS},
            route + ": without the repair event the widget step is named as left out");
  }
}

bool warning_contains(const docv1::Document& document, std::string_view needle) {
  return std::ranges::any_of(document.warnings(), [&](const docv1::CollectorWarning& warning) {
    return warning.message().contains(needle);
  });
}

bool complete_warning_contains(const pipestream::parse::v1::DocumentComplete& complete,
                               std::string_view needle) {
  return std::ranges::any_of(complete.warnings(),
                             [&](const std::string& warning) { return warning.contains(needle); });
}

grparse_test::FakePdfPage cropped_text_page(const std::vector<std::string>& lines) {
  grparse_test::FakePdfPage page = grparse_test::text_page(lines);
  page.crop_box = std::vector<double>{36.0, 36.0, 576.0, 756.0};
  return page;
}

grparse_test::FakePdfCatalog backend_catalog_fixture() {
  grparse_test::FakePdfCatalog catalog;
  catalog.meta.emplace();
  catalog.meta->set_title("BackendTitle");
  catalog.meta->set_pdf_version("1.7");
  grparse_test::pdfv1::OutlineNode node;
  node.set_title("Intro");
  node.mutable_destination()->set_page_index(0);
  catalog.outline.push_back(node);
  return catalog;
}

void register_three_cropped_pages(grparse_test::ScopedPdfBackend& pdf_backend) {
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {cropped_text_page({"One"}), cropped_text_page({"Two"}), cropped_text_page({"Three"})});
  pdf_backend.backend().add_catalog("%PDF-in-memory", backend_catalog_fixture());
}

// pdf-inspector already folded the catalog, so ConvertSource must not ask
// the PDF backend for the same families. A backend catalog with a distinct
// title would fill that empty field if the unary path still dialed it.
void verify_unary_inspector_catalog_skips_the_backend() {
  grparse_test::ScopedPdfBackend pdf_backend;
  register_three_cropped_pages(pdf_backend);
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target());
  require(unary.status.ok(), "unary parse with inspector catalog failed: " +
                                 unary.status.error_message());
  const docv1::Document& document = unary.response.response().document().doc();
  require(document.source_meta().language() == "fr-FR",
          "the unary Document takes the inspector's source metadata");
  require(document.source_meta().title() != "BackendTitle",
          "the unary Document does not take the backend catalog when the inspector supplied one");
  require(!warning_contains(document, "PDF catalog not read"),
          "skipping the backend catalog read leaves no catalog warning");
}

// With no inspector, ConvertSource still fills catalog fields from the PDF
// backend.
void verify_unary_backend_catalog_fills_when_no_inspector_ran() {
  grparse_test::ScopedPdfBackend pdf_backend;
  register_three_cropped_pages(pdf_backend);
  const UnaryPdfRun unary = run_unary_pdf("");
  require(unary.status.ok(),
          "unary parse without an inspector failed: " + unary.status.error_message());
  const docv1::Document& document = unary.response.response().document().doc();
  require_equal(document.source_meta().title(), std::string("BackendTitle"),
                "the unary Document takes the backend catalog title");
  require_equal(document.outline_size(), 1, "the unary Document takes the backend outline");
  require_equal(document.outline(0).title(), std::string("Intro"),
                "the backend outline title lands on the Document");
  require(document.pages().contains(1) && document.pages().at(1).has_media_size(),
          "the backend media size lands on the CV page");
}

// Streamed CV pages take the backend catalog when no inspector supplied
// one: page events carry media_size, the complete event carries the title,
// and the rebuilt pages keep the media size. Outline stays off the stream:
// DocumentComplete has no outline field, and the repair delta does not
// carry one.
void verify_streamed_backend_catalog_lands_on_pages() {
  grparse_test::ScopedPdfBackend pdf_backend;
  register_three_cropped_pages(pdf_backend);
  const StreamPdfRun stream = run_stream_pdf("");
  require(stream.status.ok(),
          "stream without an inspector failed: " + stream.status.error_message());
  require(!stream.events.empty() && stream.events.back().has_complete(),
          "the stream closes with the complete event");
  bool page_had_media = false;
  for (const auto& event : stream.events) {
    if (event.has_page() && event.page().page_meta().has_media_size()) page_had_media = true;
  }
  require(page_had_media,
          "a streamed page event carries the backend media size once the catalog answered");
  const auto& complete = stream.events.back().complete();
  require(complete.has_source_meta(), "the complete event carries the backend source metadata");
  require_equal(complete.source_meta().title(), std::string("BackendTitle"),
                "the complete event's source metadata is the backend catalog's");
  const docv1::Document streamed = rebuild_streamed_pdf(stream, "backend catalog");
  require(streamed.pages().contains(1) && streamed.pages().at(1).has_media_size(),
          "the rebuilt page keeps the backend media size");
}

// A client that opts out of the repair event leaves the stream with no
// fold. Catalog warnings from a backend that refused the families still
// have to reach the complete event.
void verify_stream_without_repair_keeps_catalog_warnings() {
  grparse_test::ScopedPdfBackend pdf_backend;
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {grparse_test::text_page({"One"}), grparse_test::text_page({"Two"}),
       grparse_test::text_page({"Three"})});
  pdf_backend.backend().refuse_catalog_reads();
  // Repeat: the catalog part used to be counted after CV submit, and a
  // fast finish with the repair event off could close the stream first.
  for (int attempt = 0; attempt < 12; ++attempt) {
    const StreamPdfRun stream =
        run_stream_pdf("", false, "%PDF-in-memory", {}, false, /*repair_delta=*/false);
    require(stream.status.ok(), "stream without the repair event failed: " +
                                    stream.status.error_message());
    require(!stream.events.empty() && stream.events.back().has_complete(),
            "the stream closes with the complete event");
    require(complete_warning_contains(stream.events.back().complete(), "PDF catalog not read"),
            "the complete event keeps the catalog warning when the fold is empty");
  }
}

// The inspector's trailer can arrive after CV pages have already gone out.
// Those page events cannot carry labels the inspector had not yet folded;
// the repair event still has to put the labels on the rebuilt Document.
// Page events that leave after note_cv_route records the catalog carry the
// labels themselves.
void verify_submitted_early_still_carries_inspector_page_labels() {
  grparse_test::ScopedPdfBackend pdf_backend;
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {grparse_test::text_page({"One"}), grparse_test::text_page({"Two"}),
       grparse_test::text_page({"Three"})});
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  inspector.set_ocr_recommended(true);
  inspector.set_trailer_delay(1s);
  inspector.set_page_labels(true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "early CV stream failed: " + stream.status.error_message());
  const docv1::Document streamed = rebuild_streamed_pdf(stream, "early inspector catalog");
  require(streamed.pages().contains(1) && streamed.pages().at(1).page_label() == "i",
          "the rebuilt first page keeps the inspector page label");
  require(streamed.pages().contains(2) && streamed.pages().at(2).page_label() == "ii",
          "the rebuilt second page keeps the inspector page label");
}

// When the route settles on the trailer, note_cv_route records the
// inspector catalog before any CV page is assembled, so every page event
// carries the labels.
void verify_streamed_inspector_page_labels_land_on_page_events() {
  grparse_test::ScopedPdfBackend pdf_backend;
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {grparse_test::text_page({"One"}), grparse_test::text_page({"Two"}),
       grparse_test::text_page({"Three"})});
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  inspector.set_page_labels(true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "trailer-settled CV stream failed: " + stream.status.error_message());
  int labelled = 0;
  for (const auto& event : stream.events) {
    if (!event.has_page()) continue;
    require(event.page().page_meta().page_label() ==
                (event.page().page_number() == 1   ? "i"
                 : event.page().page_number() == 2 ? "ii"
                                                   : "iii"),
            "page event " + std::to_string(event.page().page_number()) +
                " carries the inspector page label");
    ++labelled;
  }
  require(labelled == 3, "every CV page event carried a page label");
}

// A PDF whose inspector is down is read by the CV path on both surfaces.
// The unary Document says so with a typed warning. The stream must say it
// too, in the same words, beside the failure entry it already carries: a
// client that reads warnings to learn how a document was read does not
// look in collector_failures.
void verify_streamed_pdf_fallback_is_a_typed_warning() {
  FailingPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target());
  require(unary.status.ok(), "unary parse with a down inspector failed: " +
                                 unary.status.error_message());
  const auto& unary_warnings = unary.response.response().document().doc().warnings();
  const auto fallback = [](const docv1::CollectorWarning& warning) {
    return warning.code() == docv1::WARNING_CODE_COLLECTOR_FALLBACK;
  };
  const auto said = std::ranges::find_if(unary_warnings, fallback);
  require(said != unary_warnings.end(), "the unary Document carries the typed fallback warning");

  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "stream with a down inspector failed: " +
                                  stream.status.error_message());
  require(!stream.events.empty() && stream.events.back().has_complete(),
          "the stream closes with the complete event");
  const auto& complete = stream.events.back().complete();
  require_equal(complete.collector_failures_size(), 1,
                "the complete event still names the failed inspector");
  const auto typed = std::ranges::find_if(complete.typed_warnings(), fallback);
  require(typed != complete.typed_warnings().end(),
          "the complete event carries the typed fallback warning");
  require_equal(typed->message(), said->message(),
                "the stream states the fallback in the unary Document's words");
  require_equal(complete.warnings_size(), complete.typed_warnings_size(),
                "the string list stays in step with the typed one");
  require(std::ranges::find(complete.warnings(), said->message()) != complete.warnings().end(),
          "the string list carries the same message");
}

// The stream starts the CV run on an info event that recommends OCR for
// the whole document, before the inspector has finished. An inspector that
// then fails is a failure entry, and it must be a typed warning too: the
// pages were read without the inspector's result.
void verify_inspector_failure_after_an_early_cv_start_is_a_typed_warning() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  inspector.set_ocr_recommended(true);
  inspector.fail_after_info();
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "stream whose inspector died failed: " +
                                  stream.status.error_message());
  require(!stream.events.empty() && stream.events.back().has_complete(),
          "the stream closes with the complete event");
  const auto& complete = stream.events.back().complete();
  require_equal(complete.collector_failures_size(), 1,
                "the complete event names the failed inspector");
  const auto typed = std::ranges::find_if(
      complete.typed_warnings(), [](const docv1::CollectorWarning& warning) {
        return warning.code() == docv1::WARNING_CODE_COLLECTOR_FALLBACK;
      });
  require(typed != complete.typed_warnings().end(),
          "the complete event carries the typed fallback warning");
  require(typed->message().contains("inspector died after its info event") &&
              typed->message().contains("already reading the document"),
          "it says what failed and that recognition had already started: " + typed->message());
  require_equal(complete.warnings_size(), complete.typed_warnings_size(),
                "the string list stays in step with the typed one");
}

// Document.claims is the unary merge's record of each collector's
// document-level account, kept because the merge resolves between them.
// The stream merges nothing, so it carries no claim list; what each claim
// of a CV-read PDF holds is on the complete event under the same
// attribution: the service's own origin, and the inspector's source
// metadata with every field naming the collector the claim names.
void verify_stream_carries_what_the_unary_claims_hold() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target());
  require(unary.status.ok(), "unary parse failed: " + unary.status.error_message());
  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "stream failed: " + stream.status.error_message());
  require(!stream.events.empty() && stream.events.back().has_complete(),
          "the stream closes with the complete event");
  const docv1::Document& document = unary.response.response().document().doc();
  const auto& complete = stream.events.back().complete();

  int source_meta_claims = 0;
  int origin_claims = 0;
  for (const docv1::CollectorClaim& claim : document.claims()) {
    const std::string who = claim.source().collector();
    require(claim.page_styles_size() == 0 && !claim.has_email() && !claim.has_media(),
            "a CV-read PDF's claims hold an origin or source metadata only: " + who);
    if (claim.has_source_meta()) {
      ++source_meta_claims;
      docv1::DocumentMeta streamed = complete.source_meta();
      require(streamed.field_sources_size() > 0,
              "the stream attributes the source metadata field by field");
      for (const docv1::FieldSource& field : streamed.field_sources()) {
        require_equal(field.source().collector(), who,
                      "source_meta." + field.field() + " names the collector the claim names");
      }
      streamed.clear_field_sources();
      require_equal(streamed.ShortDebugString(), claim.source_meta().ShortDebugString(),
                    "the complete event's source metadata is the claim's account");
    }
    if (claim.has_origin()) {
      ++origin_claims;
      require_equal(who, std::string("grparse"), "the only origin claim is the service's own");
      require_equal(complete.origin().filename(), claim.origin().filename(),
                    "the complete event's origin names the claim's file");
      require(complete.origin().binary_hash() == claim.origin().binary_hash(),
              "the complete event's origin carries the claim's content hash");
    }
  }
  require_equal(source_meta_claims, 1, "the unary Document holds the inspector's one claim");
  require_equal(origin_claims, 1, "the unary Document holds the service's one claim");
}

// The inspector's fast path: the PDF's collector Document carries the form
// subtree ConvertSource builds, and a client that folds the pages gets the
// same from the repair event.
void verify_streamed_fast_path_carries_the_form_fields() {
  grparse_test::ScopedPdfBackend pdf_backend;
  grparse_test::FakePdfPage form_page = grparse_test::text_page({"Form"});
  grparse_test::pdfv1::FormField field;
  field.set_kind(grparse_test::pdfv1::FORM_FIELD_KIND_TEXT);
  field.set_name("customer_name");
  field.set_value("Jordan Example");
  field.mutable_rect()->set_x0(300);
  field.mutable_rect()->set_y0(300);
  field.mutable_rect()->set_x1(450);
  field.mutable_rect()->set_y1(320);
  form_page.form_fields.push_back(field);
  pdf_backend.backend().add_document(
      "%PDF-in-memory",
      {form_page, grparse_test::text_page({"Two"}), grparse_test::text_page({"Three"})});

  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target());
  require(unary.status.ok(), "fast path: unary parse failed: " + unary.status.error_message());
  const docv1::Document& document = unary.response.response().document().doc();
  require_equal(document.field_items_size(), 1,
                "fast path: the unary Document holds the AcroForm widget");

  const StreamPdfRun stream = run_stream_pdf(inspector_server.target());
  require(stream.status.ok(), "fast path: stream failed: " + stream.status.error_message());
  const docv1::Document* whole = nullptr;
  for (const auto& event : stream.events) {
    if (event.has_collector_document()) whole = &event.collector_document().document();
  }
  require(whole != nullptr, "fast path: the text PDF's collector Document streams");
  require_equal(form_subtree(*whole), form_subtree(document),
                "fast path: the collector Document's form subtree is the unary Document's");
  const docv1::Document streamed = rebuild_streamed_pdf(stream, "fast path");
  require_equal(form_subtree(streamed), form_subtree(document),
                "fast path: the folded pages and the repair event rebuild the same form subtree");
  require(omitted_steps(stream.events.back().complete()).empty(),
          "fast path: the stream ran the widget step");

  // Slimmed, the collector Document leaves the form subtree to the repair
  // event with everything else the events rebuild.
  const StreamPdfRun slim = run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory",
                                           {}, /*slim_collector_documents=*/true);
  require(slim.status.ok(), "fast path, slim: stream failed: " + slim.status.error_message());
  require_equal(form_subtree(rebuild_streamed_pdf(slim, "fast path, slim")),
                form_subtree(document),
                "fast path, slim: the events alone rebuild the form subtree");
}

// A small real PNG: the pixels of the chart the enrichment tests send.
std::string chart_png() {
  std::vector<unsigned char> png;
  require(cv::imencode(".png", cv::Mat(8, 8, CV_8UC3, cv::Scalar(40, 90, 200)), png),
          "the chart fixture encodes");
  return std::string(png.begin(), png.end());
}

// The enrichment peer: answers every picture it is sent with one chart
// table, and counts its calls.
class ChartTableEnrichService final : public ai::pipestream::enrich::v1::EnrichService::Service {
 public:
  grpc::Status EnrichDocument(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::enrich::v1::EnrichDocumentResponse,
                               ai::pipestream::enrich::v1::EnrichDocumentRequest>* stream)
      override {
    calls_.fetch_add(1);
    std::vector<std::string> refs;
    ai::pipestream::enrich::v1::EnrichDocumentRequest request;
    while (stream->Read(&request)) {
      if (request.has_image()) refs.push_back(request.image().self_ref());
    }
    ai::pipestream::enrich::v1::EnrichDocumentResponse event;
    event.mutable_started()->set_chart_extractions(static_cast<uint32_t>(refs.size()));
    stream->Write(event);
    for (const std::string& ref : refs) {
      event.Clear();
      auto* annotation = event.mutable_annotation();
      annotation->set_self_ref(ref);
      annotation->set_model("chart-vlm");
      auto* chart = annotation->mutable_chart_table();
      chart->set_title("Revenue by region");
      const char* texts[2][2] = {{"Region", "Q1"}, {"North", "120"}};
      for (int row = 0; row < 2; ++row) {
        for (int column = 0; column < 2; ++column) {
          auto* cell = chart->mutable_table()->add_table_cells();
          cell->set_start_row_offset_idx(row);
          cell->set_end_row_offset_idx(row + 1);
          cell->set_start_col_offset_idx(column);
          cell->set_end_col_offset_idx(column + 1);
          cell->set_row_span(1);
          cell->set_col_span(1);
          cell->set_text(texts[row][column]);
          if (row == 0) cell->set_column_header(true);
        }
      }
      stream->Write(event);
    }
    event.Clear();
    event.mutable_complete()->set_succeeded(static_cast<uint32_t>(refs.size()));
    stream->Write(event);
    return grpc::Status::OK;
  }

  int calls() const { return calls_.load(); }

 private:
  std::atomic<int> calls_{0};
};

class EnrichServer {
 public:
  explicit EnrichServer(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (!server_ || port_ == 0) throw std::runtime_error("fake enrichment peer failed to start");
  }
  ~EnrichServer() {
    if (server_) server_->Shutdown();
  }
  std::string target() const { return "127.0.0.1:" + std::to_string(port_); }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

// The one picture of `document` the enrichment leg gave a chart table, as a
// comparable string of what the leg adds (the meta table and the wire
// annotations); empty when no picture has one.
std::string derendered_chart(const docv1::Document& document) {
  for (const auto& picture : document.pictures()) {
    if (!picture.meta().has_tabular_chart()) continue;
    std::string out = "meta " + picture.meta().tabular_chart().ShortDebugString();
    for (const auto& annotation : picture.annotations()) {
      if (annotation.has_tabular_chart()) {
        out += "\nannotation " + annotation.tabular_chart().ShortDebugString();
      }
    }
    return out;
  }
  return {};
}

// The enrichment leg on the inspector's fast path: the chart table
// ConvertSource folds into the picture is in the stream's collector
// Document, and a client folding the pages gets it from the repair event.
void verify_streamed_fast_path_runs_the_enrichment_leg() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  inspector.set_chart_picture(chart_png());
  PdfInspectorServer inspector_server(&inspector);
  ChartTableEnrichService enrich;
  EnrichServer enrich_server(&enrich);

  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                                          enrich_server.target());
  require(unary.status.ok(), "enriched unary parse failed: " + unary.status.error_message());
  const std::string expected = derendered_chart(unary.response.response().document().doc());
  require(!expected.empty() && enrich.calls() == 1,
          "the unary Document's chart carries the table the enrichment peer answered");

  const StreamPdfRun stream =
      run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                     std::nullopt, enrich_server.target());
  require(stream.status.ok(), "enriched stream failed: " + stream.status.error_message());
  require_equal(enrich.calls(), 2, "the stream dials the enrichment peer once, as unary does");
  const docv1::Document* whole = nullptr;
  for (const auto& event : stream.events) {
    if (event.has_collector_document()) whole = &event.collector_document().document();
  }
  require(whole != nullptr, "the text PDF's collector Document streams");
  require_equal(derendered_chart(*whole), expected,
                "the collector Document's chart carries the unary Document's table");
  require_equal(derendered_chart(rebuild_streamed_pdf(stream, "enriched fast path")), expected,
                "the folded pages and the repair event rebuild the chart with its table");
  require(omitted_steps(stream.events.back().complete()).empty(),
          "the stream ran the enrichment leg, so it names no step it left out");
}

// The enrichment leg on the CV route: the pages streamed before anything
// whole-document ran, so the chart's table reaches the client in the
// repair event, and it is the table ConvertSource folds in.
void verify_streamed_cv_route_runs_the_enrichment_leg() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  PdfInspectorServer inspector_server(&inspector);
  ChartTableEnrichService enrich;
  EnrichServer enrich_server(&enrich);

  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                                          enrich_server.target(), true);
  require(unary.status.ok(), "enriched unary CV parse failed: " + unary.status.error_message());
  const std::string expected = derendered_chart(unary.response.response().document().doc());
  require(!expected.empty() && enrich.calls() == 1,
          "the unary Document's recognized chart carries the enrichment peer's table");

  const StreamPdfRun stream =
      run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                     std::nullopt, enrich_server.target(), true);
  require(stream.status.ok(), "enriched CV stream failed: " + stream.status.error_message());
  require_equal(enrich.calls(), 2, "the CV stream dials the enrichment peer once");
  bool chart_streamed_bare = false;
  for (const auto& event : stream.events) {
    if (!event.has_page()) continue;
    for (const auto& picture : event.page().pictures()) {
      chart_streamed_bare = chart_streamed_bare || !picture.meta().has_tabular_chart();
    }
  }
  require(chart_streamed_bare, "the chart's page went out before the enrichment leg ran");
  require_equal(derendered_chart(rebuild_streamed_pdf(stream, "enriched CV route")), expected,
                "the repair event brings the chart the table the unary Document has");
  require(omitted_steps(stream.events.back().complete()).empty(),
          "the CV stream ran the enrichment leg");

  // No repair event, no way to deliver the table: the leg is not run for
  // nobody, and the complete event says the step was left out.
  const StreamPdfRun without_delta =
      run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                     /*repair_delta=*/false, enrich_server.target(), true);
  require(without_delta.status.ok(),
          "CV stream without the repair event failed: " + without_delta.status.error_message());
  require_equal(enrich.calls(), 2, "a stream that cannot deliver the table does not ask for it");
  require(omitted_steps(without_delta.events.back().complete()) ==
              std::vector{pipestream::parse::v1::STREAM_OMITTED_STEP_ENRICHMENT},
          "without the repair event the enrichment leg is named as left out");
}

// An enrichment leg that fails is said, in the words and with the code the
// unary Document carries, on the complete event: the step ran, so it is not
// named as left out, and its failure does not pass for a chart without data.
void verify_streamed_enrichment_failure_is_stated() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  PdfInspectorServer inspector_server(&inspector);
  const std::string nobody = "127.0.0.1:1";

  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                                          nobody, true);
  require(unary.status.ok(), "unary parse with a dead enrichment peer failed: " +
                                 unary.status.error_message());
  std::vector<std::string> expected;
  for (const auto& warning : unary.response.response().document().doc().warnings()) {
    if (warning.message().starts_with("document enrich")) {
      expected.push_back(warning.ShortDebugString());
    }
  }
  require(!expected.empty(), "the unary Document says the enrichment leg failed");
  const auto& converted = unary.response.response();
  require(converted.status() == pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS &&
              converted.errors_size() == 1 &&
              converted.errors(0).error_message().contains("3 item(s) not enriched as asked") &&
              converted.errors(0).category() ==
                  pipestream::parse::v1::FAILURE_CATEGORY_BACKEND_FAILURE,
          "enrichment that did not happen is a partial conversion with its error: " +
              said_errors(converted));

  const StreamPdfRun stream =
      run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                     std::nullopt, nobody, true);
  require(stream.status.ok(), "stream with a dead enrichment peer failed: " +
                                  stream.status.error_message());
  const auto& complete = stream.events.back().complete();
  std::vector<std::string> said;
  for (const auto& warning : complete.typed_warnings()) {
    if (warning.message().starts_with("document enrich")) {
      docv1::CollectorWarning as_unary = warning;
      // The complete event files its warnings under the CV collector, as
      // the unary Document files this leg's.
      said.push_back(as_unary.ShortDebugString());
    }
  }
  require(said == expected,
          "the complete event states the failed enrichment leg as the unary Document does, "
          "got " + std::to_string(said.size()) + " statements for " +
              std::to_string(expected.size()));
  require(complete.collector_failures_size() == 1 &&
              complete.collector_failures(0).collector() ==
                  pipestream::parse::v1::COLLECTOR_GRPARSE_CV &&
              converted.errors(0).error_message().contains(complete.collector_failures(0).error()),
          "the stream reports the same failure, so its parse is partial too");
  require(derendered_chart(rebuild_streamed_pdf(stream, "failed enrichment")).empty(),
          "a failed leg leaves the chart without a table");
  require(omitted_steps(complete).empty(), "a leg that ran and failed is not named as left out");
}

// An enrichment peer whose VLM never answers in time: every picture comes
// back as a timeout skip on a stream that ends OK, as grpc-enrich sends it.
class TimedOutEnrichService final : public ai::pipestream::enrich::v1::EnrichService::Service {
 public:
  grpc::Status EnrichDocument(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::enrich::v1::EnrichDocumentResponse,
                               ai::pipestream::enrich::v1::EnrichDocumentRequest>* stream)
      override {
    uint32_t skips = 0;
    ai::pipestream::enrich::v1::EnrichDocumentRequest request;
    ai::pipestream::enrich::v1::EnrichDocumentResponse event;
    while (stream->Read(&request)) {
      if (!request.has_image()) continue;
      event.Clear();
      event.mutable_skipped()->set_self_ref(request.image().self_ref());
      event.mutable_skipped()->set_reason(
          ai::pipestream::enrich::v1::SKIP_REASON_VLM_TIMEOUT);
      event.mutable_skipped()->set_detail("the per-call timeout was 300 s");
      stream->Write(event);
      ++skips;
    }
    event.Clear();
    event.mutable_complete()->set_skipped(skips);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// An enrichment that ran out of time fails the request and the stream
// alike, on the inspector's fast path and on the CV route: no response and
// no complete event passes the document off as enriched.
void verify_enrichment_timeout_fails_request_and_stream() {
  TimedOutEnrichService enrich;
  EnrichServer enrich_server(&enrich);
  for (const bool cv_route : {false, true}) {
    FakePdfInspector inspector(cv_route ? pdfv1::PDF_TYPE_MIXED : pdfv1::PDF_TYPE_TEXT_BASED,
                               cv_route ? std::vector<uint32_t>{2} : std::vector<uint32_t>{});
    if (!cv_route) inspector.set_chart_picture(chart_png());
    PdfInspectorServer inspector_server(&inspector);
    const std::string route = cv_route ? "CV route: " : "fast path: ";
    const UnaryPdfRun unary = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory",
                                            {}, enrich_server.target(), cv_route);
    require(unary.status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED &&
                unary.status.error_message().contains("the per-call timeout was 300 s"),
            route + "the request fails DEADLINE_EXCEEDED naming the limit: " +
                unary.status.error_message());
    const StreamPdfRun stream =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                       std::nullopt, enrich_server.target(), cv_route);
    require(stream.status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
            route + "the stream fails DEADLINE_EXCEEDED: " + stream.status.error_message());
    for (const auto& event : stream.events) {
      require(!event.has_complete(), route + "no complete event follows a timed-out enrichment");
    }
  }
}

// omitted_steps names a step ConvertSource would have run for the same
// document on the same deployment only when the stream did not run it:
// nothing when neither a PDF backend nor the enrichment peer is configured,
// nothing when the stream ran both (whatever they found), and each step
// when the stream had no event to deliver it on.
void verify_stream_names_the_unary_steps_it_does_not_run() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  PdfInspectorServer inspector_server(&inspector);
  {
    const StreamPdfRun run = run_stream_pdf(inspector_server.target());
    require(run.status.ok(), "plain stream failed: " + run.status.error_message());
    require(run.events.back().complete().omitted_steps_size() == 0,
            "a deployment with neither peer has no step for the stream to leave out");
  }
  {
    // The Document has no picture to send, so the leg runs and dials nobody.
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                       std::nullopt, "127.0.0.1:1");
    require(run.status.ok(), "enrich-configured stream failed: " + run.status.error_message());
    require(omitted_steps(run.events.back().complete()).empty(),
            "with the enrichment peer configured the stream runs the leg and names nothing");
  }
  {
    grparse_test::ScopedPdfBackend pdf_backend;
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                       std::nullopt, "127.0.0.1:1");
    require(run.status.ok(), "fully configured stream failed: " + run.status.error_message());
    require(run.events.front().has_collector_document(),
            "the text PDF takes the inspector's fast path");
    // The backend was asked for the widgets (it holds no such document, and
    // the complete event says the form could not be read), and the
    // enrichment leg ran over a Document with nothing to send.
    const auto& complete = run.events.back().complete();
    require(omitted_steps(complete).empty(), "a fast-path PDF had both steps run");
    require(std::ranges::any_of(complete.typed_warnings(),
                                [](const docv1::CollectorWarning& warning) {
                                  return warning.code() ==
                                         docv1::WARNING_CODE_FORM_FIELDS_UNREADABLE;
                                }),
            "a widget read that failed is said on the complete event, typed");
  }
  {
    // Slimmed and without the repair event, nothing on the stream carries
    // an item the steps would change, so neither runs and both are named.
    grparse_test::ScopedPdfBackend pdf_backend;
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                       /*slim_collector_documents=*/true, /*repair_delta=*/false, "127.0.0.1:1");
    require(run.status.ok(), "slim stream without the repair event failed: " +
                                 run.status.error_message());
    require(omitted_steps(run.events.back().complete()) ==
                std::vector{pipestream::parse::v1::STREAM_OMITTED_STEP_FORM_FIELDS,
                            pipestream::parse::v1::STREAM_OMITTED_STEP_ENRICHMENT},
            "a stream with no event to deliver them on names both steps");
  }
}

// One real parse through the chunking RPCs: the same source ConvertSource
// takes, chunked instead of exported.
void verify_hierarchical_chunk_rpc_carries_digest_and_offsets(TestServer* server) {
  auto client = server->unary_stub();
  pipestream::parse::v1::ChunkHierarchicalSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("image.png");
  source->set_base64_string("bWVtb3J5");
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ChunkHierarchicalSourceResponse response;
  const grpc::Status status = client->ChunkHierarchicalSource(&context, request, &response);
  require(status.ok(), "hierarchical chunking failed: " + status.error_message());

  const auto& chunks = response.response().chunks();
  require(chunks.size() == 3, "one chunk per recognized line");
  const std::vector<std::string> expected{"one", "two", "three"};
  // The offsets are the parse's own: three lines separated by one code point
  // each in the document's text stream.
  const std::vector<std::pair<int, int>> spans{{0, 3}, {4, 7}, {8, 13}};
  for (int index = 0; index < chunks.size(); ++index) {
    const auto& chunk = chunks.Get(index);
    require(chunk.text() == expected.at(static_cast<size_t>(index)), "chunk text");
    require(!chunk.has_embedding(), "embeddings remain absent by default");
    require(chunk.filename() == "image.png", "every chunk names its source file");
    require(chunk.chunk_index() == index, "chunk_index is the emission ordinal");
    require(chunk.rules_digest() == "grparse-hier/2", "the hierarchical rules digest rides out");
    require(chunk.num_tokens() == 1, "one word, one token");
    require(chunk.has_start_offset() && chunk.has_end_offset(),
            "a parse with an offset table gives its chunks spans");
    require(chunk.start_offset() == spans.at(static_cast<size_t>(index)).first &&
                chunk.end_offset() == spans.at(static_cast<size_t>(index)).second,
            "the chunk span is the parse's own offset entry");
    require(chunk.page_numbers_size() == 1 && chunk.page_numbers(0) == index + 1,
            "the chunk carries the page it came from");
    require(chunk.typed_metadata().at("text_source").string_value() == "ocr" &&
                chunk.text_source() == ai::pipestream::parse::v1::CHUNK_TEXT_SOURCE_OCR,
            "the recognized-text source rides typed");
    const std::string producer =
        std::string("grparse-") + GRPARSE_VERSION + "-" + GRPARSE_ORT_PACKAGE_NAME;
    require(chunk.producer() == producer, "every chunk names the build that produced it");
    require(chunk.chunk_key().size() == 64, "every chunk carries its storage key");
  }
  require(chunks.Get(0).chunk_key() != chunks.Get(1).chunk_key(),
          "sibling chunks have distinct keys");
  require(response.response().documents().empty(),
          "the converted document rides along only when it is asked for");
  require(response.response().processing_time() >= 0.0, "processing time is reported");
  // The chunker and the options it ran with, typed, every default filled
  // in, so a reader never looks a key up in a bag.
  require(response.response().has_chunker_settings() &&
              response.response().chunker_settings().has_hierarchical(),
          "the response names the hierarchical chunker in a typed field");
  const auto& ran_with = response.response().chunker_settings().hierarchical();
  require(!ran_with.use_markdown_tables() && !ran_with.include_raw_text(),
          "the typed settings carry the request's own choices");
  require(ran_with.has_use_markdown_images() && !ran_with.use_markdown_images() &&
              ran_with.image_placeholder() == "![IMAGE]",
          "and state the defaults the request left unset");
}

void verify_hybrid_chunk_rpc_merges_and_validates(TestServer* server) {
  auto client = server->unary_stub();
  pipestream::parse::v1::ChunkHybridSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("image.png");
  source->set_base64_string("bWVtb3J5");
  request.mutable_request()->set_include_converted_doc(true);
  request.mutable_request()->mutable_chunking_options()->set_max_tokens(8);

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ChunkHybridSourceResponse response;
  const grpc::Status status = client->ChunkHybridSource(&context, request, &response);
  require(status.ok(), "hybrid chunking failed: " + status.error_message());
  require(response.response().chunks_size() == 1,
          "three peers under one empty trail merge inside the budget");
  const auto& chunk = response.response().chunks(0);
  require(chunk.text() == "one\ntwo\nthree", "merged peers join with a newline");
  require(chunk.rules_digest() ==
              "grparse-hybrid/2;tok=wordish/1;sent=sentence/1;max_tokens=8;merge_peers=true",
          "the hybrid rules digest spells out the budget: " + chunk.rules_digest());
  require(chunk.start_offset() == 0 && chunk.end_offset() == 13,
          "the merged span is the union of the merged chunks' spans");
  require(chunk.doc_items_size() == 3, "the merged chunk names every item it consumed");
  require(response.response().documents_size() == 1 &&
              response.response().documents(0).content().doc().texts_size() == 3,
          "include_converted_doc returns the parsed document too");
  const auto& identity = response.response().documents(0).content().doc().parse();
  require(identity.producer() == chunk.producer() && identity.options_digest().size() == 64 &&
              identity.settings_digest().size() == 64 && !identity.build().empty(),
          "the document names the build, settings and options that produced it");
  require(chunk.chunk_key().size() == 64, "the hybrid chunk carries its storage key");
  require(response.response().chunker_settings().has_hybrid(),
          "the response names the hybrid chunker in a typed field");
  const auto& ran_with = response.response().chunker_settings().hybrid();
  require(ran_with.max_tokens() == 8, "the typed settings carry the request budget");
  require(ran_with.has_merge_peers() && ran_with.merge_peers() &&
              ran_with.tokenizer() == "wordish/1" &&
              ran_with.has_use_markdown_images() && !ran_with.use_markdown_images() &&
              ran_with.image_placeholder() == "![IMAGE]",
          "and state the defaults the request left unset");
  require(!ran_with.has_tokenizer_path(),
          "a tokenizer path nobody set is not invented");

  pipestream::parse::v1::ChunkHybridSourceRequest without_budget;
  *without_budget.mutable_request()->add_sources() = request.request().sources(0);
  grpc::ClientContext budget_context;
  pipestream::parse::v1::ChunkHybridSourceResponse rejected;
  const grpc::Status budget_status =
      client->ChunkHybridSource(&budget_context, without_budget, &rejected);
  require(budget_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "a hybrid request without a budget must be rejected");
  require(budget_status.error_message().contains("max_tokens"),
          "the rejection names the missing option: " + budget_status.error_message());

  pipestream::parse::v1::ChunkHybridSourceRequest foreign_tokenizer = request;
  foreign_tokenizer.mutable_request()->mutable_chunking_options()->set_tokenizer("bpe");
  grpc::ClientContext tokenizer_context;
  pipestream::parse::v1::ChunkHybridSourceResponse tokenizer_rejected;
  const grpc::Status tokenizer_status =
      client->ChunkHybridSource(&tokenizer_context, foreign_tokenizer, &tokenizer_rejected);
  require(tokenizer_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "an unknown tokenizer must be rejected");
  require(tokenizer_status.error_message().contains("wordish/1"),
          "the rejection lists what is supported: " + tokenizer_status.error_message());
}

// Reads a StreamChunks call to its end.
struct StreamedChunks {
  grpc::Status status;
  std::vector<pipestream::parse::v1::StreamChunksResponse> messages;
};

StreamedChunks read_stream_chunks(TestServer* server,
                                  const pipestream::parse::v1::StreamChunksRequest& request) {
  auto client = server->unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto reader = client->StreamChunks(&context, request);
  StreamedChunks streamed;
  pipestream::parse::v1::StreamChunksResponse message;
  while (reader->Read(&message)) streamed.messages.push_back(message);
  streamed.status = reader->Finish();
  return streamed;
}

// The two retired bags are off the wire, not merely unwritten: a chunk has
// no string `metadata` map and a chunk response no `chunking_info` map. A
// reader takes typed_metadata and chunker_settings, and neither number nor
// name can come back meaning something else.
void verify_the_retired_chunk_maps_are_off_the_wire() {
  struct Retired {
    const google::protobuf::Descriptor* message;
    int number;
    const char* name;
  };
  const Retired retired[] = {
      {pipestream::parse::v1::Chunk::descriptor(), 10, "metadata"},
      {pipestream::parse::v1::ChunkDocumentResponse::descriptor(), 4, "chunking_info"},
      {pipestream::parse::v1::StreamChunksSummary::descriptor(), 4, "chunking_info"},
  };
  for (const Retired& field : retired) {
    const std::string where = std::string(field.message->name()) + "." + field.name;
    require(field.message->FindFieldByNumber(field.number) == nullptr &&
                field.message->FindFieldByName(field.name) == nullptr,
            where + " is no longer a field");
    require(field.message->IsReservedNumber(field.number) &&
                field.message->IsReservedName(field.name),
            where + ": its number and name are reserved");
  }
}

// The streamed chunker sends exactly the unary chunks, one per message in
// order, then one summary; a refused request sends nothing.
void verify_stream_chunks_matches_the_unary_chunkers(TestServer* server) {
  auto client = server->unary_stub();
  pipestream::parse::v1::ChunkHierarchicalSourceRequest unary;
  auto* source = unary.mutable_request()->add_sources()->mutable_file();
  source->set_filename("image.png");
  source->set_base64_string("bWVtb3J5");
  grpc::ClientContext unary_context;
  unary_context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ChunkHierarchicalSourceResponse baseline;
  require(client->ChunkHierarchicalSource(&unary_context, unary, &baseline).ok(),
          "baseline hierarchical chunking");

  pipestream::parse::v1::StreamChunksRequest hierarchical;
  *hierarchical.mutable_hierarchical() = unary.request();
  const StreamedChunks streamed = read_stream_chunks(server, hierarchical);
  require(streamed.status.ok(), "streamed chunking failed: " + streamed.status.error_message());
  const auto& chunks = baseline.response().chunks();
  require(streamed.messages.size() == static_cast<size_t>(chunks.size()) + 1,
          "one message per chunk, then the summary");
  for (int index = 0; index < chunks.size(); ++index) {
    const auto& message = streamed.messages.at(static_cast<size_t>(index));
    require(message.has_chunk() && same_message(message.chunk(), chunks.Get(index)),
            "each streamed chunk is the unary chunk at the same position");
  }
  const auto& summary = streamed.messages.back();
  require(summary.has_summary(), "the stream ends with its summary");
  require(summary.summary().chunk_count() == chunks.size(), "the summary counts the chunks");
  require(summary.summary().documents().empty(),
          "the converted document rides along only when it is asked for");
  require(summary.summary().chunker_settings().has_hierarchical() &&
              summary.summary().chunker_settings().hierarchical().image_placeholder() ==
                  "![IMAGE]",
          "the summary carries the typed chunker settings");

  pipestream::parse::v1::StreamChunksRequest hybrid;
  *hybrid.mutable_hybrid()->add_sources() = unary.request().sources(0);
  hybrid.mutable_hybrid()->set_include_converted_doc(true);
  hybrid.mutable_hybrid()->mutable_chunking_options()->set_max_tokens(8);
  const StreamedChunks merged = read_stream_chunks(server, hybrid);
  require(merged.status.ok(), "streamed hybrid failed: " + merged.status.error_message());
  require(merged.messages.size() == 2 && merged.messages.front().has_chunk() &&
              merged.messages.front().chunk().text() == "one\ntwo\nthree",
          "the hybrid stream sends its one merged chunk, then the summary");
  require(merged.messages.back().summary().documents_size() == 1 &&
              merged.messages.back().summary().documents(0).content().doc().texts_size() == 3,
          "include_converted_doc puts the parsed document on the summary");

  const StreamedChunks unset = read_stream_chunks(server, {});
  require(unset.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              unset.messages.empty(),
          "a request naming no chunker is refused before anything streams");
  pipestream::parse::v1::StreamChunksRequest without_budget;
  *without_budget.mutable_hybrid()->add_sources() = unary.request().sources(0);
  const StreamedChunks refused = read_stream_chunks(server, without_budget);
  require(refused.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              refused.status.error_message().contains("max_tokens") && refused.messages.empty(),
          "a hybrid request without a budget is refused with no messages: " +
              refused.status.error_message());
}

// A reader that walks away mid-stream ends the call, and the in-flight
// charge the stream held for its unwritten messages comes back. The source
// is a few megabytes of in-process storage XHTML, so with BDP probing off
// the client's flow-control window fills long before the last chunk and
// the cancel lands while the server still has writes outstanding.
void verify_stream_chunks_returns_its_charge_when_the_reader_cancels() {
  const auto inflight = std::make_shared<grparse::InflightBytes>(256ULL << 20U);
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}),
      grparse::CallExecutor::Options{}, grparse::RepairOptions{}, {}, {}, inflight);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "cancel test server failed to start");
  grpc::ChannelArguments arguments;
  arguments.SetInt(GRPC_ARG_HTTP2_BDP_PROBE, 0);
  arguments.SetMaxReceiveMessageSize(64 << 20);
  auto client = pipestream::parse::v1::ParseService::NewStub(grpc::CreateCustomChannel(
      "127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials(), arguments));

  std::string body = "<h1>Handbook</h1>";
  const std::string paragraph = "<p>" + std::string(4000, 'x') + "</p>";
  for (int index = 0; index < 400; ++index) body += paragraph;
  pipestream::parse::v1::StreamChunksRequest request;
  auto* source = request.mutable_hierarchical()->add_sources()->mutable_file();
  source->set_filename("handbook.confluence");
  source->set_base64_string(grparse::encode_base64(body.data(), body.size()));

  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 20s);
    auto reader = client->StreamChunks(&context, request);
    pipestream::parse::v1::StreamChunksResponse first;
    if (!reader->Read(&first)) {
      const grpc::Status failed = reader->Finish();
      require(false, "the stream starts with a chunk: " + failed.error_message());
    }
    require(first.has_chunk(), "the stream starts with a chunk");
    require(inflight->in_use() > 0,
            "the stream holds its charge while messages wait to be written");
    context.TryCancel();
    pipestream::parse::v1::StreamChunksResponse rest;
    int drained = 0;
    while (reader->Read(&rest)) ++drained;
    require(drained < 400, "the cancel landed before the stream was written out");
    require(reader->Finish().error_code() == grpc::StatusCode::CANCELLED,
            "a cancelled reader sees CANCELLED");
  }
  for (int attempt = 0; attempt < 200 && inflight->in_use() != 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(inflight->in_use() == 0, "the cancelled stream returns its whole charge");

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto reader = client->StreamChunks(&context, request);
  pipestream::parse::v1::StreamChunksResponse message;
  int chunks = 0;
  bool summary = false;
  while (reader->Read(&message)) {
    if (message.has_chunk()) ++chunks;
    summary = summary || message.has_summary();
  }
  const grpc::Status status = reader->Finish();
  require(status.ok() && summary && chunks >= 400,
          "the server still streams a full call after a cancelled one: " +
              status.error_message());
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(inflight->in_use() == 0, "a finished stream returns its charge");
}

// Answers every page image with a one-text page Document.
class OneTextVlmConvertService final
    : public ai::pipestream::vlm::v1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::vlm::v1::ConvertPagesResponse,
                               ai::pipestream::vlm::v1::ConvertPagesRequest>* stream) override {
    ai::pipestream::vlm::v1::ConvertPagesRequest request;
    std::vector<uint32_t> pages;
    while (stream->Read(&request)) {
      if (request.has_page_image()) pages.push_back(request.page_image().page_no());
    }
    for (const uint32_t page_no : pages) {
      ai::pipestream::vlm::v1::ConvertPagesResponse event;
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* text = page->mutable_document()->add_texts()->mutable_text();
      text->mutable_base()->set_self_ref("#/texts/0");
      text->mutable_base()->set_text("vlm page");
      text->mutable_base()->mutable_parent()->set_ref("#/body");
      page->mutable_document()->mutable_body()->set_self_ref("#/body");
      page->mutable_document()->mutable_body()->add_children()->set_ref("#/texts/0");
      (*page->mutable_document()->mutable_pages())[page_no].set_page_no(page_no);
      stream->Write(event);
    }
    ai::pipestream::vlm::v1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(static_cast<uint32_t>(pages.size()));
    done.mutable_complete()->set_pages_ok(static_cast<uint32_t>(pages.size()));
    stream->Write(done);
    return grpc::Status::OK;
  }
};

// The VLM pipeline returns before the collector merge, and its document
// still names the parse that produced it, so its chunks get keys too.
void verify_vlm_pipeline_document_carries_the_parse_identity() {
  OneTextVlmConvertService vlm;
  grpc::ServerBuilder vlm_builder;
  int vlm_port = 0;
  vlm_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &vlm_port);
  vlm_builder.RegisterService(&vlm);
  auto vlm_server = vlm_builder.BuildAndStart();
  require(vlm_server && vlm_port != 0, "fake VLM convert peer failed to start");

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.vlm.target = "127.0.0.1:" + std::to_string(vlm_port);
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "VLM pipeline test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  pipestream::parse::v1::ChunkHierarchicalSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("page.png");
  // A 1x1 PNG: the VLM leg renders the image itself.
  source->set_base64_string(
      "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==");
  request.mutable_request()->mutable_convert_options()->set_pipeline(
      pipestream::parse::v1::PROCESSING_PIPELINE_VLM);
  request.mutable_request()->set_include_converted_doc(true);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ChunkHierarchicalSourceResponse response;
  const grpc::Status status = client->ChunkHierarchicalSource(&context, request, &response);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  vlm_server->Shutdown(std::chrono::system_clock::now() + 2s);
  vlm_server->Wait();
  require(status.ok(), "VLM pipeline chunking failed: " + status.error_message());
  require(response.response().documents_size() == 1, "the converted document rides along");
  const auto& identity = response.response().documents(0).content().doc().parse();
  require(identity.producer() == std::string(grparse::kServiceVersion) &&
              identity.options_digest() ==
                  grparse::options_digest(request.request().convert_options()) &&
              identity.settings_digest() == grparse::settings_digest() &&
              !identity.build().empty(),
          "the VLM document names the build, settings and options that produced it");
  require(response.response().chunks_size() == 1 &&
              response.response().chunks(0).text() == "vlm page" &&
              response.response().chunks(0).producer() == identity.producer() &&
              response.response().chunks(0).chunk_key().size() == 64,
          "the VLM document's chunk carries its producer and storage key");
}

// Answers the page it is sent with a page Document whose table grid the peer
// dropped at a cap, then closes with a trailer that counts one page document
// more than it sent.
class LossyVlmConvertService final
    : public ai::pipestream::vlm::v1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::vlm::v1::ConvertPagesResponse,
                               ai::pipestream::vlm::v1::ConvertPagesRequest>* stream) override {
    ai::pipestream::vlm::v1::ConvertPagesRequest request;
    while (stream->Read(&request)) {
    }
    ai::pipestream::vlm::v1::ConvertPagesResponse event;
    auto* page = event.mutable_page_document();
    page->set_page_no(1);
    auto* text = page->mutable_document()->add_texts()->mutable_text();
    text->mutable_base()->set_self_ref("#/texts/0");
    text->mutable_base()->set_text("vlm page");
    (*page->mutable_document()->mutable_pages())[1].set_page_no(1);
    auto* warning = page->add_warnings();
    warning->set_code(ai::pipestream::vlm::v1::PAGE_WARNING_CODE_TABLE_GRID_OMITTED);
    warning->set_message("grid above the cell budget");
    stream->Write(event);
    ai::pipestream::vlm::v1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(1);
    done.mutable_complete()->set_pages_ok(2);
    stream->Write(done);
    return grpc::Status::OK;
  }
};

// What the VLM leg lost reaches the caller typed: the peer's page warning
// and the leg's own trailer check arrive on Document.warnings with their
// code, their page and the collector's name, not as words alone.
void verify_vlm_pipeline_losses_reach_the_caller_typed() {
  LossyVlmConvertService vlm;
  grpc::ServerBuilder vlm_builder;
  int vlm_port = 0;
  vlm_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &vlm_port);
  vlm_builder.RegisterService(&vlm);
  auto vlm_server = vlm_builder.BuildAndStart();
  require(vlm_server && vlm_port != 0, "fake VLM convert peer failed to start");

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.vlm.target = "127.0.0.1:" + std::to_string(vlm_port);
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "VLM pipeline test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("page.png");
  // A 1x1 PNG: the VLM leg renders the image itself.
  source->set_base64_string(
      "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==");
  request.mutable_request()->mutable_options()->set_pipeline(
      pipestream::parse::v1::PROCESSING_PIPELINE_VLM);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  vlm_server->Shutdown(std::chrono::system_clock::now() + 2s);
  vlm_server->Wait();
  require(status.ok(), "VLM pipeline conversion failed: " + status.error_message());

  const docv1::CollectorWarning* grid = nullptr;
  const docv1::CollectorWarning* counts = nullptr;
  for (const auto& warning : response.response().document().doc().warnings()) {
    if (warning.code() == docv1::WARNING_CODE_TABLE_GRID_OMITTED) grid = &warning;
    if (warning.code() == docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH) counts = &warning;
  }
  require(grid != nullptr && grid->source().collector() == "vlm-convert" &&
              grid->has_page_no() && grid->page_no() == 1 && !grid->message().empty(),
          "the peer's page warning arrives with its code and page");
  require(counts != nullptr && counts->source().collector() == "vlm-convert" &&
              !counts->has_page_no() && !counts->message().empty(),
          "a trailer that miscounts the stream arrives as a typed count mismatch");
}

// Converts page 1 and refuses page 2 for its size the way grpc-vlm-convert
// does since its #55: a PageRaw with PAGE_ERROR_CODE_PAGE_TOO_LARGE, and the
// stream goes on to its trailer.
class OversizedPageVlmConvertService final
    : public ai::pipestream::vlm::v1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::vlm::v1::ConvertPagesResponse,
                               ai::pipestream::vlm::v1::ConvertPagesRequest>* stream) override {
    ai::pipestream::vlm::v1::ConvertPagesRequest request;
    while (stream->Read(&request)) {
    }
    ai::pipestream::vlm::v1::ConvertPagesResponse event;
    auto* page = event.mutable_page_document();
    page->set_page_no(1);
    auto* text = page->mutable_document()->add_texts()->mutable_text();
    text->mutable_base()->set_self_ref("#/texts/0");
    text->mutable_base()->set_text("vlm page");
    (*page->mutable_document()->mutable_pages())[1].set_page_no(1);
    stream->Write(event);
    ai::pipestream::vlm::v1::ConvertPagesResponse refused;
    auto* raw = refused.mutable_page_raw();
    raw->set_page_no(2);
    raw->set_error_code(ai::pipestream::vlm::v1::PAGE_ERROR_CODE_PAGE_TOO_LARGE);
    raw->set_error("page PNG of 40000000 bytes is above the 33554432 byte cap");
    stream->Write(refused);
    ai::pipestream::vlm::v1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(2);
    done.mutable_complete()->set_pages_ok(1);
    done.mutable_complete()->set_pages_failed(1);
    stream->Write(done);
    return grpc::Status::OK;
  }
};

// A page grpc-vlm-convert refuses for its size does not fail the parse: the
// request answers OK with the page that converted, and the refused page is
// on Document.warnings with its page, the collector's name and the code that
// means only this (PAGE_TOO_LARGE), where a failed model call has another.
void verify_vlm_pipeline_oversized_page_fails_alone_typed() {
  OversizedPageVlmConvertService vlm;
  grpc::ServerBuilder vlm_builder;
  int vlm_port = 0;
  vlm_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &vlm_port);
  vlm_builder.RegisterService(&vlm);
  auto vlm_server = vlm_builder.BuildAndStart();
  require(vlm_server && vlm_port != 0, "fake VLM convert peer failed to start");

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.vlm.target = "127.0.0.1:" + std::to_string(vlm_port);
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "VLM pipeline test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  // Two pages, so one can convert beside the one that is refused.
  std::vector<unsigned char> tiff;
  require(cv::imencodemulti(".tiff",
                            std::vector<cv::Mat>{cv::Mat(16, 12, CV_8UC3, cv::Scalar(1, 2, 3)),
                                                 cv::Mat(16, 12, CV_8UC3, cv::Scalar(2, 2, 3))},
                            tiff),
          "encode the two-page fixture");
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("pages.tiff");
  source->set_base64_string(grparse::encode_base64(tiff.data(), tiff.size()));
  request.mutable_request()->mutable_options()->set_pipeline(
      pipestream::parse::v1::PROCESSING_PIPELINE_VLM);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  vlm_server->Shutdown(std::chrono::system_clock::now() + 2s);
  vlm_server->Wait();
  require(status.ok(), "an oversized page must not fail the conversion: " +
                           status.error_message());

  const docv1::Document& document = response.response().document().doc();
  require(document.texts_size() == 1 && document.texts(0).text().base().text() == "vlm page",
          "the page that converted is in the document: " +
              std::to_string(document.texts_size()) + " texts");
  const docv1::CollectorWarning* refused = nullptr;
  for (const auto& warning : document.warnings()) {
    require(warning.code() != docv1::WARNING_CODE_PAGE_MODEL_CALL_FAILED,
            "no model was called for the refused page: " + warning.message());
    require(warning.code() != docv1::WARNING_CODE_PAGE_RENDER_UNREADABLE,
            "the refused page has its own code, not the in-process models': " +
                warning.message());
    if (warning.code() == docv1::WARNING_CODE_PAGE_TOO_LARGE) refused = &warning;
  }
  require(refused != nullptr && refused->source().collector() == "vlm-convert" &&
              refused->has_page_no() && refused->page_no() == 2 &&
              refused->message().contains("above the 33554432 byte cap"),
          "the refused page arrives typed, on its page, with the peer's words: " +
              std::to_string(document.warnings_size()) + " warnings");
}

// The offset table is derived from the final Document, so a VLM-pipeline
// conversion has one like every other path: ConvertSource returns its rows,
// and the chunker, which reads the same table, gives each chunk its span.
void verify_vlm_pipeline_response_carries_text_offsets() {
  OneTextVlmConvertService vlm;
  grpc::ServerBuilder vlm_builder;
  int vlm_port = 0;
  vlm_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &vlm_port);
  vlm_builder.RegisterService(&vlm);
  auto vlm_server = vlm_builder.BuildAndStart();
  require(vlm_server && vlm_port != 0, "fake VLM convert peer failed to start");

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::CollectorTargets targets;
  targets.vlm.target = "127.0.0.1:" + std::to_string(vlm_port);
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "VLM pipeline test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("page.png");
  // A 1x1 PNG: the VLM leg renders the image itself.
  source->set_base64_string(
      "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==");
  auto* options = request.mutable_request()->mutable_options();
  options->set_pipeline(pipestream::parse::v1::PROCESSING_PIPELINE_VLM);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_CHUNKS);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  vlm_server->Shutdown(std::chrono::system_clock::now() + 2s);
  vlm_server->Wait();
  require(status.ok(), "VLM pipeline conversion failed: " + status.error_message());
  const auto& converted = response.response();
  require_equal(converted.text_offsets_size(), 1,
                "a VLM-pipeline response carries one offset row per text item");
  const auto& row = converted.text_offsets(0);
  require(row.self_ref() == "#/texts/0" && row.utf_start() == 0 &&
              row.utf_end() == std::string_view("vlm page").size(),
          "the row spans the VLM page's text: " + row.ShortDebugString());
  require_equal(converted.chunks_size(), 1, "the VLM document chunks into its one text");
  const auto& chunk = converted.chunks(0);
  require(chunk.has_start_offset() && chunk.has_end_offset() && chunk.start_offset() == 0 &&
              chunk.end_offset() == static_cast<std::int64_t>(row.utf_end()),
          "the VLM document's chunk carries its span in the offset stream: " +
              chunk.ShortDebugString());
}

// These RPC tests exercise orchestration, not model quality. Native model
// acceptance is a separate gate against the packaged artifacts.
class RecordingEmbedder final : public grparse::EmbeddingEngine {
 public:
  grparse::EmbeddingModelIdentity identity() const override {
    return {"sentence-transformers/all-MiniLM-L6-v2",
            "826711e54e001c83835913827a843d8dd0a1def9", "cpu", "attention-mask-mean",
            384, 256, true};
  }
  std::size_t max_batch_size() const override { return 2; }
  grpc::Status embed(const std::vector<std::string>& texts,
                     const grparse::EmbeddingCancelled& cancelled,
                     grparse::EmbeddingBatchResult* result) override {
    const auto call = calls.fetch_add(1) + 1;
    if (wait_for_cancel.load()) {
      while (!cancelled()) std::this_thread::sleep_for(5ms);
      cancelled_seen.store(true);
      return {grpc::StatusCode::CANCELLED, "embedding cancelled"};
    }
    if (fail_on_call.load() == call) return {grpc::StatusCode::INTERNAL, "inference failed"};
    require(texts.size() <= max_batch_size(), "RPC exceeded engine batch bound");
    result->model = identity();
    for (const auto& text : texts) {
      require(!text.empty(), "test source has nonempty embedding input");
      std::vector<float> vector(384, 0.0f);
      vector[0] = 1.0f;
      result->vectors.push_back(std::move(vector));
    }
    return grpc::Status::OK;
  }
  std::atomic<int> calls{0};
  std::atomic<int> fail_on_call{0};
  std::atomic<bool> wait_for_cancel{false};
  std::atomic<bool> cancelled_seen{false};
};

void verify_chunk_embeddings_rpc() {
  namespace parsev1 = pipestream::parse::v1;
  auto engine = std::make_shared<RecordingEmbedder>();
  TestServer server(0ms, false, engine);
  auto client = server.unary_stub();
  parsev1::ChunkHierarchicalSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("image.png");
  source->set_base64_string("bWVtb3J5");
  parsev1::ChunkHierarchicalSourceResponse baseline;
  grpc::ClientContext baseline_context;
  require(client->ChunkHierarchicalSource(&baseline_context, request, &baseline).ok(),
          "baseline chunk RPC failed");
  require(engine->calls.load() == 0, "configured engine must stay idle without opt-in");

  request.mutable_request()->mutable_embedding_options()->set_enabled(true);
  parsev1::ChunkHierarchicalSourceResponse embedded;
  grpc::ClientContext context;
  require(client->ChunkHierarchicalSource(&context, request, &embedded).ok(),
          "embedding hierarchical RPC failed");
  require(engine->calls.load() == 2, "three chunks must respect engine batch size two");
  require(embedded.response().chunks_size() == baseline.response().chunks_size(),
          "embedding changed chunk boundaries");
  for (int i = 0; i < embedded.response().chunks_size(); ++i) {
    auto value = embedded.response().chunks(i);
    require(value.embedding().values_size() == 384 &&
                value.embedding().embedded_text() == value.text() &&
                value.embedding().model().revision() == engine->identity().revision,
            "embedding vectors, exact input and artifact provenance must ride out");
    value.clear_embedding();
    require(same_message(value, baseline.response().chunks(i)),
            "embedding must preserve every preexisting chunk field");
  }
  parsev1::ChunkHybridSourceRequest hybrid;
  *hybrid.mutable_request()->mutable_sources() = request.request().sources();
  hybrid.mutable_request()->mutable_chunking_options()->set_max_tokens(8);
  hybrid.mutable_request()->mutable_embedding_options()->set_enabled(true);
  parsev1::ChunkHybridSourceResponse hybrid_response;
  grpc::ClientContext hybrid_context;
  require(client->ChunkHybridSource(&hybrid_context, hybrid, &hybrid_response).ok(),
          "embedding hybrid RPC failed");
  require(hybrid_response.response().chunks_size() == 1 &&
              hybrid_response.response().chunks(0).embedding().embedded_text() == "one\ntwo\nthree",
          "hybrid must embed the final merged chunk");

  const int parses = server.recognizer_calls();
  request.mutable_request()->mutable_embedding_options()->set_batch_size(3);
  grpc::ClientContext invalid_context;
  parsev1::ChunkHierarchicalSourceResponse invalid;
  require(client->ChunkHierarchicalSource(&invalid_context, request, &invalid).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT && server.recognizer_calls() == parses,
          "invalid embedding options must fail before parsing");
  request.mutable_request()->mutable_embedding_options()->clear_batch_size();
  hybrid.mutable_request()->mutable_embedding_options()->set_model_id("unknown-model");
  grpc::ClientContext invalid_hybrid_context;
  require(client->ChunkHybridSource(&invalid_hybrid_context, hybrid, &hybrid_response).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT && server.recognizer_calls() == parses,
          "hybrid embedding validation must also precede parsing");

  engine->fail_on_call.store(engine->calls.load() + 2);
  grpc::ClientContext failure_context;
  parsev1::ChunkHierarchicalSourceResponse failure;
  require(client->ChunkHierarchicalSource(&failure_context, request, &failure).error_code() ==
              grpc::StatusCode::INTERNAL,
          "a failed second embedding batch must fail the whole RPC");
  require(failure.response().chunks().empty(), "a failed RPC must not return a successful prefix");

  grpc::ClientContext info_context;
  parsev1::GetServiceInfoResponse info;
  require(client->GetServiceInfo(&info_context, {}, &info).ok() &&
              info.embeddings().available() && info.embeddings().max_batch_size() == 2 &&
              info.embeddings().model().dimensions() == 384,
          "capabilities must report the loaded engine and its effective batch bound");

  engine->wait_for_cancel.store(true);
  grpc::ClientContext deadline_context;
  deadline_context.set_deadline(std::chrono::system_clock::now() + 1s);
  parsev1::ChunkHierarchicalSourceResponse deadline_response;
  require(client->ChunkHierarchicalSource(&deadline_context, request, &deadline_response).error_code() ==
              grpc::StatusCode::DEADLINE_EXCEEDED,
          "deadline must cancel an in-flight embedding RPC");
  for (int i = 0; i < 200 && !engine->cancelled_seen.load(); ++i) std::this_thread::sleep_for(5ms);
  require(engine->cancelled_seen.load(), "embedding engine did not observe RPC cancellation");
}

void verify_disabled_embeddings_on_every_chunk_rpc(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  auto client = server->unary_stub();
  const int parses = server->recognizer_calls();
  parsev1::ChunkHierarchicalSourceRequest request;
  request.mutable_request()->mutable_embedding_options()->set_enabled(true);
  grpc::ClientContext context;
  parsev1::ChunkHierarchicalSourceResponse response;
  require(client->ChunkHierarchicalSource(&context, request, &response).error_code() ==
              grpc::StatusCode::FAILED_PRECONDITION && server->recognizer_calls() == parses,
          "disabled embedding request must fail before source parsing");
  parsev1::ChunkHybridSourceRequest hybrid;
  hybrid.mutable_request()->mutable_chunking_options()->set_max_tokens(8);
  hybrid.mutable_request()->mutable_embedding_options()->set_enabled(true);
  grpc::ClientContext hybrid_context;
  parsev1::ChunkHybridSourceResponse hybrid_response;
  require(client->ChunkHybridSource(&hybrid_context, hybrid, &hybrid_response).error_code() ==
              grpc::StatusCode::FAILED_PRECONDITION,
          "hybrid must also refuse embeddings when disabled");
  grpc::ClientContext info_context;
  parsev1::GetServiceInfoResponse info;
  require(client->GetServiceInfo(&info_context, {}, &info).ok() && !info.has_embeddings(),
          "disabled service info must retain its old wire output");

  // The async and watch variants refuse the same request at submission,
  // before a task is registered.
  parsev1::ChunkHierarchicalSourceAsyncRequest async_request;
  *async_request.mutable_request() = request.request();
  parsev1::ChunkHierarchicalSourceAsyncResponse async_response;
  grpc::ClientContext async_context;
  require(client->ChunkHierarchicalSourceAsync(&async_context, async_request, &async_response).error_code() ==
              grpc::StatusCode::FAILED_PRECONDITION, "async hierarchical refuses disabled embeddings");
  parsev1::ChunkHybridSourceAsyncRequest async_hybrid;
  *async_hybrid.mutable_request() = hybrid.request();
  parsev1::ChunkHybridSourceAsyncResponse async_hybrid_response;
  grpc::ClientContext async_hybrid_context;
  require(client->ChunkHybridSourceAsync(&async_hybrid_context, async_hybrid, &async_hybrid_response).error_code() ==
              grpc::StatusCode::FAILED_PRECONDITION, "async hybrid refuses disabled embeddings");
  parsev1::WatchChunkHierarchicalSourceRequest watch_request;
  *watch_request.mutable_request() = request.request();
  grpc::ClientContext watch_context;
  auto watch = client->WatchChunkHierarchicalSource(&watch_context, watch_request);
  parsev1::WatchChunkHierarchicalSourceResponse watch_response;
  require(!watch->Read(&watch_response) && watch->Finish().error_code() == grpc::StatusCode::FAILED_PRECONDITION,
          "watch hierarchical refuses disabled embeddings");
  parsev1::WatchChunkHybridSourceRequest watch_hybrid;
  *watch_hybrid.mutable_request() = hybrid.request();
  grpc::ClientContext watch_hybrid_context;
  auto hybrid_watch = client->WatchChunkHybridSource(&watch_hybrid_context, watch_hybrid);
  parsev1::WatchChunkHybridSourceResponse watch_hybrid_response;
  require(!hybrid_watch->Read(&watch_hybrid_response) &&
              hybrid_watch->Finish().error_code() == grpc::StatusCode::FAILED_PRECONDITION,
          "watch hybrid refuses disabled embeddings");
  require(server->recognizer_calls() == parses, "no refused task parsed anything");
}

// ---------------------------------------------------------------------------
// A model pass the deployment runs without (#410). Two pages that each hold
// a paragraph, a table and a picture, so a warning raised per page would
// arrive twice. Pixel (0, 0) of each raster is its page number.

constexpr int kPassPages = 2;

class PassSource final : public grparse::PageSource {
 public:
  int page_count() const override { return kPassPages; }
  cv::Mat render_page(int page_number) const override {
    return cv::Mat(kSyntheticHeight, kSyntheticWidth, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

class PassRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    const std::string page = std::to_string(image.at<unsigned char>(0, 0));
    const auto line = [](std::string text, int left, int top, int right, int bottom) {
      return grparse::OcrLine{
          std::move(text), {{left, top}, {right, top}, {right, bottom}, {left, bottom}}, 0.9F};
    };
    return {kSyntheticWidth, kSyntheticHeight,
            {line("Findings on page " + page, 40, 100, 400, 120),
             line("Metric " + page, 40, 300, 240, 320), line("Value " + page, 320, 300, 520, 320),
             line("Total " + page, 40, 360, 240, 380), line("Sum " + page, 320, 360, 520, 380)}};
  }
};

class PassDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    std::vector<grparse::LayoutRegion> regions = {{"text", 0.9F, 36, 96, 564, 124}};
    if (floats.load()) {
      regions.push_back({"table", 0.9F, 36, 296, 564, 384});
      regions.push_back({"picture", 0.9F, 36, 500, 300, 700});
    }
    return regions;
  }
  // False leaves the pages with their paragraph alone: nothing for the
  // table or the figure pass to have worked on.
  std::atomic<bool> floats{true};
};

class PassStructurer final : public grparse::TableStructurer {
 public:
  grparse::TableStructure recognize(const cv::Mat&) override {
    grparse::TableStructure structure;
    structure.rows = 1;
    structure.cols = 1;
    structure.cells = {grparse::StructuredCell{0, 0, 1, 1, false, 0, 0, 2, 2}};
    return structure;
  }
};

class PassClassifier final : public grparse::FigureClassifierBase {
 public:
  std::vector<grparse::FigureClass> classify(const cv::Mat&) override {
    return {{"bar_chart", 0.9F}, {"other", 0.1F}};
  }
};

// TestServer's shape with only the model passes the caller names installed,
// which is how GRPARSE_LAYOUT, GRPARSE_TABLE_STRUCTURE and
// GRPARSE_FIGURE_CLASSES=off leave a deployment's scheduler.
class PassServer final {
 public:
  PassServer(bool layout, bool table_structure, bool figure_classes)
      : scheduler_(recognizer_, {2, 3, 2, 3, 2, 2, 2},
                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                     return std::make_shared<PassSource>();
                   },
                   layout ? &detector_ : nullptr, table_structure ? &structurer_ : nullptr,
                   figure_classes ? &classifier_ : nullptr),
        parser_service_(scheduler_,
                        std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{})),
        streaming_service_(scheduler_,
                           std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{})) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(&parser_service_);
    builder.RegisterService(&streaming_service_);
    server_ = builder.BuildAndStart();
    if (!server_ || port_ == 0) throw std::runtime_error("pass server failed to start");
  }

  ~PassServer() {
    server_->Shutdown(std::chrono::system_clock::now() + 2s);
    server_->Wait();
  }

  std::unique_ptr<pipestream::parse::v1::ParseStreamingService::Stub> stub() const {
    return pipestream::parse::v1::ParseStreamingService::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(port_), grpc::InsecureChannelCredentials()));
  }

  std::unique_ptr<pipestream::parse::v1::ParseService::Stub> unary_stub() const {
    return pipestream::parse::v1::ParseService::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(port_), grpc::InsecureChannelCredentials()));
  }

  void set_floats(bool floats) { detector_.floats.store(floats); }

 private:
  PassRecognizer recognizer_;
  PassDetector detector_;
  PassStructurer structurer_;
  PassClassifier classifier_;
  grparse::PageScheduler scheduler_;
  grparse::DocumentParserService parser_service_;
  grparse::DocumentStreamingService streaming_service_;
  std::unique_ptr<grpc::Server> server_;
  int port_ = 0;
};

// The pass-disabled codes among `warnings`, in the order they arrived, after
// checking each is a whole-document warning from the CV path with words for
// a person beside the code.
template <typename Warnings>
std::vector<docv1::WarningCode> disabled_pass_codes(const Warnings& warnings,
                                                    const std::string& label) {
  std::vector<docv1::WarningCode> codes;
  for (const docv1::CollectorWarning& warning : warnings) {
    if (warning.code() != docv1::WARNING_CODE_LAYOUT_PASS_DISABLED &&
        warning.code() != docv1::WARNING_CODE_TABLE_STRUCTURE_PASS_DISABLED &&
        warning.code() != docv1::WARNING_CODE_FIGURE_CLASSIFICATION_PASS_DISABLED) {
      continue;
    }
    require(warning.source().collector() == "grparse-cv",
            label + ": the CV path is the source; got " + warning.source().collector());
    require(!warning.has_page_no() && !warning.has_item_ref(),
            label + ": the warning is about the document, not one page or item: " +
                warning.ShortDebugString());
    require(warning.message().contains("this deployment runs without"),
            label + ": the message says the deployment has no such model: " + warning.message());
    codes.push_back(warning.code());
  }
  return codes;
}

std::string code_names(const std::vector<docv1::WarningCode>& codes) {
  std::string names = "[";
  for (const docv1::WarningCode code : codes) {
    names += (names.size() > 1 ? ", " : "") + docv1::WarningCode_Name(code);
  }
  return names + "]";
}

// The unary ConvertSource and the page stream of one document must raise
// exactly `expected`, each once.
void require_disabled_pass_codes(const PassServer& server,
                                 const pipestream::parse::v1::ConvertSourceRequest& request,
                                 const std::vector<docv1::WarningCode>& expected,
                                 const std::string& label) {
  auto unary = server.unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = unary->ConvertSource(&context, request, &response);
  require(status.ok(), label + ": unary conversion failed: " + status.error_message());
  const docv1::Document& document = response.response().document().doc();
  require(document.pages_size() == kPassPages, label + ": both pages were read");
  const auto unary_codes = disabled_pass_codes(document.warnings(), label + " unary");
  require(unary_codes == expected, label + ": Document.warnings carries " + code_names(expected) +
                                       ", each once; got " + code_names(unary_codes));
}

void require_streamed_disabled_pass_codes(const PassServer& server,
                                          const std::vector<docv1::WarningCode>& expected,
                                          const std::string& label) {
  auto client = server.stub();
  const StreamRun run = run_chunks(client.get(), {chunk(true)});
  require(run.status.ok(), label + ": stream failed: " + run.status.error_message());
  require(!run.events.empty() && run.events.back().has_complete(),
          label + ": the stream closes with the complete event");
  const auto& complete = run.events.back().complete();
  const auto codes = disabled_pass_codes(complete.typed_warnings(), label + " stream");
  require(codes == expected, label + ": the complete event carries " + code_names(expected) +
                                 ", each once; got " + code_names(codes));
  require(complete.typed_warnings_size() == complete.warnings_size(),
          label + ": every typed warning keeps its text twin");
}

// A pass that is off by deployment is said on every document it would have
// worked on, once per document and typed, on the unary and the streamed
// surface alike. Without layout nothing is told apart, which is one
// warning, not three: there are no tables or pictures for the other two
// passes to miss. With layout on, a document is told about the table or
// figure pass only when it holds a table or a picture and the request did
// not switch that pass off itself.
void verify_a_disabled_model_pass_is_warned_once_per_document() {
  const docv1::WarningCode layout = docv1::WARNING_CODE_LAYOUT_PASS_DISABLED;
  const docv1::WarningCode tables = docv1::WARNING_CODE_TABLE_STRUCTURE_PASS_DISABLED;
  const docv1::WarningCode figures = docv1::WARNING_CODE_FIGURE_CLASSIFICATION_PASS_DISABLED;
  {
    PassServer server(/*layout=*/false, /*table_structure=*/false, /*figure_classes=*/false);
    require_disabled_pass_codes(server, unary_request(), {layout}, "no layout");
    require_streamed_disabled_pass_codes(server, {layout}, "no layout");
  }
  {
    PassServer server(/*layout=*/true, /*table_structure=*/false, /*figure_classes=*/false);
    require_disabled_pass_codes(server, unary_request(), {tables, figures}, "layout only");
    require_streamed_disabled_pass_codes(server, {tables, figures}, "layout only");

    // The request's own false is the caller's choice, not the deployment's.
    auto declined = unary_request();
    declined.mutable_request()->mutable_options()->set_do_table_structure(false);
    require_disabled_pass_codes(server, declined, {figures}, "tables declined");
    declined.mutable_request()->mutable_options()->set_do_picture_classification(false);
    require_disabled_pass_codes(server, declined, {}, "both declined");

    // No table and no picture: neither pass had anything to work on.
    server.set_floats(false);
    require_disabled_pass_codes(server, unary_request(), {}, "paragraphs only");
    require_streamed_disabled_pass_codes(server, {}, "paragraphs only");
  }
  {
    PassServer server(/*layout=*/true, /*table_structure=*/true, /*figure_classes=*/false);
    require_disabled_pass_codes(server, unary_request(), {figures}, "no figure classifier");
  }
  {
    PassServer server(/*layout=*/true, /*table_structure=*/true, /*figure_classes=*/true);
    auto asked = unary_request();
    asked.mutable_request()->mutable_options()->set_do_table_structure(true);
    asked.mutable_request()->mutable_options()->set_do_picture_classification(true);
    require_disabled_pass_codes(server, asked, {}, "every pass on");
    require_streamed_disabled_pass_codes(server, {}, "every pass on");
  }
}

// A request that asks by name for a pass the deployment runs without is
// turned down, typed, instead of answered OK without it: do_table_structure
// and do_picture_classification set to true used to get the same document
// as a request that set neither.
void verify_an_explicit_request_for_a_disabled_pass_is_rejected() {
  namespace parsev1 = pipestream::parse::v1;
  const auto rejected = [](const PassServer& server, const parsev1::ConvertSourceRequest& request,
                           const std::string& option, const std::string& label) {
    auto client = server.unary_stub();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 20s);
    parsev1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            label + ": " + option + ": true must be rejected when the pass is off; got " +
                (status.ok() ? std::string("OK") : status.error_message()));
    require(status.error_message().contains(option),
            label + ": the message names the option: " + status.error_message());
    google::rpc::Status rich;
    parsev1::OptionRejection rejection;
    require(rich.ParseFromString(status.error_details()) && rich.details_size() == 1 &&
                rich.details(0).UnpackTo(&rejection),
            label + ": the refusal carries an OptionRejection");
    require(rejection.option_path() == option &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED &&
                rejection.rejected_value_raw() == "true",
            label + ": the OptionRejection names the option and its value; got " +
                rejection.ShortDebugString());
  };
  const auto asking = [](bool tables, bool figures) {
    auto request = unary_request();
    if (tables) request.mutable_request()->mutable_options()->set_do_table_structure(true);
    if (figures) request.mutable_request()->mutable_options()->set_do_picture_classification(true);
    return request;
  };
  {
    PassServer server(/*layout=*/true, /*table_structure=*/false, /*figure_classes=*/false);
    rejected(server, asking(true, false), "do_table_structure", "layout only");
    rejected(server, asking(false, true), "do_picture_classification", "layout only");
  }
  {
    // Without layout there are no regions for either pass to run on.
    PassServer server(/*layout=*/false, /*table_structure=*/false, /*figure_classes=*/false);
    rejected(server, asking(true, false), "do_table_structure", "no layout");
    rejected(server, asking(false, true), "do_picture_classification", "no layout");
  }
  {
    PassServer server(/*layout=*/true, /*table_structure=*/true, /*figure_classes=*/false);
    rejected(server, asking(true, true), "do_picture_classification", "no figure classifier");
  }
}

}  // namespace

// The digests the reactor feeds chunk by chunk equal the whole-upload
// functions they replace, however the upload is cut: no chunk, one, two,
// and a thousand of mixed sizes crossing the SHA-256 block boundary every
// which way.
void verify_incremental_digests_match_the_whole_upload() {
  std::string upload;
  for (int index = 0; index < 300'000; ++index) {
    upload.push_back(static_cast<char>((index * 131 + index / 7) & 0xff));
  }
  const auto check = [](const std::vector<std::string_view>& pieces, const std::string& label) {
    std::string whole;
    grparse::ContentHash fnv;
    grparse::targets::Sha256 sha;
    for (const auto piece : pieces) {
      whole.append(piece);
      fnv.update(piece);
      sha.update(piece);
    }
    require(fnv.value() == grparse::content_hash(whole),
            label + ": the incremental FNV-1a equals content_hash");
    require(sha.hex_digest() == grparse::targets::sha256_hex(whole),
            label + ": the incremental SHA-256 equals sha256_hex");
  };
  const std::string_view view(upload);
  check({}, "no chunk");
  check({view.substr(0, 1)}, "one one-byte chunk");
  check({view}, "one chunk");
  check({view.substr(0, 63), view.substr(63, 1000)}, "two chunks");
  std::vector<std::string_view> mixed;
  size_t offset = 0;
  for (size_t index = 0; index < 1000; ++index) {
    // 0, 1, 63, 64, 65 and longer pieces, so pieces end inside, on, and
    // past a block, and an empty piece lands mid-stream.
    static constexpr std::array<size_t, 8> kSizes{0, 1, 63, 64, 65, 127, 200, 500};
    const size_t size = std::min(kSizes[index % kSizes.size()] + index % 3, view.size() - offset);
    mixed.push_back(view.substr(offset, size));
    offset += size;
  }
  require(offset > 64 * 1000, "the thousand chunks cover many blocks");
  check(mixed, "a thousand mixed chunks");
  require(grparse::targets::Sha256().hex_digest() == grparse::targets::sha256_hex(""),
          "an unfed context digests the empty string");
}

// Reads any raster, the fake backend's blank white pages included.
class ConstantRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override {
    return {100, 200, {{"recognized", {{1, 2}, {20, 2}, {20, 12}, {1, 12}}, 0.9F}}};
  }
};

// A PDF streamed in chunks is hashed as it lands: the source factory gets
// the upload's SHA-256 (so no source reads the bytes again), the backend
// sees the one upload addressed by it, and the origin's binary_hash is the
// whole upload's FNV-1a. The unary CV leg hands its source the digest the
// same way, computed once per request.
void verify_stream_hands_the_chunk_digest_to_the_source() {
  grparse_test::ScopedPdfBackend pdf_backend;
  auto& backend = pdf_backend.backend();
  const std::string streamed = "%PDF-1.7\n" + std::string(5000, 's') + "\n%%EOF streamed";
  const std::string unary = "%PDF-1.7\n" + std::string(3000, 'u') + "\n%%EOF unary";
  backend.add_document(streamed, {grparse_test::text_page({"Streamed"})});
  backend.add_document(unary, {grparse_test::text_page({"Unary"})});
  ConstantRecognizer recognizer;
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
  const auto endpoints = std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{});
  grparse::DocumentParserService parser_service(scheduler, endpoints);
  grparse::DocumentStreamingService streaming_service(scheduler, endpoints);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "digest test server failed to start");
  const auto channel =
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());

  auto stream_client = pipestream::parse::v1::ParseStreamingService::NewStub(channel);
  std::vector<pipestream::parse::v1::DocumentChunk> chunks;
  for (size_t offset = 0; offset < streamed.size(); offset += 1500) {
    pipestream::parse::v1::DocumentChunk part;
    part.set_document_id("digest-stream");
    part.set_filename("digest.pdf");
    part.set_data(streamed.substr(offset, 1500));
    part.set_complete(offset + 1500 >= streamed.size());
    chunks.push_back(std::move(part));
  }
  require(chunks.size() == 4, "the PDF streams in four chunks");
  const StreamRun run = run_chunks(stream_client.get(), chunks);
  require(run.status.ok(), "digest stream failed: " + run.status.error_message());
  require(!run.events.empty() && run.events.back().has_complete() &&
              run.events.back().complete().origin().binary_hash() ==
                  grparse::content_hash(streamed),
          "the origin's binary_hash is the whole upload's FNV-1a");
  {
    std::lock_guard<std::mutex> lock(seen_mutex);
    require(seen.size() == 1 && seen.front() == grparse::targets::sha256_hex(streamed),
            "the source factory gets the streamed upload's SHA-256, once");
  }
  require(backend.uploads() == 1 &&
              backend.upload_hashes().front() == grparse::targets::sha256_hex(streamed),
          "the backend sees exactly one upload of the streamed PDF, addressed by its digest");

  auto unary_client = pipestream::parse::v1::ParseService::NewStub(channel);
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("digest.pdf");
  source->set_base64_string(grparse::encode_base64(unary.data(), unary.size()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = unary_client->ConvertSource(&context, request, &response);
  require(status.ok(), "digest unary parse failed: " + status.error_message());
  {
    std::lock_guard<std::mutex> lock(seen_mutex);
    require(seen.size() == 2 && seen.back() == grparse::targets::sha256_hex(unary),
            "the unary CV leg hands its source the request's SHA-256");
  }
  require(backend.uploads() == 2 &&
              backend.upload_hashes().back() == grparse::targets::sha256_hex(unary),
          "the backend sees exactly one upload of the unary PDF");
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

// DocumentChunk.total_bytes: the declared size is checked against the size
// limit and the in-flight budget before any data is accepted, charged once
// up front, and binding: an upload that runs past it, or completes short of
// it, fails INVALID_ARGUMENT naming the field.
void verify_stream_total_bytes_hint() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<FakeSource>();
      });
  constexpr uint64_t kBudget = 4096;
  const auto inflight = std::make_shared<grparse::InflightBytes>(kBudget);
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}),
      grparse::RepairOptions{}, inflight);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "total_bytes test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  const auto declared = [](uint64_t total, std::string data, bool complete) {
    auto value = chunk(complete);
    value.set_total_bytes(total);
    value.set_data(std::move(data));
    return value;
  };
  const auto wait_for_in_use = [&inflight](uint64_t expected) {
    for (int attempt = 0; attempt < 500 && inflight->in_use() != expected; ++attempt) {
      std::this_thread::sleep_for(10ms);
    }
    return inflight->in_use() == expected;
  };
  // A refusal that comes before the data: the client sends the declaring
  // chunk and nothing else, and the server ends the call on it alone.
  const auto refused_on_first_chunk = [&client](const pipestream::parse::v1::DocumentChunk& first) {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    stream->Write(first);
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    return stream->Finish();
  };

  {
    const grpc::Status status =
        refused_on_first_chunk(declared(501ULL * 1024U * 1024U, "", false));
    require(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED &&
                status.error_message().contains("500 MiB") &&
                status.error_message().contains("total_bytes"),
            "a declared size over the streaming limit is refused before any data: " +
                status.error_message());
  }
  {
    const grpc::Status status = refused_on_first_chunk(declared(kBudget + 1, "abc", false));
    require(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED &&
                status.error_message().contains("GRPARSE_MAX_INFLIGHT_BYTES") &&
                status.error_message().contains("total_bytes"),
            "a declared size over the in-flight budget is refused before its data is accepted: " +
                status.error_message());
    require(wait_for_in_use(0), "a refused declaration charges nothing");
  }
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    stream->Write(declared(8, std::string(16, 'x'), true));
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("total_bytes"),
            "an upload past its declared total_bytes fails by name: " + status.error_message());
  }
  {
    const StreamRun run =
        run_chunks(client.get(), {declared(64, std::string(16, 'x'), false),
                                  declared(64, std::string(16, 'y'), true)});
    require(run.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                run.status.error_message().contains("total_bytes"),
            "an upload that completes short of total_bytes fails by name: " +
                run.status.error_message());
  }
  {
    auto later = chunk(true);
    later.set_total_bytes(16);
    const StreamRun run = run_chunks(client.get(), {declared(32, "first-half-bytes", false), later});
    require(run.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                run.status.error_message().contains("total_bytes"),
            "a total_bytes that changes between chunks fails by name: " + run.status.error_message());
  }
  {
    // The whole declared size is charged on the first chunk, before the
    // rest of the data arrives, and returned when the parse is done.
    const std::string payload = "in-memory-source";
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    require(stream->Write(declared(payload.size(), payload.substr(0, 4), false)),
            "the declaring chunk goes out");
    require(wait_for_in_use(payload.size()),
            "the declared size is charged once, up front, got " +
                std::to_string(inflight->in_use()));
    auto rest = chunk(true);
    rest.set_data(payload.substr(4));
    require(stream->Write(rest), "the rest of the payload goes out");
    stream->WritesDone();
    std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
    pipestream::parse::v1::DocumentStreamEvent event;
    while (stream->Read(&event)) events.push_back(event);
    const grpc::Status status = stream->Finish();
    require(status.ok(), "an upload matching its total_bytes parses: " + status.error_message());
    require(events.size() == 4 && events.back().has_complete(),
            "three pages and the complete event");
    require(events.back().complete().origin().binary_hash() == grparse::content_hash(payload),
            "the declared upload's origin hash is its bytes' FNV-1a");
  }
  require(wait_for_in_use(0), "every declared charge is returned");
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

constexpr int kHugeCollectorItems = 50000;

docv1::Document huge_collector_document() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  auto& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(612);
  page.mutable_size()->set_height(792);
  for (int i = 0; i < kHugeCollectorItems; ++i) {
    const std::string ref = std::format("#/texts/{}", i);
    auto* base = document.add_texts()->mutable_text()->mutable_base();
    base->set_self_ref(ref);
    base->mutable_parent()->set_ref("#/body");
    base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    base->set_text(std::format("item {}", i));
    auto* prov = base->add_prov();
    prov->set_page_no(1);
    document.mutable_body()->add_children()->set_ref(ref);
  }
  return document;
}

class HugeEmailCollector final : public ai::pipestream::email::v1::EmailParseService::Service {
 public:
  grpc::Status ParseEmail(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::email::v1::ParseEmailResponse,
                               ai::pipestream::email::v1::ParseEmailRequest>* stream) override {
    ai::pipestream::email::v1::ParseEmailRequest request;
    while (stream->Read(&request)) {
    }
    // Let the CV leg start streaming pages before this 50,000-item Document
    // arrives, so a page credit can return while the collector delta computes.
    std::this_thread::sleep_for(500ms);
    ai::pipestream::email::v1::ParseEmailResponse info;
    info.mutable_email_info()->set_format(ai::pipestream::email::v1::EMAIL_FORMAT_EML);
    stream->Write(info);
    ai::pipestream::email::v1::ParseEmailResponse doc_event;
    *doc_event.mutable_document() = huge_collector_document();
    stream->Write(doc_event);
    ai::pipestream::email::v1::ParseEmailResponse trailer;
    trailer.mutable_status()->set_state(ai::pipestream::email::v1::ParseStatus::STATE_OK);
    stream->Write(trailer);
    return grpc::Status::OK;
  }
};

// A 50,000-item collector Document must not pin mutex_ while its repair
// delta computes: OnWriteDone stays under 5 ms, and a CV page credit
// returns during that computation so the scheduler can keep delivering.
void verify_collector_delta_does_not_block_write_done() {
  HugeEmailCollector email;
  grpc::ServerBuilder email_builder;
  int email_port = 0;
  email_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &email_port);
  email_builder.RegisterService(&email);
  auto email_server = email_builder.BuildAndStart();
  require(email_server && email_port != 0, "huge email collector failed to start");

  constexpr int kPages = 6;
  grparse::PageScheduler::Options options{
      .document_queue_capacity = 4,
      .render_queue_capacity = 16,
      .inference_queue_capacity = 16,
      .assembly_queue_capacity = 16,
      .render_workers = 2,
      .inference_workers = 2,
      .assembly_workers = 1,
      .page_window = 1,
  };
  auto probe = std::make_shared<grparse::StreamLockProbe>();
  class SlowPages final : public grparse::PageRecognizer {
   public:
    explicit SlowPages(grparse::StreamLockProbe& probe) : probe_(probe) {}
    grparse::OcrPage extract_page(const cv::Mat& image) override {
      const int page = image.at<unsigned char>(0, 0);
      // The first page is not recognized until the collector delta is
      // computing, so a page is always in flight when it starts and its
      // credit can return during the computation. Fixed delays could not
      // promise that: how long the huge Document takes to build, send and
      // parse against six 400 ms pages depends on the build (the Sanitizer
      // battery's slow-unwinding ASan runs take far longer than a release
      // build). The wait has its own deadline so a collector that never
      // delivers fails the checks below instead of hanging the test.
      if (!held_.exchange(true)) {
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (!probe_.collector_delta_computing.load() &&
               std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(1ms);
        }
      }
      std::this_thread::sleep_for(400ms);
      return {100, 200, {{"page-" + std::to_string(page), {{1, 2}, {20, 2}, {20, 12}, {1, 12}}}}};
    }

   private:
    grparse::StreamLockProbe& probe_;
    std::atomic<bool> held_{false};
  } recognizer(*probe);
  grparse::PageScheduler scheduler(recognizer, options,
                                   [pages = kPages](std::shared_ptr<const std::string>, bool, double,
                                                    const std::string&) {
                                     return std::make_shared<WideSource>(pages);
                                   });
  // A raw pointer: the hook lives in the probe and is only called on it, and
  // a shared_ptr capture would make the probe own itself, which LeakSanitizer
  // reports as a leak when the test returns.
  probe->on_collector_delta_compute = [self = probe.get()] {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!self->cv_credit_during_collector_delta.load() &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
  };
  grparse::CollectorTargets targets;
  targets.email = "127.0.0.1:" + std::to_string(email_port);
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  streaming_service.set_stream_lock_probe(probe);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "delta lock test server failed to start");
  grpc::ChannelArguments arguments;
  arguments.SetMaxReceiveMessageSize(64 << 20);
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateCustomChannel("127.0.0.1:" + std::to_string(port),
                                grpc::InsecureChannelCredentials(), arguments));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 60s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("huge-delta");
  source.set_filename("image.png");
  source.set_content_type("image/png");
  source.set_data("in-memory-source");
  source.add_collectors(pipestream::parse::v1::COLLECTOR_GRPARSE_CV);
  source.add_collectors(pipestream::parse::v1::COLLECTOR_EMAIL);
  source.set_complete(true);
  require(stream->Write(source), "delta lock client could not write the source chunk");
  stream->WritesDone();
  int cv_pages = 0;
  bool email_document = false;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_page() && event.page().texts_size() > 0 &&
        event.page().texts(0).text().base().text().starts_with("page-")) {
      ++cv_pages;
    }
    if (event.has_collector_document() &&
        event.collector_document().collector() == pipestream::parse::v1::COLLECTOR_EMAIL) {
      email_document = true;
    }
  }
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  email_server->Shutdown(std::chrono::system_clock::now() + 2s);
  email_server->Wait();
  require(status.ok(), "huge collector stream failed: " + status.error_message());
  require(email_document, "the huge email collector Document reached the stream");
  require(cv_pages == kPages, "every CV page streamed beside the huge collector document");
  const uint64_t waited_ns = probe->max_write_done_wait_ns.load();
  require(waited_ns < 5'000'000,
          "OnWriteDone waited " + std::to_string(waited_ns) +
              " ns for mutex_ while the collector delta computed");
  require(probe->cv_credit_during_collector_delta.load(),
          "a CV page credit returned while the collector delta was computing");
}

// Cancelling while the fold delta is computing finishes CANCELLED and
// never emits the repair event the computation would have queued.
void verify_cancel_during_fold_delta_skips_repair() {
  auto probe = std::make_shared<grparse::StreamLockProbe>();
  std::mutex gate;
  std::condition_variable changed;
  bool computing = false;
  bool release = false;
  probe->on_fold_delta_compute = [&] {
    std::unique_lock<std::mutex> lock(gate);
    computing = true;
    changed.notify_all();
    changed.wait(lock, [&] { return release; });
  };

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<FakeSource>();
      });
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  streaming_service.set_stream_lock_probe(probe);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "cancel-during-delta server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = client->StreamProcessDocument(&context);
  auto source = chunk(true);
  require(stream->Write(source), "cancel-during-delta client could not write");
  stream->WritesDone();

  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  std::thread reader([&] {
    pipestream::parse::v1::DocumentStreamEvent event;
    while (stream->Read(&event)) events.push_back(std::move(event));
  });
  {
    std::unique_lock<std::mutex> lock(gate);
    require(changed.wait_for(lock, 10s, [&] { return computing; }),
            "the fold delta never started computing");
  }
  context.TryCancel();
  {
    std::lock_guard<std::mutex> lock(gate);
    release = true;
    changed.notify_all();
  }
  reader.join();
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(status.error_code() == grpc::StatusCode::CANCELLED,
          "cancel during fold delta finishes CANCELLED: " + status.error_message());
  for (const auto& event : events) {
    require(!event.has_repair(), "cancel during fold delta emits no repair event");
  }
}

int main() {
  return grparse_test::run_test_main("streaming-service-test", {
      [] {
        // Remote services on: the parity checks send Docling's
        // picture_description_api; the default-off gate has its own server.
        TestServer server(0ms, false, {}, /*remote_services=*/true);
        verify_ordered_page_stream(&server);
        verify_data_after_complete_is_rejected(&server);
        verify_unary_uses_scheduler_and_shared_assembly(&server);
        verify_stream_document_inline_sources(&server);
        verify_stream_document_types_a_partial_conversion(&server);
        verify_stream_document_refuses_requests(&server);
        verify_stream_document_cancels_with_the_client();
        verify_unsupported_options_are_rejected(&server);
        verify_a_calendar_input_is_not_implemented(&server);
        verify_parity_options_and_confidence(&server);
        verify_remote_services_are_opt_in();
        verify_recognition_options_steer_the_cv_leg(&server);
        verify_unary_multi_format_exports(&server);
        verify_unary_zip_target_delivers_an_archive(&server);
        verify_unary_repository_target_is_refused_or_reported(&server);
        verify_unary_unimplemented_targets_are_refused(&server);
        verify_stream_resolves_recognition_options();
        verify_stream_carries_source_warnings_typed();
        verify_a_cut_off_table_structure_decode_reaches_the_caller_typed();
        verify_unary_digital_path_bypasses_ocr();
        verify_a_failed_sharper_picture_render_reaches_the_caller_typed();
        verify_wide_page_window_streams_completely();
        verify_deadline_cancels_scheduler_work();
        verify_unary_storage_suffix_routes_in_process(&server);
        verify_render_omissions_reach_the_caller(&server);
        verify_stream_document_reports_render_omissions(&server);
        verify_stream_storage_content_type_routes_in_process(&server);
        verify_structure_validation_on_the_wire(&server);
        verify_table_cell_limits_on_the_wire(&server);
        verify_stream_document_sends_the_whole_conversion(&server);
        verify_ignored_options_are_noticed_on_every_surface(&server);
        verify_get_service_info(&server);
        verify_unary_callback_path_admits_concurrent_conversions();
        verify_unary_cancellation_finishes_without_wedging();
        verify_pdf_fast_path_skips_the_cv_pipeline();
        verify_unary_parse_says_when_enrichment_crops_are_missing();
        verify_enrichment_without_a_service_is_partial();
        verify_pdf_formula_enrichment_leaves_a_fold_without_formulas();
        verify_stream_holds_a_collectors_data_uri_image_as_bytes();
        verify_pdf_searchable_scan_takes_the_cv_path();
        verify_pdf_classification_restricts_recognition();
        verify_pdf_ocr_recommendation_takes_the_cv_path();
        verify_streaming_pdf_ocr_recommendation_takes_the_cv_path();
        verify_streaming_forced_ocr_starts_before_the_inspector_trailer();
        verify_pdf_mixed_recommendation_stays_on_named_pages();
        verify_pdf_template_form_recommendation_forces_every_page();
        verify_pdf_mixed_recommendation_without_reasons_forces_every_page();
        verify_streaming_pdf_mixed_recommendation_stays_on_named_pages();
        verify_streamed_cv_route_carries_what_the_unary_route_does();
        verify_unary_inspector_catalog_skips_the_backend();
        verify_unary_backend_catalog_fills_when_no_inspector_ran();
        verify_streamed_backend_catalog_lands_on_pages();
        verify_stream_without_repair_keeps_catalog_warnings();
        verify_submitted_early_still_carries_inspector_page_labels();
        verify_streamed_inspector_page_labels_land_on_page_events();
        verify_streamed_pdf_fallback_is_a_typed_warning();
        verify_inspector_failure_after_an_early_cv_start_is_a_typed_warning();
        verify_stream_carries_what_the_unary_claims_hold();
        verify_streamed_fast_path_carries_the_form_fields();
        verify_streamed_fast_path_runs_the_enrichment_leg();
        verify_enrichment_timeout_fails_request_and_stream();
        verify_streamed_cv_route_runs_the_enrichment_leg();
        verify_streamed_enrichment_failure_is_stated();
        verify_stream_names_the_unary_steps_it_does_not_run();
        verify_pdf_collector_failure_degrades_to_the_cv_path();
        verify_queued_then_cancelled_call_never_dials_a_collector();
        verify_remote_legs_get_a_per_call_document_id();
        {
          FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
          PdfInspectorServer inspector_server(&inspector);
          verify_collector_pages_return_no_scheduler_credit(inspector_server.target());
        }
        verify_stream_rejects_invalid_collectors(&server);
        verify_document_timeout_bounds_the_cv_leg();
        verify_stream_document_timeout_bounds_the_cv_leg();
        verify_stream_page_range_emits_original_numbers();
        verify_stream_ebcdic_layout_and_lol_html_options();
        verify_stream_options_render_scale_reaches_unlimited_ocr();
        verify_stream_rejects_scalar_and_options_conflicts(&server);
        verify_inflight_byte_budget();
        verify_incremental_digests_match_the_whole_upload();
        verify_stream_hands_the_chunk_digest_to_the_source();
        verify_stream_total_bytes_hint();
        verify_remote_source_is_charged_after_the_fetch();
        verify_remote_fetches_wait_for_a_slot();
        verify_stream_document_fetches_remote_sources();
        verify_convert_task_matches_the_unary_conversion(&server);
        verify_watch_streams_the_task_to_its_end(&server);
        verify_task_registry_bounds();
        verify_finished_watch_frees_its_place_before_its_status_is_sent();
        verify_stream_chunks_holds_the_fetched_charge_until_written();
        verify_streaming_pdf_fast_path_emits_the_collector_document();
        verify_streaming_pdf_fast_path_projects_pages();
        verify_collector_document_moves_into_its_event();
        verify_streaming_pdf_fast_path_streams_page_by_page();
        verify_streaming_pdf_hands_the_rest_to_the_cv_path();
        verify_streaming_pdf_page_by_page_names_the_page_without_a_preview();
        verify_streaming_pdf_handed_to_the_cv_path_keeps_the_preview_warning();
        verify_streamed_pages_plus_repair_rebuild_the_document();
        verify_collector_delta_does_not_block_write_done();
        verify_cancel_during_fold_delta_skips_repair();
        verify_stream_is_invariant_under_worker_counts();
        verify_repair_delta_opt_out_keeps_no_fold();
        verify_structure_validation_reaches_cv_pages();
        verify_streaming_pdf_fast_path_renders_previews();
        verify_streaming_pdf_fast_path_skips_previews_when_off();
        verify_unary_pdf_fast_path_names_the_page_without_a_preview();
        verify_unary_pdf_fast_path_says_when_no_preview_could_be_rendered();
        verify_unary_pdf_fast_path_renders_previews_of_an_encrypted_pdf();
        verify_streaming_pdf_fast_path_names_the_page_without_a_preview();
        verify_pdf_without_backend_fails_precondition();
        verify_streaming_pdf_classification_restricts_recognition();
        verify_pages_stream_before_the_document_finishes();
        verify_routed_scan_pages_stream_before_the_document_finishes();
        verify_stream_charge_follows_the_bytes();
        verify_stream_chunks_returns_its_charge_when_the_reader_cancels();
        verify_streaming_pdf_router_cancels_with_the_client();
        verify_stream_admission_cap();
        verify_finished_stream_frees_its_slot_before_its_status_is_sent();
        verify_refused_leg_is_a_capacity_failure();
        verify_stream_threads_stay_bounded_under_load();
        verify_hierarchical_chunk_rpc_carries_digest_and_offsets(&server);
        verify_hybrid_chunk_rpc_merges_and_validates(&server);
        verify_stream_chunks_matches_the_unary_chunkers(&server);
        verify_the_retired_chunk_maps_are_off_the_wire();
        verify_vlm_pipeline_document_carries_the_parse_identity();
        verify_vlm_pipeline_losses_reach_the_caller_typed();
        verify_vlm_pipeline_oversized_page_fails_alone_typed();
        verify_vlm_pipeline_response_carries_text_offsets();
        verify_chunk_rpcs_refuse_targets_and_surface_failures(&server);
        verify_chunk_embeddings_rpc();
        verify_disabled_embeddings_on_every_chunk_rpc(&server);
        verify_a_disabled_model_pass_is_warned_once_per_document();
        verify_an_explicit_request_for_a_disabled_pass_is_rejected();
      },
  });
}
