// What bounds the streams a server holds: the admission cap, the slots, the
// threads and the cancelled legs.

#include "cases.h"
#include "pdf.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <print>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/email/v1/email_service.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/confluence_storage_format.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"

namespace streaming_service_test {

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

namespace {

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

}  // namespace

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

namespace {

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

}  // namespace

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

namespace {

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

}  // namespace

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

namespace {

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

}  // namespace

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

}  // namespace streaming_service_test
