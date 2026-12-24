// The call itself: admission, the gRPC callbacks, the parts still pending, the
// event queue and the finish.

#include "document_stream_reactor.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "grparse/call_executor.h"
#include "grparse/document_parser_service.h"
#include "grparse/document_repair.h"
#include "grparse/prometheus_metrics.h"
#include "stream_support.h"

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

DocumentStreamReactor::DocumentStreamReactor(
    grpc::CallbackServerContext* context, PageScheduler& scheduler,
    std::shared_ptr<CollectorEndpoints> endpoints, std::optional<RepairOptions> repair,
    std::shared_ptr<InflightBytes> inflight,
    std::shared_ptr<const CollectorDocumentTransferObserver> transfer_observer,
    std::shared_ptr<std::atomic<uint64_t>> folded_pages, CallExecutor& executor,
    std::shared_ptr<std::atomic<size_t>> active_streams, size_t max_active_streams,
    std::shared_ptr<StreamLockProbe> lock_probe)
    : call_deadline_(context->deadline()),
      scheduler_(scheduler),
      executor_(executor),
      lock_probe_(std::move(lock_probe)),
      endpoints_(std::move(endpoints)),
      server_repair_(std::move(repair)),
      repair_(server_repair_),
      // The scheduler never delivers more than one page window ahead of
      // the credits this reactor returns, so the configured window is the
      // exact buffer bound; any smaller cap would fail well-behaved
      // clients with RESOURCE_EXHAUSTED under a raised GRPARSE_PAGE_WINDOW.
      maximum_buffered_pages_(scheduler.page_window()),
      callback_gate_(std::make_shared<CallbackGate>()),
      inflight_(std::move(inflight)),
      transfer_observer_(std::move(transfer_observer)),
      folded_pages_(std::move(folded_pages)) {
  callback_gate_->reactor = this;
  callback_gate_->cancel = cancel_registry_;
  // Admission comes before the first read: a stream past the cap never
  // buffers a chunk. It is a rejection like any refused request, and it
  // holds no slot, so its teardown returns none.
  if (!admit(std::move(active_streams), max_active_streams)) {
    finish_requested_ = true;
    finish_started_ = true;
    finish_status_ = grpc::Status(
        grpc::StatusCode::RESOURCE_EXHAUSTED,
        "StreamProcessDocument: " + std::to_string(max_active_streams) +
            " streams are already open, the GRPARSE_MAX_ACTIVE_STREAMS cap");
    record_stream_completion_locked();
    Finish(finish_status_);
    return;
  }
  passwords_read_ = read_document_passwords(*context, &passwords_);
  StartRead(&incoming_);
}

// Bytes never handed to a leg return their charge with the call; bytes
// that were handed off return it when their last holder drops them. The
// stream slot went back when the call was finished (pump_locked); the
// call here only covers a reactor torn down without ever finishing.
DocumentStreamReactor::~DocumentStreamReactor() {
  // Join the deadline watcher here, not in OnDone: OnDone may run while a
  // pin is still outstanding, and the last unpin can destroy this reactor
  // on another thread. Joining from both places races the jthread.
  stop_cv_deadline_watch();
  // The call was over before the recognition was, or before the catalog that
  // every page waited for. The recognition is counted all the same.
  record_collector_done_cv_locked(
      cv_end_waits_ ? grpc::Status::OK
                    : grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled"));
  record_stream_completion_locked();
  if (inflight_ != nullptr) inflight_->release(charged_bytes_);
  return_slot();
}

void DocumentStreamReactor::OnReadDone(bool ok) {
  if (!ok) {
    if (ready_to_parse()) start_processing();
    return;
  }
  std::lock_guard<ReactorMutex> lock(mutex_);
  accept_chunk_locked();
}

void DocumentStreamReactor::OnWriteDone(bool ok) {
  const auto wait_started = std::chrono::steady_clock::now();
  std::lock_guard<ReactorMutex> lock(mutex_);
  if (lock_probe_ != nullptr &&
      (lock_probe_->collector_delta_computing.load(std::memory_order_acquire) ||
       lock_probe_->fold_delta_computing.load(std::memory_order_acquire))) {
    const auto waited_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - wait_started)
            .count());
    uint64_t previous = lock_probe_->max_write_done_wait_ns.load(std::memory_order_relaxed);
    while (waited_ns > previous &&
           !lock_probe_->max_write_done_wait_ns.compare_exchange_weak(
               previous, waited_ns, std::memory_order_relaxed)) {
    }
  }
  if (events_.empty()) {
    request_finish_locked(grpc::Status(grpc::StatusCode::INTERNAL, "write completed without an event"));
    return;
  }
  const bool page_written = events_.front()->scheduler_credit;
  if (page_written && buffered_pages_ > 0) --buffered_pages_;
  events_.pop_front();
  write_in_flight_ = false;
  if (!ok) {
    client_cancelled_ = true;
    cancel_registry_->cancel();
    events_.clear();
    buffered_pages_ = 0;
    request_finish_locked(grpc::Status(grpc::StatusCode::CANCELLED, "client stopped reading"));
    return;
  }
  if (page_written) {
    ticket_.release();
    if (lock_probe_ != nullptr &&
        lock_probe_->collector_delta_computing.load(std::memory_order_acquire)) {
      lock_probe_->cv_credit_during_collector_delta.store(true, std::memory_order_release);
    }
  }
  pump_locked();
}

void DocumentStreamReactor::OnCancel() {
  std::lock_guard<ReactorMutex> lock(mutex_);
  client_cancelled_ = true;
  // Pushed, not polled: every outbound call a leg has open is cancelled
  // here, on the thread that learned of the cancel.
  cancel_registry_->cancel();
  request_finish_locked(grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled"));
}

void DocumentStreamReactor::OnDone() {
  // A leg still running has nobody left to deliver to.
  cancel_registry_->cancel();
  {
    // Wake the watcher without joining it on this gRPC thread. The join
    // happens in the destructor, after the last pin drops, so OnDone never
    // waits on the watcher.
    std::lock_guard<ReactorMutex> lock(mutex_);
    cv_deadline_watch_.request_stop();
  }
  // gRPC's callback API transfers ownership of the reactor; OnDone must
  // delete it, but not on this event-manager thread if a pinned callback
  // is still computing. The gate mutex is held only to null the pointer
  // and, when no pin remains, to decide the delete. A pin outstanding
  // defers the delete to the last unpin, so OnDone never waits on a
  // document-sized repair or delta.
  const auto gate = callback_gate_;
  const auto probe = lock_probe_;
  bool pinned = false;
  {
    std::lock_guard<std::mutex> lock(gate->mutex);
    gate->reactor = nullptr;
    pinned = gate->pins > 0;
    if (pinned) gate->orphaned = this;
  }
  if (!pinned) {
    delete this;
    return;
  }
  // The last unpin deletes this reactor and may have done so already: nothing
  // from here on may touch it.
  if (probe != nullptr && probe->on_step) probe->on_step(StreamStep::kLetGo);
}

// Takes one of the server's stream slots, or answers false at the cap.
bool DocumentStreamReactor::admit(std::shared_ptr<std::atomic<size_t>> active_streams,
                                  size_t max_active_streams) {
  if (active_streams == nullptr) return true;
  size_t current = active_streams->load(std::memory_order_acquire);
  do {
    if (current >= max_active_streams) return false;
  } while (!active_streams->compare_exchange_weak(current, current + 1,
                                                  std::memory_order_acq_rel));
  active_streams_ = std::move(active_streams);
  return true;
}

// Gives the stream's slot back, once: the count is let go of with it, so
// a second call returns nothing. Called with mutex_ held, or from the
// destructor, where nothing else can reach the reactor.
void DocumentStreamReactor::return_slot() {
  if (const auto slots = std::exchange(active_streams_, nullptr)) {
    slots->fetch_sub(1, std::memory_order_acq_rel);
  }
}

// True once the stream has its end: the client is gone (it cancelled or stopped
// reading), or the server finished the call. Nothing more goes out then.
bool DocumentStreamReactor::is_over() {
  std::lock_guard<ReactorMutex> lock(mutex_);
  return finish_requested_;
}

void DocumentStreamReactor::record_part_failure_locked(pipestream::parse::v1::Collector collector,
                                                       grpc::Status status) {
  report_collector_failure(collector, status.error_code(), status.error_message(),
                           collector_failures_.Add());
  if (first_failure_status_.ok()) first_failure_status_ = std::move(status);
}

// Work a time limit cut short is a failure beside its warning, as the
// unary surface reports it (report_time_limits): the part still counts as
// delivered, and the stream's parse is partial.
void DocumentStreamReactor::report_time_limit_locked(pipestream::parse::v1::Collector collector,
                                                     const Warning& warning) {
  if (!warning.ran_out_of_time) return;
  report_collector_failure(collector, grpc::StatusCode::DEADLINE_EXCEEDED, warning.message,
                           collector_failures_.Add());
}

// Enrichment that was asked for and not done is a failure of the CV
// collector, as on the unary surface: the pages are delivered and the
// stream's parse is partial.
void DocumentStreamReactor::report_enrich_failures_locked(
    const std::vector<EnrichFailure>& failures) {
  for (const EnrichFailure& failure : failures) {
    report_collector_failure(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, failure.code,
                             failure.error, collector_failures_.Add());
  }
}

// One collector part finished. True when this was the last part of a
// successful parse: the caller drops mutex_ and runs finish_last_part
// so the fold delta is computed off the reactor lock.
bool DocumentStreamReactor::part_done_locked() {
  if (pending_parts_ > 0) --pending_parts_;
  if (pending_parts_ > 0 || finish_requested_ || finishing_) return false;
  if (succeeded_parts_ == 0) {
    request_finish_locked(first_failure_status_.ok()
                              ? grpc::Status(grpc::StatusCode::INTERNAL,
                                             "every collector failed")
                              : first_failure_status_);
    return false;
  }
  finishing_ = true;
  return true;
}

void DocumentStreamReactor::settle_part(std::unique_lock<ReactorMutex>& lock) {
  if (!part_done_locked()) {
    pump_locked();
    return;
  }
  lock.unlock();
  finish_last_part();
}

void DocumentStreamReactor::record_stream_completion_locked() {
  if (metrics_recorded_) return;
  metrics_recorded_ = true;
  const auto elapsed_ns = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - stream_started_)
          .count());
  DocumentCompletionStatus completion = DocumentCompletionStatus::kSuccess;
  if (!finish_status_.ok()) {
    completion = (!plan_started_ && is_stream_rejection_code(finish_status_.error_code()))
                     ? DocumentCompletionStatus::kRejected
                     : DocumentCompletionStatus::kFailure;
  } else if (!collector_failures_.empty()) {
    completion = DocumentCompletionStatus::kPartialSuccess;
  }
  record_document_completion(doctype_, completion, elapsed_ns);
}

void DocumentStreamReactor::request_finish_locked(grpc::Status status) {
  if (finish_started_) return;
  if (finish_requested_) {
    if (finish_status_.ok() && !status.ok()) {
      finish_status_ = std::move(status);
      cancel_ticket_locked();
      cancel_registry_->cancel();
    }
    pump_locked();
    return;
  }
  finish_requested_ = true;
  finish_status_ = std::move(status);
  if (!finish_status_.ok()) {
    cancel_ticket_locked();
    cancel_registry_->cancel();
  }
  pump_locked();
}

void DocumentStreamReactor::cancel_ticket_locked() {
  if (ticket_cancelled_ || !ticket_.valid()) return;
  ticket_cancelled_ = true;
  ticket_.cancel();
}

void DocumentStreamReactor::pump_locked() {
  if (!write_in_flight_ && !events_.empty()) {
    write_in_flight_ = true;
    StartWrite(&events_.front()->message);
    return;
  }
  if (finish_requested_ && !write_in_flight_ && events_.empty() && !finish_started_) {
    finish_started_ = true;
    record_stream_completion_locked();
    // The slot goes back before the status is handed to gRPC, not when
    // OnDone deletes the reactor: the client sees the stream end in
    // between, and one that opens its next stream at once must not be
    // refused for a stream it no longer has. Every finish passes through
    // here, whatever ended the stream. A stream that ran to its end has
    // no leg left by now (every one reported before the last event was
    // queued); the legs a cancelled or failed stream leaves behind were
    // told to stop and are bounded by the stream pool, as they were when
    // the slot went back in the destructor.
    return_slot();
    Finish(finish_status_);
  }
}

}  // namespace grparse::streaming
