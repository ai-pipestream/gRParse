#pragma once

// What several of the streaming service's test files share: fake sources and
// recognizers, the test servers, and the calls the cases are made of.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <google/protobuf/message.h>
#include <google/protobuf/repeated_ptr_field.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "grparse/structure_rules.h"
#include "../../src/task_registry.h"
#include "support/check.h"

namespace streaming_service_test {

using namespace std::chrono_literals;
namespace docv1 = ai::pipestream::document::v1;
namespace pipestream = ai::pipestream;

using grparse_test::require;
using grparse_test::require_equal;

// Field-wise message equality. Serialized bytes are not a stable identity:
// protobuf map fields (Chunk.metadata, Chunk.typed_metadata) iterate in a
// per-instance randomized order, so two equal messages built separately can
// serialize differently.
bool same_message(const google::protobuf::Message& a, const google::protobuf::Message& b);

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

inline grparse::CollectorTargets targets_with_remote_services(bool enabled) {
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

inline pipestream::parse::v1::DocumentChunk chunk(bool complete) {
  pipestream::parse::v1::DocumentChunk value;
  value.set_document_id("contract-test");
  value.set_filename("image.png");
  value.set_content_type("image/png");
  value.set_data("in-memory-source");
  value.set_complete(complete);
  return value;
}

inline pipestream::parse::v1::ConvertSourceRequest unary_request() {
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("image.png");
  source->set_base64_string("bWVtb3J5");
  request.mutable_request()->mutable_options()->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_TEXT);
  return request;
}

// One StreamDocument call, read to the end.
struct EnvelopeRun {
  std::vector<pipestream::parse::v1::StreamDocumentResponse> envelopes;
  grpc::Status status;
};

inline EnvelopeRun run_stream_document(pipestream::parse::v1::ParseStreamingService::Stub* client,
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

inline pipestream::parse::v1::StreamDocumentRequest stream_document_request(
    const pipestream::parse::v1::ConvertSourceRequest& convert) {
  pipestream::parse::v1::StreamDocumentRequest request;
  *request.mutable_request() = convert.request();
  return request;
}

// Every envelope echoes the request_id (or carries none when the request
// set none) and the sequence counts 1, 2, 3, ... with no gap.
inline void require_envelope_order(const EnvelopeRun& run, const std::optional<std::string>& request_id,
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

struct StreamRun {
  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  grpc::Status status;
};

inline StreamRun run_chunks(pipestream::parse::v1::ParseStreamingService::Stub* client,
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

// A storage body small enough to pin exactly: one heading, one paragraph
// with inline formatting, one task.
inline constexpr char kStorageBody[] =
    "<h1>Runbook</h1><p>step <strong>one</strong></p>"
    "<ac:task-list><ac:task><ac:task-status>complete</ac:task-status>"
    "<ac:task-body>done</ac:task-body></ac:task></ac:task-list>";

// The structural rules reach the wire on both surfaces: REPORT returns
// exactly the findings the library computes on the returned document,
// ENFORCE fails exactly when there are any, the default leaves the response
// without findings, and a contradictory option is refused by name.
inline std::vector<std::pair<int, std::string>> local_findings(const docv1::Document& document) {
  std::vector<std::pair<int, std::string>> out;
  for (const auto& finding : grparse::docling_structure_findings(document)) {
    out.emplace_back(static_cast<int>(finding.rule), finding.self_ref);
  }
  return out;
}

inline std::vector<std::pair<int, std::string>> wire_findings(
    const google::protobuf::RepeatedPtrField<pipestream::parse::v1::StructureFinding>& findings) {
  std::vector<std::pair<int, std::string>> out;
  for (const auto& finding : findings) out.emplace_back(finding.rule(), finding.self_ref());
  return out;
}

// The table cell limits reach the wire on both surfaces: unary through
// ConvertDocumentOptions.structure_table_cell_limits (field 66), the stream
// through DocumentChunk.structure_table_cell_limits (field 14). A 2x2 table
// is over a per-table limit of 3 (TABLE_CELLS_OVER_LIMIT) and over a total
// limit of 3 with a per-table limit of 10 (TOTAL_TABLE_CELLS_OVER_LIMIT);
// the default limits find nothing.
inline constexpr char kStorageTable[] =
    "<p>before</p><table><tbody><tr><th>a</th><th>b</th></tr>"
    "<tr><td>c</td><td>d</td></tr></tbody></table>";

inline std::vector<int> rules_on_the_wire(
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
inline void wait_until(const std::function<bool()>& done, const std::string& label) {
  for (int attempt = 0; attempt < 10000 && !done(); ++attempt) {
    std::this_thread::sleep_for(1ms);
  }
  require(done(), label);
}

inline constexpr int kSyntheticWidth = 600;

inline constexpr int kSyntheticHeight = 800;

}  // namespace streaming_service_test
