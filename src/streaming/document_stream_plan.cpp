// The plan: which collectors run on the finished upload, and their launch.

#include "document_stream_reactor.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "grparse/collector_coordinator.h"
#include "grparse/content_sniff.h"
#include "grparse/data_totals.h"
#include "grparse/document_passwords.h"
#include "grparse/input_format.h"
#include "grparse/prometheus_metrics.h"
#include "../parse_support.h"
#include "../source_parse.h"
#include "../structure_validation.h"
#include "../targets/sha256.h"

namespace fs = std::filesystem;

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

// A stream worker resolves the plan, sniffs the upload (up to 500 MiB;
// its digests were fed chunk by chunk) and spawns the legs, which is not
// work a gRPC event-manager thread may be handed: every call multiplexed
// on it, Health included, would stall behind it. It reaches the reactor
// through the gate like every other off-reactor callback. A full pool
// refuses the stream instead of growing a thread for it.
void DocumentStreamReactor::start_processing() {
  const std::weak_ptr<CallbackGate> weak_gate = callback_gate_;
  bool queued = false;
  try {
    queued = executor_.submit([weak_gate] { process_guarded(weak_gate); });
  } catch (const std::exception& error) {
    std::lock_guard<ReactorMutex> lock(mutex_);
    request_finish_locked(grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                                       std::string("could not start the parse: ") +
                                           error.what()));
    return;
  }
  if (queued) return;
  std::lock_guard<ReactorMutex> lock(mutex_);
  request_finish_locked(grpc::Status(
      grpc::StatusCode::RESOURCE_EXHAUSTED,
      "StreamProcessDocument: the stream worker queue is full (GRPARSE_STREAM_QUEUE)"));
}

// A throw on the processing thread finishes the call with its mapped
// status instead of terminating the process.
void DocumentStreamReactor::process_guarded(const std::weak_ptr<CallbackGate>& weak_gate) {
  try {
    process(weak_gate);
  } catch (...) {
    const grpc::Status status = status_from_exception(std::current_exception());
    with_reactor(weak_gate, [&status](DocumentStreamReactor& reactor) {
      std::lock_guard<ReactorMutex> lock(reactor.mutex_);
      reactor.request_finish_locked(status);
    });
  }
}

// The plan resolves under the gate. No pass over the whole upload runs
// there: the digests were fed chunk by chunk, and the plan's byte checks
// (the sniff, the format probe, the PDF and encryption checks) read
// bounded parts of it, so OnDone on a gRPC event thread never waits behind a
// hash of the whole upload. The gate is taken again only to stamp and spawn.
void DocumentStreamReactor::process(const std::weak_ptr<CallbackGate>& weak_gate) {
  std::optional<StreamPlan> plan;
  fs::path filename;
  with_reactor(weak_gate, [&](DocumentStreamReactor& reactor) {
    plan = reactor.resolve_plan();
    filename = reactor.filename_;
  });
  if (!plan.has_value() || !plan->started) return;
  const DocumentOrigin origin = read_origin(plan->content_hash, plan->mimetype, filename);
  with_reactor(weak_gate, [&](DocumentStreamReactor& reactor) {
    reactor.launch(*plan, origin);
  });
}

void DocumentStreamReactor::launch(const StreamPlan& plan, const DocumentOrigin& origin) {
  stamp_origin(origin);
  for (const auto id : plan.locals) {
    spawn_local_collector(id, plan.bytes);
  }
  for (const auto id : plan.remotes) {
    if (id == pipestream::parse::v1::COLLECTOR_PDF && plan.pdf_routing) {
      spawn_pdf_router(plan.bytes, plan.pdf, plan.tuning);
    } else {
      spawn_remote_collector(id, plan.bytes);
    }
  }
  if (!plan.want_cv) return;
  submit_cv(plan.bytes, plan.pdf, plan.tuning);
}

// The upload moves into one shared buffer whose last holder returns the
// in-flight charge: a leg still reading the bytes after the call is gone
// keeps them counted against GRPARSE_MAX_INFLIGHT_BYTES.
std::shared_ptr<const std::string> DocumentStreamReactor::take_bytes_locked() {
  const uint64_t charge = std::exchange(charged_bytes_, 0);
  auto* bytes = new std::string(std::move(bytes_));
  return std::shared_ptr<const std::string>(
      bytes, [inflight = inflight_, charge](const std::string* held) {
        delete held;
        if (inflight != nullptr) inflight->release(charge);
      });
}

// Scatter-gather routing: the plan resolves from the request's collector
// selection or the document's format, unwired collectors fail immediately,
// and each wired collector is one pending part of the stream. The parse
// degrades collector by collector instead of failing while any part
// succeeds. The default PDF route becomes the pdf inspector when one is
// configured, exactly like the unary path.
DocumentStreamReactor::StreamPlan DocumentStreamReactor::resolve_plan() {
  StreamPlan plan;
  at_step(StreamStep::kPlanning);
  std::lock_guard<ReactorMutex> lock(mutex_);
  // A call that is over has nothing to plan, and gRPC may have destroyed its
  // context.
  if (finish_requested_) return plan;
  if (const grpc::Status conflict = scalar_options_conflict_locked(); !conflict.ok()) {
    request_finish_locked(conflict);
    return plan;
  }
  const pipestream::parse::v1::ConvertDocumentOptions effective = effective_options_locked();
  if (convert_options_.has_value()) {
    // Stream-only refusals run first so to_formats and the chunking
    // options fail naming those fields, not a unary chunking rule.
    const grpc::Status unsupported =
        reject_stream_unsupported_options(*convert_options_, kStreamSurface);
    if (!unsupported.ok()) {
      request_finish_locked(unsupported);
      return plan;
    }
    // With what the chunk sets beside them, which can contradict an option.
    const grpc::Status option_status = validate_options(effective, kStreamSurface);
    if (!option_status.ok()) {
      request_finish_locked(option_status);
      return plan;
    }
  }
  // The resolved recognition fields validate exactly like the unary
  // options; an invalid value fails the stream naming the offender.
  const grpc::Status tuning_status = validate_ocr_tuning(
      effective.has_do_ocr(), effective.do_ocr(), effective.force_ocr(),
      effective.has_render_scale(), effective.render_scale());
  if (!tuning_status.ok()) {
    request_finish_locked(tuning_status);
    return plan;
  }
  // The structural options validate like the unary ones; once the plan
  // starts they are fixed, so the collector callbacks read them unlocked.
  structure_ = StructureRequest::from(effective);
  const grpc::Status structure_status =
      validate_structure_request(structure_, kStreamSurface);
  if (!structure_status.ok()) {
    request_finish_locked(structure_status);
    return plan;
  }
  repair_ = repair_for_request(server_repair_, structure_);
  heading_ = heading_options_from(effective);
  collector_rules_ = CollectorRules{};
  static_cast<void>(resolve_collector_rules(effective, kStreamSurface, &collector_rules_));
  if (requested_collectors_.empty() && effective.collectors_size() > 0) {
    for (const int value : effective.collectors()) {
      requested_collectors_.push_back(static_cast<pipestream::parse::v1::Collector>(value));
    }
  }
  if (!unlimited_ocr_.has_value() && effective.has_unlimited_ocr_options()) {
    unlimited_ocr_ = effective.unlimited_ocr_options();
  }
  // Candidate passwords ride the call's initial metadata, the one place a
  // streaming call has before its chunks (see document_passwords.h).
  if (const grpc::Status read = read_document_passwords(*context_, &passwords_);
      !read.ok()) {
    request_finish_locked(
        grpc::Status(read.error_code(), "StreamProcessDocument: " + read.error_message()));
    return plan;
  }
  plan.tuning = ocr_tuning_from_options(effective);
  inbound_deadline_ = deadline_with_document_timeout(
      context_->deadline(), effective.has_document_timeout(), effective.document_timeout());
  plan.tuning.deadline = inbound_deadline_;
  plan.tuning.passwords = passwords_;
  previews_ = plan.tuning.capture_page_images.value_or(scheduler_.captures_page_images());
  plan.content_hash = upload_hash_.value();
  plan.bytes = take_bytes_locked();
  doctype_ = classify_doctype(pipestream::parse::v1::INPUT_FORMAT_UNSPECIFIED,
                              filename_.string(), content_type_, *plan.bytes);
  plan.pdf = content_type_ == "application/pdf" || is_pdf(*plan.bytes, filename_);
  pdf_ = plan.pdf;
  // The SHA-256 the chunks fed rides the tuning to the PDF source, which
  // then addresses its backend without hashing the upload again.
  if (plan.pdf && upload_sha256_.has_value()) {
    plan.tuning.sha256_hex = upload_sha256_->hex_digest();
  }
  upload_sha256_.reset();
  // The selection validates like the unary options: a value outside the
  // enum is the caller's mistake, not a collector that failed.
  for (const auto id : requested_collectors_) {
    if (!pipestream::parse::v1::Collector_IsValid(id) ||
        id == pipestream::parse::v1::COLLECTOR_UNSPECIFIED) {
      std::string name = pipestream::parse::v1::Collector_Name(id);
      if (name.empty()) name = std::to_string(static_cast<int>(id));
      request_finish_locked(grpc::Status(
          grpc::StatusCode::INVALID_ARGUMENT,
          "StreamProcessDocument collectors contains invalid value '" + name + "'"));
      return plan;
    }
  }
  if (requested_collectors_.size() == 1 &&
      requested_collectors_[0] == pipestream::parse::v1::COLLECTOR_VLM) {
    request_finish_locked(grpc::Status(
        grpc::StatusCode::FAILED_PRECONDITION,
        "COLLECTOR_VLM on StreamProcessDocument needs ConvertSource "
        "(PROCESSING_PIPELINE_VLM / GRPARSE_VLM_CONVERT_TARGET)"));
    return plan;
  }
  if (std::ranges::find(requested_collectors_, pipestream::parse::v1::COLLECTOR_VLM) !=
      requested_collectors_.end()) {
    request_finish_locked(grpc::Status(
        grpc::StatusCode::INVALID_ARGUMENT,
        "COLLECTOR_VLM must be the only collector "
        "(it maps to PROCESSING_PIPELINE_VLM on ConvertSource)"));
    return plan;
  }
  // The sniff reads bounded parts of the upload (the text probe, the zip
  // tail, the compound-file directory), so it runs here with the plan's
  // other byte checks.
  plan.mimetype = resolve_mimetype(content_type_, *plan.bytes, filename_);
  // The format refusal ConvertSource gives (source_parse.cpp), before any
  // route: no leg starts on a document no collector reads, and a stack
  // without the collector its bytes would route to says the same.
  if (const auto detected =
          detect_input_format(plan.mimetype.mimetype, filename_, *plan.bytes);
      detected.has_value() && input_format_unparsed(*detected)) {
    request_finish_locked(unparsed_input_rejected("data", *detected, kStreamSurface));
    return plan;
  }
  auto routed = route_document(filename_.string(), content_type_, *plan.bytes);
  if (requested_collectors_.empty() && plan.pdf &&
      routed == pipestream::parse::v1::COLLECTOR_GRPARSE_CV && endpoints_ != nullptr &&
      endpoints_->has(pipestream::parse::v1::COLLECTOR_PDF)) {
    routed = pipestream::parse::v1::COLLECTOR_PDF;
  }
  auto plan_ids = resolve_collectors(requested_collectors_, routed);
  // The same fan-out the unary plan gets: a routed workbook gains the
  // calamine leg when its endpoint is configured; an explicit selection
  // stays verbatim.
  if (requested_collectors_.empty() && endpoints_ != nullptr) {
    append_office_fanout(&plan_ids, filename_.string(), content_type_,
                         endpoints_->has(pipestream::parse::v1::COLLECTOR_CALAMINE),
                         encrypted_office_document(*plan.bytes).has_value());
  }
  // The routing leg applies when the pdf collector is the whole plan;
  // shared with other collectors it runs as a plain Document leg.
  plan.pdf_routing = plan.pdf && plan_ids.size() == 1 &&
                     plan_ids[0] == pipestream::parse::v1::COLLECTOR_PDF &&
                     endpoints_ != nullptr &&
                     endpoints_->has(pipestream::parse::v1::COLLECTOR_PDF);
  count_parts_locked(plan_ids, &plan);
  if (pending_parts_ == 0) {
    request_finish_locked(first_failure_status_);
    return plan;
  }
  plan.started = true;
  plan_started_ = true;
  return plan;
}

// Sorts the planned collectors into the legs that will run, counting one
// pending part each; a collector this build cannot run fails on the spot.
void DocumentStreamReactor::count_parts_locked(
    const std::vector<pipestream::parse::v1::Collector>& plan_ids, StreamPlan* plan) {
  for (const auto id : plan_ids) {
    if (id == pipestream::parse::v1::COLLECTOR_GRPARSE_CV) {
      plan->want_cv = true;
      ++pending_parts_;
    } else if (local_collector(id)) {
      plan->locals.push_back(id);
      ++pending_parts_;
    } else if (remote_collector(id)) {
      plan->remotes.push_back(id);
      ++pending_parts_;
    } else {
      record_collector_call(id, CollectorCallStatus::kUnavailable, 0, 0);
      record_part_failure_locked(
          id, grpc::Status(grpc::StatusCode::UNIMPLEMENTED,
                           std::string("collector '") + collector_name(id) +
                               "' is not wired in yet"));
    }
  }
}

// Stamps the request's hash, which the chunks already fed, and the
// mimetype the plan resolved, before the legs start: the bytes are gone by
// the time the completion event is built.
DocumentStreamReactor::DocumentOrigin DocumentStreamReactor::read_origin(
    uint64_t hash, const MimetypeResolution& mimetype, const fs::path& filename) {
  DocumentOrigin origin;
  origin.hash = hash;
  origin.mimetype = mimetype;
  if (origin.mimetype.evidence == "magic") {
    data_counters().mimetypes_sniffed.fetch_add(1, std::memory_order_relaxed);
    data_log("origin " + filename.string() + " mimetype " + origin.mimetype.mimetype +
             " from the bytes");
  }
  return origin;
}

void DocumentStreamReactor::stamp_origin(const DocumentOrigin& origin) {
  std::lock_guard<ReactorMutex> lock(mutex_);
  document_bytes_hash_ = origin.hash;
  origin_mimetype_ = origin.mimetype;
  doctype_ = classify_doctype(pipestream::parse::v1::INPUT_FORMAT_UNSPECIFIED,
                              filename_.string(), origin.mimetype.mimetype);
}

}  // namespace grparse::streaming
