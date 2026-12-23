// The task RPCs: submitting a conversion to run after the call has ended,
// and polling, watching and collecting it.

#include "grparse/document_parser_service.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <exception>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <grpcpp/alarm.h>
#include <grpcpp/grpcpp.h>

#include "../chunking/chunker.h"
#include "../parse_support.h"
#include "../source_parse.h"
#include "../task_registry.h"
#include "rpc_support.h"

namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

// A task's failure phase: admission while nothing was dialed, execution
// after.
pipestream::parse::v1::FailurePhase task_failure_phase(const SourceParse& parsed) {
  return parsed.collectors_ran ? pipestream::parse::v1::FAILURE_PHASE_EXECUTION
                               : pipestream::parse::v1::FAILURE_PHASE_ADMISSION;
}

// Where a status sits in a task's life; a watcher passes each rank once,
// in order, whichever of the registry's notification and its own
// subscription snapshot reaches it first.
int task_rank(pipestream::parse::v1::TaskStatus status) {
  switch (status) {
    case pipestream::parse::v1::TASK_STATUS_PENDING: return 1;
    case pipestream::parse::v1::TASK_STATUS_STARTED: return 2;
    case pipestream::parse::v1::TASK_STATUS_SUCCESS:
    case pipestream::parse::v1::TASK_STATUS_FAILURE: return 3;
    default: return 0;
  }
}

// A Watch* stream: the task's status when the watch began, then every
// status it takes after, written one at a time; the stream closes OK once
// the terminal status is written. The registry calls the listener under
// its own lock, so unwatch in OnDone returning means no listener is
// running into this reactor or ever will again. Finish runs from the
// constructor or a reaction only, never from the listener.
//
// The watcher's place under GRPARSE_MAX_WATCHERS is returned before Finish
// on every path, so a client that has seen its watch end can open the next:
// the registry drops it with the terminal status, and a watch that ends
// early leaves the registry first. Only a cancel the client itself made is
// known to the client before the server, and so before the place is back.
template <typename Response>
class TaskWatchReactor final : public grpc::ServerWriteReactor<Response> {
 public:
  explicit TaskWatchReactor(grpc::Status refused) { this->Finish(std::move(refused)); }

  TaskWatchReactor(TaskRegistry& tasks, const std::string& task_id) {
    auto subscribed = tasks.watch(task_id, [this](const TaskRegistry::Status& status) {
      std::lock_guard<std::mutex> lock(mutex_);
      queue_locked(status);
    });
    if (!subscribed.has_value()) {
      this->Finish(subscribed.error());
      return;
    }
    tasks_ = &tasks;
    token_ = subscribed->token;
    std::lock_guard<std::mutex> lock(mutex_);
    queue_locked(subscribed->current);
  }

  void OnWriteDone(bool ok) override {
    if (!ok) leave();
    std::lock_guard<std::mutex> lock(mutex_);
    write_in_flight_ = false;
    if (!pending_.empty()) pending_.pop_front();
    if (!ok) {
      finish_locked(grpc::Status(grpc::StatusCode::CANCELLED, "the watcher stopped reading"));
      return;
    }
    pump_locked();
  }

  void OnCancel() override {
    leave();
    std::lock_guard<std::mutex> lock(mutex_);
    finish_locked(grpc::Status(grpc::StatusCode::CANCELLED, "watch cancelled"));
  }

  void OnDone() override {
    // Nearly always a no-op by now. What it still buys is the wait: once it
    // returns no listener is running into the reactor being deleted.
    leave();
    delete this;
  }

 private:
  // Ends the subscription, if the task's end has not already. Never called
  // under mutex_: the listener takes that under the registry's lock.
  void leave() {
    if (tasks_ != nullptr) tasks_->unwatch(token_);
  }

  void queue_locked(const TaskRegistry::Status& status) {
    const int rank = task_rank(status.task_status());
    if (rank <= last_rank_ || finished_) return;
    last_rank_ = rank;
    Response message;
    *message.mutable_response() = status;
    pending_.push_back(std::move(message));
    if (TaskRegistry::terminal(status.task_status())) terminal_queued_ = true;
    if (!write_in_flight_) {
      write_in_flight_ = true;
      this->StartWrite(&pending_.front());
    }
  }

  // Called from reactions only: the next write, or the close once the
  // terminal status went out.
  void pump_locked() {
    if (finished_ || write_in_flight_) return;
    if (pending_.empty()) {
      if (terminal_queued_) finish_locked(grpc::Status::OK);
      return;
    }
    write_in_flight_ = true;
    this->StartWrite(&pending_.front());
  }

  void finish_locked(grpc::Status status) {
    if (finished_) return;
    finished_ = true;
    this->Finish(std::move(status));
  }

  TaskRegistry* tasks_ = nullptr;
  uint64_t token_ = 0;
  std::mutex mutex_;
  std::deque<Response> pending_;
  bool write_in_flight_ = false;
  bool terminal_queued_ = false;
  bool finished_ = false;
  int last_rank_ = 0;
};

// PollTaskStatus with a wait_time: answers the moment the task finishes,
// or with its status when the wait runs out, holding no thread meanwhile
// (a registry listener and a callback alarm). Finish runs once, under the
// reactor's lock; OnDone first detaches the alarm and unwatches, which
// waits out a listener or an alarm callback already running.
//
// The poll's place under GRPARSE_MAX_WATCHERS is returned before Finish on
// every path, so a client that has its answer can poll again at once: the
// registry drops the subscription with the terminal status, a task that had
// already finished never took one, and a wait that ran out or was cancelled
// unwatches before it answers.
class TaskPollReactor final : public grpc::ServerUnaryReactor {
 public:
  TaskPollReactor(TaskRegistry& tasks, const std::string& task_id,
                  std::chrono::milliseconds wait,
                  pipestream::parse::v1::PollTaskStatusResponse* response)
      : response_(response), timer_(std::make_shared<Timer>()) {
    auto subscribed = tasks.watch(task_id, [this](const TaskRegistry::Status& status) {
      if (TaskRegistry::terminal(status.task_status())) answer(status);
    });
    if (!subscribed.has_value()) {
      Finish(subscribed.error());
      return;
    }
    tasks_ = &tasks;
    token_ = subscribed->token;
    if (TaskRegistry::terminal(subscribed->current.task_status())) {
      answer(subscribed->current);
      return;
    }
    timer_->reactor = this;
    timer_->fallback = subscribed->current;
    alarm_.Set(std::chrono::system_clock::now() + wait,
               [timer = timer_, tasks = tasks_, token = token_, task_id](bool fired) {
                 if (!fired) return;
                 // Unwatched and read before the timer's lock: the
                 // registry's lock is never taken under it. From here the
                 // listener cannot answer, so the status read next is the
                 // one this poll answers with unless it already did.
                 tasks->unwatch(token);
                 const auto status = tasks->status(task_id);
                 std::lock_guard<std::mutex> lock(timer->mutex);
                 if (timer->reactor == nullptr) return;
                 timer->reactor->answer(status.value_or(timer->fallback));
               });
  }

  void OnCancel() override {
    // Before mutex_, which the listener takes under the registry's lock.
    if (tasks_ != nullptr) tasks_->unwatch(token_);
    std::lock_guard<std::mutex> lock(mutex_);
    if (answered_) return;
    answered_ = true;
    Finish(grpc::Status(grpc::StatusCode::CANCELLED, "poll cancelled"));
  }

  void OnDone() override {
    {
      std::lock_guard<std::mutex> lock(timer_->mutex);
      timer_->reactor = nullptr;
    }
    alarm_.Cancel();
    if (tasks_ != nullptr) tasks_->unwatch(token_);
    delete this;
  }

 private:
  struct Timer {
    std::mutex mutex;
    TaskPollReactor* reactor = nullptr;
    TaskRegistry::Status fallback;
  };

  void answer(const TaskRegistry::Status& status) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (answered_) return;
    answered_ = true;
    *response_->mutable_response() = status;
    Finish(grpc::Status::OK);
  }

  pipestream::parse::v1::PollTaskStatusResponse* response_;
  TaskRegistry* tasks_ = nullptr;
  uint64_t token_ = 0;
  std::shared_ptr<Timer> timer_;
  grpc::Alarm alarm_;
  std::mutex mutex_;
  bool answered_ = false;
};

}  // namespace

void DocumentParserService::set_task_options(const TaskRegistryOptions& options) {
  tasks_ = std::make_unique<TaskRegistry>(options, inflight_);
}

grpc::Status DocumentParserService::validate_convert_task(
    const pipestream::parse::v1::ConvertDocumentRequest& request, const std::string& surface) {
  if (request.sources_size() != 1) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + " currently accepts exactly one source");
  }
  return validate_options(request.options(), surface);
}

template <typename ChunkRequest>
grpc::Status DocumentParserService::validate_chunk_task(const ChunkRequest& request,
                                                        const std::string& surface) {
  // In the order the synchronous chunk RPC checks, so both refuse a request
  // with the same status.
  if (grpc::Status target = refuse_target(request.target(), surface); !target.ok()) return target;
  if constexpr (std::is_same_v<ChunkRequest, pipestream::parse::v1::HybridChunkRequest>) {
    if (grpc::Status budget = chunking::validate_hybrid_options(request.chunking_options());
        !budget.ok()) {
      return budget;
    }
  }
  if (grpc::Status embedding = embedder_.validate(request.embedding_options()); !embedding.ok()) {
    return embedding;
  }
  if (request.sources_size() != 1) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + " currently accepts exactly one source");
  }
  return validate_options(request.convert_options(), surface);
}

std::expected<pipestream::parse::v1::TaskStatusPollResponse, grpc::Status>
DocumentParserService::submit_task(grpc::CallbackServerContext* context,
                                   pipestream::parse::v1::TaskType kind, uint64_t charge,
                                   TaskWork work) {
  // The submitting call ends before the parse starts, so what the parse
  // would read off it is read now.
  DocumentPasswords passwords;
  if (grpc::Status read = read_document_passwords(*context, &passwords); !read.ok()) {
    return std::unexpected(read);
  }
  auto held = InflightCharge::acquire(inflight_, charge);
  if (!held.has_value()) {
    return std::unexpected(
        grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                     "in-flight document bytes would exceed GRPARSE_MAX_INFLIGHT_BYTES"));
  }
  auto created = tasks_->create(kind);
  if (!created.has_value()) return std::unexpected(created.error());
  const std::string task_id = created->task_id();
  // Shared because std::function must stay copyable; the task going away
  // returns the request's charge.
  auto request_charge = std::make_shared<InflightCharge>(std::move(*held));
  const bool queued = executor_.submit(
      [this, task_id, work = std::move(work), request_charge,
       call = ParseCall(tasks_->stop_flag(), std::move(passwords))] {
        // Inside the try on purpose: start() tells the task's watchers, and
        // a throw from there must end the task as failed, not leave it
        // pending for ever with only the executor's escape counter to say so.
        try {
          tasks_->start(task_id);
          work(call, task_id);
        } catch (...) {
          tasks_->fail(task_id, status_from_exception(std::current_exception()),
                       pipestream::parse::v1::FAILURE_PHASE_EXECUTION);
        }
      });
  if (!queued) {
    tasks_->erase(task_id);
    return std::unexpected(grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                                        "conversion executor is saturated"));
  }
  return *created;
}

DocumentParserService::TaskWork DocumentParserService::convert_task(
    const pipestream::parse::v1::ConvertDocumentRequest& request, const std::string& surface) {
  return [this, request = std::make_shared<const pipestream::parse::v1::ConvertDocumentRequest>(
                    request),
          surface](const ParseCall& call, const std::string& task_id) {
    const auto started = std::chrono::steady_clock::now();
    SourceParse parsed;
    parsed.doctype = request_doctype(request->sources());
    bool partial_success = false;
    pipestream::parse::v1::ConvertDocumentResponse converted;
    const grpc::Status status =
        convert_source(call, *request, surface, &parsed, &converted, &partial_success);
    record_rpc_completion(parsed, status, partial_success, started);
    if (status.ok()) {
      tasks_->succeed(task_id, std::move(converted));
    } else {
      tasks_->fail(task_id, status, task_failure_phase(parsed));
    }
  };
}

DocumentParserService::TaskWork DocumentParserService::hierarchical_task(
    const pipestream::parse::v1::HierarchicalChunkRequest& request, const std::string& surface) {
  return [this, request = std::make_shared<const pipestream::parse::v1::HierarchicalChunkRequest>(
                    request),
          surface](const ParseCall& call, const std::string& task_id) {
    const auto started = std::chrono::steady_clock::now();
    SourceParse parsed;
    parsed.doctype = request_doctype(request->sources());
    std::vector<pipestream::parse::v1::Chunk> chunks;
    pipestream::parse::v1::ChunkDocumentResponse chunked;
    const grpc::Status status =
        chunk_hierarchical_source(call, *request, surface, &parsed, &chunks, &chunked);
    record_rpc_completion(parsed, status, !parsed.result.failures.empty(), started);
    if (!status.ok()) {
      tasks_->fail(task_id, status, task_failure_phase(parsed));
      return;
    }
    for (auto& chunk : chunks) *chunked.add_chunks() = std::move(chunk);
    tasks_->succeed(task_id, std::move(chunked));
  };
}

DocumentParserService::TaskWork DocumentParserService::hybrid_task(
    const pipestream::parse::v1::HybridChunkRequest& request, const std::string& surface) {
  return [this, request = std::make_shared<const pipestream::parse::v1::HybridChunkRequest>(
                    request),
          surface](const ParseCall& call, const std::string& task_id) {
    const auto started = std::chrono::steady_clock::now();
    SourceParse parsed;
    parsed.doctype = request_doctype(request->sources());
    std::vector<pipestream::parse::v1::Chunk> chunks;
    pipestream::parse::v1::ChunkDocumentResponse chunked;
    const grpc::Status status =
        chunk_hybrid_source(call, *request, surface, &parsed, &chunks, &chunked);
    record_rpc_completion(parsed, status, !parsed.result.failures.empty(), started);
    if (!status.ok()) {
      tasks_->fail(task_id, status, task_failure_phase(parsed));
      return;
    }
    for (auto& chunk : chunks) *chunked.add_chunks() = std::move(chunk);
    tasks_->succeed(task_id, std::move(chunked));
  };
}

grpc::ServerUnaryReactor* DocumentParserService::ConvertSourceAsync(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::ConvertSourceAsyncRequest* request,
    pipestream::parse::v1::ConvertSourceAsyncResponse* response) {
  const std::string surface = "ConvertSourceAsync";
  if (grpc::Status valid = validate_convert_task(request->request(), surface); !valid.ok()) {
    return finish_inline(context, std::move(valid));
  }
  auto submitted = submit_task(context, pipestream::parse::v1::TASK_TYPE_CONVERT,
                               request->ByteSizeLong() +
                                   decoded_source_bytes(request->request().sources()),
                               convert_task(request->request(), surface));
  if (!submitted.has_value()) return finish_inline(context, submitted.error());
  *response->mutable_response() = std::move(*submitted);
  return finish_inline(context, grpc::Status::OK);
}

grpc::ServerUnaryReactor* DocumentParserService::ChunkHierarchicalSourceAsync(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::ChunkHierarchicalSourceAsyncRequest* request,
    pipestream::parse::v1::ChunkHierarchicalSourceAsyncResponse* response) {
  const std::string surface = "ChunkHierarchicalSourceAsync";
  if (grpc::Status valid = validate_chunk_task(request->request(), surface); !valid.ok()) {
    return finish_inline(context, std::move(valid));
  }
  auto submitted =
      submit_task(context, pipestream::parse::v1::TASK_TYPE_CHUNK,
                  chunk_charge(*request, request->request().sources()),
                  hierarchical_task(request->request(), surface));
  if (!submitted.has_value()) return finish_inline(context, submitted.error());
  *response->mutable_response() = std::move(*submitted);
  return finish_inline(context, grpc::Status::OK);
}

grpc::ServerUnaryReactor* DocumentParserService::ChunkHybridSourceAsync(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::ChunkHybridSourceAsyncRequest* request,
    pipestream::parse::v1::ChunkHybridSourceAsyncResponse* response) {
  const std::string surface = "ChunkHybridSourceAsync";
  if (grpc::Status valid = validate_chunk_task(request->request(), surface); !valid.ok()) {
    return finish_inline(context, std::move(valid));
  }
  auto submitted = submit_task(context, pipestream::parse::v1::TASK_TYPE_CHUNK,
                               chunk_charge(*request, request->request().sources()),
                               hybrid_task(request->request(), surface));
  if (!submitted.has_value()) return finish_inline(context, submitted.error());
  *response->mutable_response() = std::move(*submitted);
  return finish_inline(context, grpc::Status::OK);
}

grpc::ServerUnaryReactor* DocumentParserService::PollTaskStatus(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::PollTaskStatusRequest* request,
    pipestream::parse::v1::PollTaskStatusResponse* response) {
  const auto& poll = request->request();
  const double wait_seconds = poll.wait_time();
  if (!std::isfinite(wait_seconds) || wait_seconds < 0) {
    return finish_inline(context,
                         grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                      "PollTaskStatus wait_time must be a non-negative number of "
                                      "seconds"));
  }
  if (wait_seconds > 0) {
    // At most a day: the call's own deadline ends a shorter wait anyway.
    const auto wait = std::chrono::milliseconds(
        static_cast<int64_t>(std::min(wait_seconds, 86400.0) * 1000.0));
    return new TaskPollReactor(*tasks_, poll.task_id(), wait, response);
  }
  const auto status = tasks_->status(poll.task_id());
  if (!status.has_value()) {
    return finish_inline(context, grpc::Status(grpc::StatusCode::NOT_FOUND,
                                               "no task " + poll.task_id() +
                                                   " (unknown, expired, or cleared; task ids "
                                                   "are per process and do not survive a "
                                                   "restart)"));
  }
  *response->mutable_response() = *status;
  return finish_inline(context, grpc::Status::OK);
}

grpc::ServerUnaryReactor* DocumentParserService::GetConvertResult(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::GetConvertResultRequest* request,
    pipestream::parse::v1::GetConvertResultResponse* response) {
  auto result = tasks_->convert_result(request->request().task_id());
  if (!result.has_value()) return finish_inline(context, result.error());
  // Checked on the stored result before it is copied into the response.
  if (grpc::Status fits = refuse_oversized_response(**result, response_byte_cap_,
                                                    "GetConvertResult");
      !fits.ok()) {
    return finish_inline(context, std::move(fits));
  }
  *response->mutable_response() = **result;
  return finish_inline(context, grpc::Status::OK);
}

grpc::ServerUnaryReactor* DocumentParserService::GetChunkResult(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::GetChunkResultRequest* request,
    pipestream::parse::v1::GetChunkResultResponse* response) {
  auto result = tasks_->chunk_result(request->request().task_id());
  if (!result.has_value()) return finish_inline(context, result.error());
  if (grpc::Status fits =
          refuse_oversized_response(**result, response_byte_cap_, "GetChunkResult");
      !fits.ok()) {
    return finish_inline(context, std::move(fits));
  }
  *response->mutable_response() = **result;
  return finish_inline(context, grpc::Status::OK);
}

grpc::ServerUnaryReactor* DocumentParserService::ClearResults(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::ClearResultsRequest* request,
    pipestream::parse::v1::ClearResultsResponse* response) {
  const double older_than = request->has_older_than() ? request->older_than() : 3600.0;
  if (!std::isfinite(older_than) || older_than < 0) {
    return finish_inline(context,
                         grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                      "ClearResults older_than must be a non-negative number of "
                                      "seconds"));
  }
  tasks_->clear(std::chrono::milliseconds(
      static_cast<int64_t>(std::min(older_than, 1e12) * 1000.0)));
  response->mutable_response()->set_status("ok");
  return finish_inline(context, grpc::Status::OK);
}

grpc::ServerWriteReactor<pipestream::parse::v1::WatchConvertSourceResponse>*
DocumentParserService::WatchConvertSource(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::WatchConvertSourceRequest* request) {
  using Reactor = TaskWatchReactor<pipestream::parse::v1::WatchConvertSourceResponse>;
  const std::string surface = "WatchConvertSource";
  if (grpc::Status valid = validate_convert_task(request->request(), surface); !valid.ok()) {
    return new Reactor(std::move(valid));
  }
  auto submitted = submit_task(context, pipestream::parse::v1::TASK_TYPE_CONVERT,
                               request->ByteSizeLong() +
                                   decoded_source_bytes(request->request().sources()),
                               convert_task(request->request(), surface));
  if (!submitted.has_value()) return new Reactor(submitted.error());
  return new Reactor(*tasks_, submitted->task_id());
}

grpc::ServerWriteReactor<pipestream::parse::v1::WatchChunkHierarchicalSourceResponse>*
DocumentParserService::WatchChunkHierarchicalSource(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::WatchChunkHierarchicalSourceRequest* request) {
  using Reactor = TaskWatchReactor<pipestream::parse::v1::WatchChunkHierarchicalSourceResponse>;
  const std::string surface = "WatchChunkHierarchicalSource";
  if (grpc::Status valid = validate_chunk_task(request->request(), surface); !valid.ok()) {
    return new Reactor(std::move(valid));
  }
  auto submitted = submit_task(context, pipestream::parse::v1::TASK_TYPE_CHUNK,
                               chunk_charge(*request, request->request().sources()),
                               hierarchical_task(request->request(), surface));
  if (!submitted.has_value()) return new Reactor(submitted.error());
  return new Reactor(*tasks_, submitted->task_id());
}

grpc::ServerWriteReactor<pipestream::parse::v1::WatchChunkHybridSourceResponse>*
DocumentParserService::WatchChunkHybridSource(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::WatchChunkHybridSourceRequest* request) {
  using Reactor = TaskWatchReactor<pipestream::parse::v1::WatchChunkHybridSourceResponse>;
  const std::string surface = "WatchChunkHybridSource";
  if (grpc::Status valid = validate_chunk_task(request->request(), surface); !valid.ok()) {
    return new Reactor(std::move(valid));
  }
  auto submitted = submit_task(context, pipestream::parse::v1::TASK_TYPE_CHUNK,
                               chunk_charge(*request, request->request().sources()),
                               hybrid_task(request->request(), surface));
  if (!submitted.has_value()) return new Reactor(submitted.error());
  return new Reactor(*tasks_, submitted->task_id());
}

}  // namespace grparse
