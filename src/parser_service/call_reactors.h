#pragma once

// The reactors a blocking call finishes through: its work runs on the
// executor, never on the thread gRPC reacts on.

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "grparse/document_parser_service.h"
#include "grparse/prometheus_metrics.h"
#include "../parse_support.h"

namespace grparse {

// The reactor the blocking unary surfaces finish through. Construction hands
// `work` to the executor and returns immediately, so the event-manager thread
// that reacted to the call is free the moment the handler returns; the worker
// finishes the call. gRPC queues operations requested before the reactor is
// bound, so finishing from either thread is safe whichever wins the race.
// Cancellation needs no OnCancel here: the work polls the context, which is
// where it can act on the answer.
//
// The request's bytes are charged to the in-flight budget before anything
// queues, and returned when the task that owns the call is gone (run, or
// refused by the executor); a charge past the budget is refused outright.
// A remote source's fetched copy is charged later, by parse_source, once
// the fetch has said how large it is.
class ParseUnaryReactor final : public grpc::ServerUnaryReactor {
 public:
  ParseUnaryReactor(grpc::CallbackServerContext* context, CallExecutor& executor,
                    const std::shared_ptr<InflightBytes>& inflight, uint64_t request_bytes,
                    std::string_view initial_doctype, std::function<grpc::Status()> work) {
    if (inflight != nullptr && !inflight->try_acquire(request_bytes)) {
      record_document_completion(initial_doctype, DocumentCompletionStatus::kRejected, 0);
      Finish(grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                          "in-flight document bytes would exceed GRPARSE_MAX_INFLIGHT_BYTES"));
      return;
    }
    // Shared because std::function must stay copyable; the last copy of the
    // task going away is what returns the charge.
    std::shared_ptr<void> charge(nullptr, [inflight, request_bytes](void*) {
      if (inflight != nullptr) inflight->release(request_bytes);
    });
    const bool queued = executor.submit([this, context, initial_doctype, work = std::move(work),
                                         charge = std::move(charge)] {
      // A call can wait in the queue behind every conversion ahead of it, so
      // the first thing a worker does is ask whether anyone is still
      // listening. The answer costs one atomic read and saves the whole
      // parse behind it: the base64 decode of up to a few hundred megabytes,
      // and every collector leg after that.
      if (context->IsCancelled()) {
        record_document_completion(initial_doctype, DocumentCompletionStatus::kFailure, 0);
        Finish(grpc::Status(grpc::StatusCode::CANCELLED,
                            "request cancelled before conversion started"));
        return;
      }
      grpc::Status status;
      try {
        status = work();
      } catch (...) {
        record_document_completion(initial_doctype, DocumentCompletionStatus::kFailure, 0);
        status = status_from_exception(std::current_exception());
      }
      // Last statement on purpose: OnDone can delete this reactor from
      // another thread the instant the call completes.
      Finish(std::move(status));
    });
    if (queued) return;
    // The reactor holds the call and is the only thing that can answer it, so
    // a refused submission is a status, not a dropped RPC.
    record_document_completion(initial_doctype, DocumentCompletionStatus::kRejected, 0);
    Finish(grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                        "conversion executor is saturated"));
  }

  void OnDone() override { delete this; }
};

// The reactor the streamed surfaces finish through. The work runs on the
// executor exactly as ParseUnaryReactor's does and fills every message the
// stream will carry. Only then do the writes start, one outstanding at a
// time, each OnWriteDone starting the next and releasing the message it
// sent. A work failure finishes the call before anything is written, so a
// reader never sees a partial stream end in OK.
//
// The in-flight charge is held by the reactor itself and returned in
// OnDone: the messages waiting to be written are as large as what the
// parse held, so the budget covers the call until its last write is done
// (or refused), not just until the work returns. The work hands a remote
// source's fetched charge to the reactor for the same reason.
template <typename Message>
class ParseWriteReactor final : public grpc::ServerWriteReactor<Message> {
 public:
  using Messages = std::vector<Message>;
  using Work = std::function<grpc::Status(Messages*, InflightCharge* fetched_charge)>;

  // A call refused before any work is queued.
  explicit ParseWriteReactor(grpc::Status refused) {
    record_document_completion("other", DocumentCompletionStatus::kRejected, 0);
    this->Finish(std::move(refused));
  }

  ParseWriteReactor(grpc::CallbackServerContext* context, CallExecutor& executor,
                    const std::shared_ptr<InflightBytes>& inflight, uint64_t request_bytes,
                    std::string_view initial_doctype, Work work) {
    if (inflight != nullptr && !inflight->try_acquire(request_bytes)) {
      record_document_completion(initial_doctype, DocumentCompletionStatus::kRejected, 0);
      this->Finish(
          grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                       "in-flight document bytes would exceed GRPARSE_MAX_INFLIGHT_BYTES"));
      return;
    }
    inflight_ = inflight;
    charge_ = request_bytes;
    const bool queued =
        executor.submit([this, context, initial_doctype, work = std::move(work)] {
          if (context->IsCancelled()) {
            record_document_completion(initial_doctype, DocumentCompletionStatus::kFailure, 0);
            this->Finish(grpc::Status(grpc::StatusCode::CANCELLED,
                                      "request cancelled before conversion started"));
            return;
          }
          grpc::Status status;
          try {
            status = work(&messages_, &fetched_charge_);
          } catch (...) {
            record_document_completion(initial_doctype, DocumentCompletionStatus::kFailure, 0);
            status = status_from_exception(std::current_exception());
          }
          if (!status.ok()) {
            messages_.clear();
            this->Finish(std::move(status));
            return;
          }
          // Last statement on purpose, as in ParseUnaryReactor: once the first
          // write is started the reactor can finish and be deleted elsewhere.
          write_next();
        });
    if (queued) return;
    record_document_completion(initial_doctype, DocumentCompletionStatus::kRejected, 0);
    this->Finish(grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                              "conversion executor is saturated"));
  }

  void OnWriteDone(bool ok) override {
    if (!ok) {
      this->Finish(grpc::Status(grpc::StatusCode::CANCELLED,
                                "the stream broke before every message was written"));
      return;
    }
    messages_[next_ - 1].Clear();
    write_next();
  }

  void OnDone() override {
    if (inflight_ != nullptr) inflight_->release(charge_);
    delete this;
  }

 private:
  // The cursor moves before StartWrite because OnWriteDone can run on
  // another thread before StartWrite returns.
  void write_next() {
    if (next_ == messages_.size()) {
      this->Finish(grpc::Status::OK);
      return;
    }
    const auto& message = messages_[next_];
    ++next_;
    // StartWrite serializes the message before it queues the write, so the
    // one thing it can throw (no memory for the buffer) comes before any
    // write is outstanding. The call is finished with that failure rather
    // than left open: nothing else would ever finish it.
    try {
      this->StartWrite(&message);
    } catch (...) {
      messages_.clear();
      this->Finish(status_from_exception(std::current_exception()));
    }
  }

  Messages messages_;
  std::size_t next_ = 0;
  // Set only once the charge is taken, so a refused call returns nothing.
  std::shared_ptr<InflightBytes> inflight_;
  uint64_t charge_ = 0;
  // A remote source's fetched copy, handed over by the work; returned when
  // OnDone deletes the reactor.
  InflightCharge fetched_charge_;
};

}  // namespace grparse
