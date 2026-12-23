// Asynchronous conversions: the task registry, its polls and its watches.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "../../src/task_registry.h"
#include "support/check.h"

namespace streaming_service_test {
namespace {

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

}  // namespace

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

}  // namespace streaming_service_test
