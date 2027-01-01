#include "source_stream_reactor.h"

#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "grparse/call_executor.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_parser_service.h"
#include "grparse/document_repair.h"
#include "grparse/prometheus_metrics.h"
#include "../conversion_outputs.h"
#include "../parse_support.h"
#include "../source_parse.h"
#include "stream_support.h"

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

namespace {

// RESOURCE_EXHAUSTED when one of a source's envelopes is past the message
// limit, naming `what` it carries and the `remedy` open to the caller.
grpc::Status refuse_oversized_envelope(
    const pipestream::parse::v1::StreamDocumentResponse& envelope, const std::string& what,
    int source_index, const std::string& remedy) {
  const uint64_t bytes = envelope.ByteSizeLong();
  if (bytes <= static_cast<uint64_t>(kMaxMessageBytes)) return grpc::Status::OK;
  return grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                      std::string(kSourceStreamSurface) + ": the " + what + " of sources[" +
                          std::to_string(source_index) + "] is " + std::to_string(bytes) +
                          " bytes, over the " + std::to_string(kMaxMessageBytes) +
                          " byte message limit; " + remedy);
}

// The stable class of a source's failure on the envelope feed.
pipestream::parse::v1::StreamErrorCode stream_error_code(grpc::StatusCode code) {
  switch (code) {
    case grpc::StatusCode::INVALID_ARGUMENT:
    case grpc::StatusCode::PERMISSION_DENIED:
    case grpc::StatusCode::UNIMPLEMENTED:
    case grpc::StatusCode::OUT_OF_RANGE:
      return pipestream::parse::v1::STREAM_ERROR_CODE_INVALID_ARGUMENT;
    case grpc::StatusCode::NOT_FOUND:
      return pipestream::parse::v1::STREAM_ERROR_CODE_NOT_FOUND;
    case grpc::StatusCode::RESOURCE_EXHAUSTED:
      return pipestream::parse::v1::STREAM_ERROR_CODE_RESOURCE_EXHAUSTED;
    case grpc::StatusCode::INTERNAL:
    case grpc::StatusCode::UNKNOWN:
    case grpc::StatusCode::DATA_LOSS:
      return pipestream::parse::v1::STREAM_ERROR_CODE_INTERNAL;
    default:
      return pipestream::parse::v1::STREAM_ERROR_CODE_CONVERT_FAILED;
  }
}

}  // namespace

SourceStreamReactor::SourceStreamReactor(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::StreamDocumentRequest* request, PageScheduler& scheduler,
    std::shared_ptr<CollectorEndpoints> endpoints, std::optional<RepairOptions> repair,
    SourceAdmission admission, CallExecutor& executor)
    : context_(context),
      request_(request),
      scheduler_(&scheduler),
      endpoints_(std::move(endpoints)),
      repair_(std::move(repair)),
      admission_(std::move(admission)) {
  const auto& sources = request_->request().sources();
  // The wire message, the per-source request each parse copies its source
  // into, and the copies base64 sources decode to; a remote source's
  // fetched copy is charged after its fetch (parse_source).
  uint64_t charge = request_->ByteSizeLong() + decoded_source_bytes(sources);
  for (const auto& source : sources) charge += source.ByteSizeLong();
  if (admission_.inflight != nullptr && !admission_.inflight->try_acquire(charge)) {
    record_document_completion("other", DocumentCompletionStatus::kRejected, 0);
    Finish(grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                        "in-flight document bytes would exceed GRPARSE_MAX_INFLIGHT_BYTES"));
    return;
  }
  charge_ = charge;
  // Queued, not yet written: a refused submit must finish a call that
  // wrote nothing. The reactor is bound only once the handler returns, so
  // nothing the worker starts can complete, nor the call end, before then.
  {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_status_locked(pipestream::parse::v1::StreamStatus::PHASE_QUEUED, std::nullopt);
  }
  // run() catches what a parse throws, but it also builds, measures and
  // queues envelopes outside those catches; a throw there (an allocation,
  // say) reaches the executor, which hands it to abandon() so the call is
  // still finished.
  if (!executor.submit([this] { run(); },
                       [this](std::exception_ptr failure) { abandon(std::move(failure)); })) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      envelopes_.clear();
    }
    record_document_completion("other", DocumentCompletionStatus::kRejected, 0);
    Finish(grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                        "StreamDocument executor is saturated"));
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  pump_locked();
}

void SourceStreamReactor::OnWriteDone(bool ok) {
  std::lock_guard<std::mutex> lock(mutex_);
  write_in_flight_ = false;
  if (!envelopes_.empty()) envelopes_.pop_front();
  if (!ok) {
    // The client stopped reading: nothing more is written, and the worker
    // ends the call at its next check.
    broken_ = true;
    envelopes_.clear();
  }
  pump_locked();
  drained_.notify_all();
}

void SourceStreamReactor::OnDone() {
  if (admission_.inflight != nullptr) admission_.inflight->release(charge_);
  delete this;
}

// The worker's whole share of the call; its last statement finishes it,
// after which the reactor may already be gone.
void SourceStreamReactor::run() {
  const auto& convert = request_->request();
  const int total = convert.sources_size();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_status_locked(pipestream::parse::v1::StreamStatus::PHASE_STARTED, std::nullopt);
    pump_locked();
  }
  for (int index = 0; index < total && !stopped(); ++index) {
    const auto source_index = static_cast<uint32_t>(index);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      queue_status_locked(pipestream::parse::v1::StreamStatus::PHASE_PROCESSING, source_index);
      pump_locked();
    }
    // parse_source converts one source; each gets the request's options.
    pipestream::parse::v1::ConvertDocumentRequest single;
    *single.add_sources() = convert.sources(index);
    *single.mutable_options() = convert.options();
    const auto started = std::chrono::steady_clock::now();
    source_open_ = true;
    SourceParse parsed;
    grpc::Status status;
    try {
      status = parse_source(ParseCall(context_), single, *scheduler_, endpoints_, repair_,
                            admission_, kSourceStreamSurface, &parsed);
    } catch (...) {
      status = status_from_exception(std::current_exception());
    }
    auto final_document = std::make_unique<Envelope>();
    auto source_outputs = std::make_unique<Envelope>();
    if (status.ok()) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_status_locked(pipestream::parse::v1::StreamStatus::PHASE_EXPORTING, source_index);
        pump_locked();
      }
      *final_document->mutable_final_document() = std::move(parsed.result.document);
      // What ConvertSource answers with beside the Document, from the
      // function it fills its own response with.
      auto* outputs = source_outputs->mutable_source_outputs();
      try {
        status = fill_conversion_outputs(kSourceStreamSurface, convert.options(),
                                         final_document->mutable_final_document(), &parsed,
                                         outputs->mutable_exports(), outputs,
                                         [this] { return stopped(); });
      } catch (...) {
        status = status_from_exception(std::current_exception());
      }
    }
    // The write limit is the transport's; a Document or outputs past it
    // are this source's failure, not the stream's.
    if (status.ok()) {
      status = refuse_oversized_envelope(
          *final_document, "Document", index,
          "StreamProcessDocument delivers the document page by page, and names on its "
          "complete event the steps it does not run (DocumentComplete.omitted_steps)");
    }
    if (status.ok()) {
      status = refuse_oversized_envelope(*source_outputs, "source_outputs", index,
                                         "request fewer to_formats");
    }
    if (stopped()) {
      record_source_completion(parsed, grpc::Status(grpc::StatusCode::CANCELLED, ""), started);
      source_open_ = false;
      break;
    }
    record_source_completion(parsed, status, started);
    source_open_ = false;
    pipestream::parse::v1::StreamSourceResult result;
    result.set_source_index(source_index);
    // A source that failed before it was named keeps the name it was sent
    // with.
    result.set_filename(!parsed.filename.empty() || !single.sources(0).has_file()
                            ? parsed.filename.string()
                            : single.sources(0).file().filename());
    // success says a Document was produced; status is what tells a full
    // conversion from one a collector is missing from.
    result.set_success(status.ok());
    std::unique_lock<std::mutex> lock(mutex_);
    ++processed_;
    if (status.ok()) {
      const auto& failures = parsed.result.failures;
      ++(failures.empty() ? succeeded_ : partially_succeeded_);
      result.set_status(failures.empty()
                            ? pipestream::parse::v1::CONVERSION_STATUS_SUCCESS
                            : pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS);
      result.set_document_name(final_document->final_document().name());
      // A partial success names the collectors that could not contribute:
      // one typed entry each, and the same list joined into error_message
      // for the readers that predate collector_failures.
      std::string joined;
      for (const auto& failure : failures) {
        report_collector_failure(failure.id, failure.code, failure.error,
                                 result.add_collector_failures());
        if (!joined.empty()) joined += "; ";
        joined += std::string("collector:") + collector_name(failure.id) + ": " + failure.error;
      }
      if (!joined.empty()) result.set_error_message(joined);
      final_document->set_source_index(source_index);
      queue_locked(std::move(final_document));
      source_outputs->set_source_index(source_index);
      queue_locked(std::move(source_outputs));
    } else {
      ++failed_;
      result.set_status(pipestream::parse::v1::CONVERSION_STATUS_FAILURE);
      result.set_error_message(status.error_message());
      auto error = std::make_unique<Envelope>();
      error->set_source_index(source_index);
      auto* stream_error = error->mutable_error();
      stream_error->set_message(status.error_message());
      stream_error->set_code(stream_error_code(status.error_code()));
      *stream_error->mutable_failure() = public_failure(
          status, parsed.collectors_ran ? pipestream::parse::v1::FAILURE_PHASE_EXECUTION
                                        : pipestream::parse::v1::FAILURE_PHASE_ADMISSION);
      queue_locked(std::move(error));
    }
    auto closing = std::make_unique<Envelope>();
    closing->set_source_index(source_index);
    *closing->mutable_source_result() = std::move(result);
    queue_locked(std::move(closing));
    pump_locked();
    // Backpressure: this source's Document and outputs, and the fetched
    // copy charged for it, are held until the client has read them.
    wait_drained(lock);
  }
  bool cancelled = false;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    cancelled = broken_ || context_->IsCancelled();
    if (!cancelled) {
      queue_status_locked(succeeded_ + partially_succeeded_ > 0
                              ? pipestream::parse::v1::StreamStatus::PHASE_COMPLETED
                              : pipestream::parse::v1::StreamStatus::PHASE_FAILED,
                          std::nullopt);
      pump_locked();
    }
    wait_drained(lock);
    cancelled = cancelled || broken_;
  }
  Finish(cancelled ? grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled")
                   : grpc::Status::OK);
}

// The call's end when run() exited by exception: the status the throw
// maps to, in place of the envelopes run() had still to produce. Called by
// the executor on the worker run() was on, so nothing else is queueing.
// What was queued behind the write in flight is dropped (a failed call's
// partial feed is not worth holding the charge for); that one write is
// waited for, as before every Finish here.
void SourceStreamReactor::abandon(std::exception_ptr failure) {
  grpc::Status status = status_from_exception(std::move(failure));
  // A source whose completion run() had not yet counted is a failure.
  if (std::exchange(source_open_, false)) {
    record_document_completion("other", DocumentCompletionStatus::kFailure, 0);
  }
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (envelopes_.size() > (write_in_flight_ ? 1U : 0U)) {
      envelopes_.erase(envelopes_.begin() + (write_in_flight_ ? 1 : 0), envelopes_.end());
    }
    wait_drained(lock);
  }
  Finish(std::move(status));
}

bool SourceStreamReactor::stopped() {
  if (context_->IsCancelled()) return true;
  std::lock_guard<std::mutex> lock(mutex_);
  return broken_;
}

// Waits until every queued envelope is written or the stream broke. A
// cancelled call's write in flight still completes (with ok false), so
// the wait always ends.
void SourceStreamReactor::wait_drained(std::unique_lock<std::mutex>& lock) {
  drained_.wait(lock, [this] { return envelopes_.empty() && !write_in_flight_; });
}

void SourceStreamReactor::record_source_completion(const SourceParse& parsed,
                                                   const grpc::Status& status,
                                                   std::chrono::steady_clock::time_point started) {
  const auto elapsed_ns = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - started)
          .count());
  DocumentCompletionStatus completion = DocumentCompletionStatus::kSuccess;
  if (!status.ok()) {
    completion = (!parsed.collectors_ran && is_stream_rejection_code(status.error_code()))
                     ? DocumentCompletionStatus::kRejected
                     : DocumentCompletionStatus::kFailure;
  } else if (!parsed.result.failures.empty()) {
    completion = DocumentCompletionStatus::kPartialSuccess;
  }
  record_document_completion(parsed.doctype, completion, elapsed_ns);
}

void SourceStreamReactor::queue_status_locked(Phase phase, std::optional<uint32_t> source_index) {
  auto envelope = std::make_unique<Envelope>();
  if (source_index.has_value()) envelope->set_source_index(*source_index);
  auto* status = envelope->mutable_status();
  status->set_phase(phase);
  const auto total = static_cast<uint32_t>(request_->request().sources_size());
  status->set_num_docs(total);
  status->set_num_processed(processed_);
  status->set_num_succeeded(succeeded_);
  status->set_num_failed(failed_);
  status->set_num_partially_succeeded(partially_succeeded_);
  if (total > 0) {
    status->set_progress_percentage(static_cast<float>(processed_) /
                                    static_cast<float>(total));
  }
  switch (phase) {
    case pipestream::parse::v1::StreamStatus::PHASE_QUEUED:
      status->set_message("admitted; waiting for a worker");
      break;
    case pipestream::parse::v1::StreamStatus::PHASE_STARTED:
      status->set_message("converting " + std::to_string(total) + " source(s)");
      break;
    case pipestream::parse::v1::StreamStatus::PHASE_PROCESSING:
      status->set_message("converting sources[" + std::to_string(*source_index) + "]");
      break;
    case pipestream::parse::v1::StreamStatus::PHASE_EXPORTING:
      status->set_message("rendering the outputs of sources[" +
                          std::to_string(*source_index) + "]");
      break;
    case pipestream::parse::v1::StreamStatus::PHASE_COMPLETED:
      status->set_message("every source processed");
      break;
    case pipestream::parse::v1::StreamStatus::PHASE_FAILED:
      status->set_message("no source converted");
      break;
    default:
      break;
  }
  queue_locked(std::move(envelope));
}

// Stamps the envelope with the call's request_id, the next sequence
// number and the time, and queues it behind the others.
void SourceStreamReactor::queue_locked(std::unique_ptr<Envelope> envelope) {
  if (broken_) return;
  if (request_->has_request_id()) envelope->set_request_id(request_->request_id());
  envelope->set_sequence_number(++sequence_);
  envelope->set_timestamp_ms(std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count());
  envelopes_.push_back(std::move(envelope));
}

void SourceStreamReactor::pump_locked() {
  if (write_in_flight_ || envelopes_.empty() || broken_) return;
  write_in_flight_ = true;
  StartWrite(envelopes_.front().get());
}

}  // namespace grparse::streaming
