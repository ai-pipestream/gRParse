// The in-flight byte budget and remote sources: what is charged, when it is
// returned, and the fetch slots.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "../../src/source_parse.h"
#include "support/check.h"
#include "support/loopback_http.h"

namespace streaming_service_test {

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

namespace {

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

void wait_for_charges_returned(const grparse::InflightBytes& inflight, const std::string& label) {
  for (int attempt = 0; attempt < 200 && inflight.in_use() != 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(inflight.in_use() == 0, label);
}

}  // namespace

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

namespace {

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

}  // namespace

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

}  // namespace streaming_service_test
