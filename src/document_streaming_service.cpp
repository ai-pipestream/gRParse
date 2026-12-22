#include "grparse/document_parser_service.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "conversion_outputs.h"
#include "grparse/call_executor.h"
#include "grparse/chart_derender.h"
#include "grparse/collector_cancel.h"
#include "grparse/collector_coordinator.h"
#include "grparse/confidence.h"
#include "grparse/content_sniff.h"
#include "grparse/data_totals.h"
#include "grparse/document_assembly.h"
#include "grparse/document_collectors.h"
#include "grparse/document_merge.h"
#include "grparse/document_passwords.h"
#include "grparse/document_repair.h"
#include "grparse/heading_hierarchy.h"
#include "grparse/image_ref.h"
#include "grparse/input_format.h"
#include "grparse/page_layer_route.h"
#include "grparse/page_previews.h"
#include "grparse/page_projection.h"
#include "grparse/pdf_catalog.h"
#include "grparse/pdf_form_widgets.h"
#include "grparse/prometheus_metrics.h"
#include "grparse/stream_delta.h"
#include "grparse/table_cell_offsets.h"
#include "grparse/track_validation.h"
#include "model_pass_report.h"
#include "parse_support.h"
#include "source_parse.h"
#include "storage/connectors.h"
#include "structure_validation.h"
#include "targets/sha256.h"
#include "targets/target_step.h"

namespace fs = std::filesystem;
namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

// The largest document the streaming surface accepts, summed over the
// chunks of one stream.
constexpr size_t kMaximumDocumentBytes = 500U * 1024U * 1024U;
// The surface the structural option rejections name.
constexpr const char* kStreamSurface = "StreamProcessDocument";

// Whether an upload whose first data is `prefix` may turn out to be a PDF,
// judged the cheap way: the declared type, the name, or the header readers
// accept anywhere in the first kilobyte. Only such an upload is worth the
// SHA-256 its PDF source would otherwise compute; a wrong guess either way
// costs time, never correctness (an unhashed PDF's source hashes itself).
bool upload_may_be_pdf(std::string_view prefix, const fs::path& filename,
                       const std::string& content_type) {
  if (content_type == "application/pdf") return true;
  if (prefix.substr(0, 1024 + 4).find("%PDF-") != std::string_view::npos) return true;
  std::string extension = filename.extension().string();
  std::ranges::transform(extension, extension.begin(),
                         [](unsigned char c) { return std::tolower(c); });
  return extension == ".pdf";
}

bool is_stream_rejection_code(grpc::StatusCode code) {
  switch (code) {
    case grpc::StatusCode::INVALID_ARGUMENT:
    case grpc::StatusCode::FAILED_PRECONDITION:
    case grpc::StatusCode::PERMISSION_DENIED:
    case grpc::StatusCode::UNIMPLEMENTED:
    case grpc::StatusCode::RESOURCE_EXHAUSTED:
      return true;
    default:
      return false;
  }
}

// One collector that could not contribute, as both stream surfaces report
// it: on the complete event of StreamProcessDocument and on the
// source_result of StreamDocument. The category is the one
// failure_category_for gives the leg's status class, which is what the
// unary surface puts on that collector's ErrorItem, so no surface can
// classify the same failure differently.
void report_collector_failure(pipestream::parse::v1::Collector collector, grpc::StatusCode code,
                              const std::string& error,
                              pipestream::parse::v1::CollectorFailure* failure) {
  failure->set_collector(collector);
  failure->set_error(error);
  failure->set_category(failure_category_for(code));
}

// One queued write. The message lives on the heap, as the Documents and
// pages moved into it do: a message on an arena of its own would turn each
// of those moves into a deep copy, a second Document held until the write.
struct Event {
  pipestream::parse::v1::DocumentStreamEvent message;
  // True for a CV page the scheduler delivered against a window credit:
  // writing it is what hands that credit back. Collector-projected page
  // events never took one.
  bool scheduler_credit = false;
};

// The page events one projection builds, keyed by page number so they go
// out in page order whatever order the projection touched them in.
using PageEvents = std::map<int, std::unique_ptr<Event>>;

// Where project_page_data_into builds each page: in its own event.
std::function<pipestream::parse::v1::PageData*(int)> page_in(PageEvents* events) {
  return [events](int page_number) {
    auto& event = (*events)[page_number];
    if (event == nullptr) event = std::make_unique<Event>();
    return event->message.mutable_page();
  };
}

// Debug lock-order counters. A thread that holds a reactor's mutex_ must
// not then take that reactor's assembly_mutex_; the order is always
// assembly_mutex_ then mutex_. gRPC callbacks take only mutex_.
#ifndef NDEBUG
struct StreamLockOrder {
  static thread_local int assembly;
  static thread_local int reactor;
};
thread_local int StreamLockOrder::assembly = 0;
thread_local int StreamLockOrder::reactor = 0;
#endif

class AssemblyMutex {
 public:
  void lock() {
#ifndef NDEBUG
    assert(StreamLockOrder::reactor == 0 &&
           "lock order is assembly_mutex_ then mutex_");
#endif
    mutex_.lock();
#ifndef NDEBUG
    ++StreamLockOrder::assembly;
#endif
  }
  void unlock() {
#ifndef NDEBUG
    --StreamLockOrder::assembly;
#endif
    mutex_.unlock();
  }

 private:
  std::mutex mutex_;
};

class ReactorMutex {
 public:
  void lock() {
    mutex_.lock();
#ifndef NDEBUG
    ++StreamLockOrder::reactor;
#endif
  }
  void unlock() {
#ifndef NDEBUG
    --StreamLockOrder::reactor;
#endif
    mutex_.unlock();
  }

 private:
  std::mutex mutex_;
};

// What a leg needs to finish a collector's Document before the reactor
// sees it, copied off the reactor so the work runs on the leg's thread.
struct OutcomePrep {
  std::optional<RepairOptions> repair;
  // Set when the enrichment leg runs on this stream's collector
  // Documents (enrichment_deliverable).
  std::shared_ptr<CollectorEndpoints> enrich;
  std::chrono::system_clock::time_point deadline;
};

// What the leg did to the Document it delivers.
struct PreparedOutcome {
  // The ref renumbering the repair pass applied.
  std::map<std::string, std::string> renamed;
  // The enrichment leg ran on the Document; `warnings` is what it said.
  bool enriched = false;
  std::vector<Warning> warnings;
  // DEADLINE_EXCEEDED when that leg ran out of time, which fails the stream.
  grpc::Status enrich_status;
  // Enrichment that was asked for and not done: the stream's parse is partial.
  std::vector<EnrichFailure> enrich_failures;
  // Structural findings from check_structure, run off the gate.
  google::protobuf::RepeatedPtrField<pipestream::parse::v1::StructureFinding> findings;
  grpc::Status structure_status;
};

class DocumentStreamReactor final
    : public grpc::ServerBidiReactor<pipestream::parse::v1::DocumentChunk,
                                     pipestream::parse::v1::DocumentStreamEvent> {
 public:
  DocumentStreamReactor(grpc::CallbackServerContext* context, PageScheduler& scheduler,
                        std::shared_ptr<CollectorEndpoints> endpoints,
                        std::optional<RepairOptions> repair,
                        std::shared_ptr<InflightBytes> inflight,
                        std::shared_ptr<const CollectorDocumentTransferObserver> transfer_observer,
                        std::shared_ptr<std::atomic<uint64_t>> folded_pages,
                        CallExecutor& executor, std::shared_ptr<std::atomic<size_t>> active_streams,
                        size_t max_active_streams,
                        std::shared_ptr<StreamLockProbe> lock_probe)
      : context_(context),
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
    StartRead(&incoming_);
  }

  // Bytes never handed to a leg return their charge with the call; bytes
  // that were handed off return it when their last holder drops them. The
  // stream slot went back when the call was finished (pump_locked); the
  // call here only covers a reactor torn down without ever finishing.
  ~DocumentStreamReactor() override {
    // Join the deadline watcher here, not in OnDone: OnDone may run while a
    // pin is still outstanding, and the last unpin can destroy this reactor
    // on another thread. Joining from both places races the jthread.
    stop_cv_deadline_watch();
    record_stream_completion_locked();
    if (inflight_ != nullptr) inflight_->release(charged_bytes_);
    return_slot();
  }

  void OnReadDone(bool ok) override {
    if (!ok) {
      if (ready_to_parse()) start_processing();
      return;
    }
    std::lock_guard<ReactorMutex> lock(mutex_);
    accept_chunk_locked();
  }

  void OnWriteDone(bool ok) override {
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

  void OnCancel() override {
    std::lock_guard<ReactorMutex> lock(mutex_);
    client_cancelled_ = true;
    // Pushed, not polled: every outbound call a leg has open is cancelled
    // here, on the thread that learned of the cancel.
    cancel_registry_->cancel();
    request_finish_locked(grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled"));
  }

  void OnDone() override {
    // gRPC's callback API transfers ownership of the reactor; OnDone must
    // delete it, but not on this event-manager thread if a pinned callback
    // is still computing. The gate mutex is held only to null the pointer
    // and, when no pin remains, to decide the delete. A pin outstanding
    // defers the delete to the last unpin, so OnDone never waits on a
    // document-sized repair or delta.
    const auto gate = callback_gate_;
    DocumentStreamReactor* dying = nullptr;
    {
      std::lock_guard<std::mutex> lock(gate->mutex);
      gate->reactor = nullptr;
      if (gate->pins == 0) dying = this;
      else gate->orphaned = this;
    }
    // Wake the watcher without joining it on this gRPC thread. The join
    // happens in the destructor, after the last pin drops, so OnDone never
    // waits on the watcher and never races the unpin that deletes us.
    if (cv_deadline_watch_.joinable()) cv_deadline_watch_.request_stop();
    // A leg still running has nobody left to deliver to.
    cancel_registry_->cancel();
    if (dying != nullptr) delete dying;
  }

 private:
  // Invariant: a callback may use `reactor` after reading a non-null
  // pointer only while it holds a pin. OnDone nulls the pointer so new
  // pins fail, then deletes the reactor only when `pins` is already 0;
  // otherwise the last unpin deletes it. The gate mutex is held only to
  // read or update the pointer and the pin count, never for the compute
  // phase of a callback and never for document-sized work.
  struct CallbackGate {
    std::mutex mutex;
    DocumentStreamReactor* reactor = nullptr;
    int pins = 0;
    DocumentStreamReactor* orphaned = nullptr;
    // The stream's cancel registry, set before any leg starts and never
    // changed, so a leg reads it without the mutex.
    std::weak_ptr<CancelRegistry> cancel;
  };

  // Takes one of the server's stream slots, or answers false at the cap.
  bool admit(std::shared_ptr<std::atomic<size_t>> active_streams, size_t max_active_streams) {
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
  void return_slot() {
    if (const auto slots = std::exchange(active_streams_, nullptr)) {
      slots->fetch_sub(1, std::memory_order_acq_rel);
    }
  }

  // The client half-closed. True when the stream ended with a document to
  // parse; a cancelled or truncated stream finishes the call instead.
  bool ready_to_parse() {
    std::lock_guard<ReactorMutex> lock(mutex_);
    if (client_cancelled_) {
      request_finish_locked(grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled"));
      return false;
    }
    if (!complete_seen_ || bytes_.empty()) {
      request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                         "stream must end with a non-empty complete chunk"));
      return false;
    }
    return true;
  }

  // One chunk of the upload: identity and options resolve from the first
  // chunk that carries them, the payload accumulates behind the size limit
  // (or inside the declared total_bytes, which was charged up front), both
  // digests take the chunk as it lands, and the next read starts. Anything
  // a chunk contradicts finishes the call.
  void accept_chunk_locked() {
    if (finish_requested_) return;
    if (complete_seen_) {
      request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                         "received data after complete chunk"));
      return;
    }
    if (!resolve_identity_locked()) return;
    resolve_options_locked();
    if (!resolve_total_bytes_locked()) return;
    const std::string& data = incoming_.data();
    if (total_bytes_.has_value()) {
      if (data.size() > *total_bytes_ - bytes_.size()) {
        request_finish_locked(grpc::Status(
            grpc::StatusCode::INVALID_ARGUMENT,
            "document exceeds its declared total_bytes of " + std::to_string(*total_bytes_)));
        return;
      }
    } else {
      if (data.size() > kMaximumDocumentBytes - bytes_.size()) {
        request_finish_locked(grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                                           "document exceeds 500 MiB streaming limit"));
        return;
      }
      if (inflight_ != nullptr) {
        if (!inflight_->try_acquire(data.size())) {
          request_finish_locked(grpc::Status(
              grpc::StatusCode::RESOURCE_EXHAUSTED,
              "in-flight document bytes would exceed GRPARSE_MAX_INFLIGHT_BYTES"));
          return;
        }
        charged_bytes_ += data.size();
      }
    }
    if (bytes_.empty() && !data.empty() && upload_may_be_pdf(data, filename_, content_type_)) {
      upload_sha256_.emplace();
    }
    upload_hash_.update(data);
    if (upload_sha256_.has_value()) upload_sha256_->update(data);
    bytes_.append(data);
    complete_seen_ = incoming_.complete();
    if (complete_seen_ && total_bytes_.has_value() && bytes_.size() != *total_bytes_) {
      request_finish_locked(grpc::Status(
          grpc::StatusCode::INVALID_ARGUMENT,
          "stream completed after " + std::to_string(bytes_.size()) + " of the " +
              std::to_string(*total_bytes_) + " bytes its total_bytes declared"));
      return;
    }
    incoming_.Clear();
    StartRead(&incoming_);
  }

  // The upload's declared size: taken from the first chunk that sets it,
  // which must come before any data, and repeated unchanged if at all. It
  // is checked against the size limit and the in-flight budget before a
  // byte is accepted, charged once, and reserved once, so the buffer never
  // regrows. False when the call was finished over it.
  bool resolve_total_bytes_locked() {
    if (!incoming_.has_total_bytes()) return true;
    const uint64_t declared = incoming_.total_bytes();
    if (total_bytes_.has_value()) {
      if (declared == *total_bytes_) return true;
      request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                         "total_bytes changed between chunks"));
      return false;
    }
    if (!bytes_.empty()) {
      request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                         "total_bytes must arrive before the first data"));
      return false;
    }
    if (declared == 0) {
      request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                         "total_bytes must be positive when set"));
      return false;
    }
    if (declared > kMaximumDocumentBytes) {
      request_finish_locked(grpc::Status(
          grpc::StatusCode::RESOURCE_EXHAUSTED,
          "document exceeds 500 MiB streaming limit (total_bytes " + std::to_string(declared) +
              ")"));
      return false;
    }
    if (inflight_ != nullptr) {
      if (!inflight_->try_acquire(declared)) {
        request_finish_locked(grpc::Status(
            grpc::StatusCode::RESOURCE_EXHAUSTED,
            "in-flight document bytes would exceed GRPARSE_MAX_INFLIGHT_BYTES (total_bytes " +
                std::to_string(declared) + ")"));
        return false;
      }
      charged_bytes_ += declared;
    }
    bytes_.reserve(static_cast<size_t>(declared));
    total_bytes_ = declared;
    return true;
  }

  // The document's identity: the first chunk names it and every later chunk
  // must agree. False when the call was finished over a disagreement.
  bool resolve_identity_locked() {
    if (document_id_.empty()) {
      document_id_ = incoming_.document_id();
      filename_ = fs::path(incoming_.filename()).filename();
      content_type_ = incoming_.content_type();
      doctype_ = classify_doctype(pipestream::parse::v1::INPUT_FORMAT_UNSPECIFIED,
                                  filename_.string(), content_type_);
      if (document_id_.empty() || filename_.empty()) {
        request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                           "first chunk requires document_id and filename"));
        return false;
      }
      return true;
    }
    if ((!incoming_.document_id().empty() && incoming_.document_id() != document_id_) ||
        (!incoming_.filename().empty() &&
         fs::path(incoming_.filename()).filename() != filename_)) {
      request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                         "all chunks must describe the same document"));
      return false;
    }
    return true;
  }

  // The collector selection resolves like the identity fields: the first
  // chunk whose list is non-empty wins. Recognition tuning resolves under
  // the same doctrine: the first chunk that sets a field wins. Validation
  // waits for the complete stream so a contradiction split across chunks is
  // still caught.
  void resolve_options_locked() {
    if (requested_collectors_.empty() && !incoming_.collectors().empty()) {
      for (const int value : incoming_.collectors()) {
        requested_collectors_.push_back(static_cast<pipestream::parse::v1::Collector>(value));
      }
    }
    if (!unlimited_ocr_ && incoming_.has_unlimited_ocr_options()) {
      unlimited_ocr_ = incoming_.unlimited_ocr_options();
    }
    if (!do_ocr_.has_value() && incoming_.has_do_ocr()) do_ocr_ = incoming_.do_ocr();
    if (!force_ocr_.has_value() && incoming_.has_force_ocr()) {
      force_ocr_ = incoming_.force_ocr();
    }
    if (!render_scale_.has_value() && incoming_.has_render_scale()) {
      render_scale_ = incoming_.render_scale();
    }
    if (!structure_validation_.has_value() && incoming_.has_structure_validation()) {
      structure_validation_ = incoming_.structure_validation();
    }
    if (structure_.rules.empty() && !incoming_.structure_validation_rules().empty()) {
      structure_.rules = incoming_.structure_validation_rules();
    }
    if (!structure_.repairs.has_value() && incoming_.has_structure_repairs()) {
      structure_.repairs = incoming_.structure_repairs();
    }
    if (!structure_.cell_limits.has_value() && incoming_.has_structure_table_cell_limits()) {
      structure_.cell_limits = incoming_.structure_table_cell_limits();
    }
    if (!slim_collector_documents_.has_value() && incoming_.has_slim_collector_documents()) {
      slim_collector_documents_ = incoming_.slim_collector_documents();
    }
    if (!repair_delta_.has_value() && incoming_.has_repair_delta()) {
      repair_delta_ = incoming_.repair_delta();
    }
    if (!convert_options_.has_value() && incoming_.has_options()) {
      convert_options_ = incoming_.options();
    }
  }

  // Setting a mirrored option both as a DocumentChunk scalar and inside
  // options, on any chunk, is INVALID_ARGUMENT naming both fields.
  grpc::Status scalar_options_conflict_locked() const {
    if (!convert_options_.has_value()) return grpc::Status::OK;
    const auto& options = *convert_options_;
    const auto conflict = [](const char* scalar, const char* nested) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          std::string("option '") + nested + "' is set both as DocumentChunk." +
                              scalar + " and as options." + nested);
    };
    if (!requested_collectors_.empty() && options.collectors_size() > 0) {
      return conflict("collectors", "collectors");
    }
    if (do_ocr_.has_value() && options.has_do_ocr()) return conflict("do_ocr", "do_ocr");
    if (force_ocr_.has_value() && options.has_force_ocr()) {
      return conflict("force_ocr", "force_ocr");
    }
    if (render_scale_.has_value() && options.has_render_scale()) {
      return conflict("render_scale", "render_scale");
    }
    if (structure_validation_.has_value() && options.has_structure_validation()) {
      return conflict("structure_validation", "structure_validation");
    }
    if (!structure_.rules.empty() && options.structure_validation_rules_size() > 0) {
      return conflict("structure_validation_rules", "structure_validation_rules");
    }
    if (structure_.repairs.has_value() && options.has_structure_repairs()) {
      return conflict("structure_repairs", "structure_repairs");
    }
    if (structure_.cell_limits.has_value() && options.has_structure_table_cell_limits()) {
      return conflict("structure_table_cell_limits", "structure_table_cell_limits");
    }
    if (unlimited_ocr_.has_value() && options.has_unlimited_ocr_options()) {
      return conflict("unlimited_ocr_options", "unlimited_ocr_options");
    }
    return grpc::Status::OK;
  }

  // ConvertDocumentOptions built from the stream's resolved options and
  // any mirrored scalars options left unset, so one mapper sees both.
  pipestream::parse::v1::ConvertDocumentOptions effective_options_locked() const {
    pipestream::parse::v1::ConvertDocumentOptions effective =
        convert_options_.value_or(pipestream::parse::v1::ConvertDocumentOptions{});
    if (!effective.has_do_ocr() && do_ocr_.has_value()) effective.set_do_ocr(*do_ocr_);
    if (!effective.has_force_ocr() && force_ocr_.has_value()) {
      effective.set_force_ocr(*force_ocr_);
    }
    if (!effective.has_render_scale() && render_scale_.has_value()) {
      effective.set_render_scale(*render_scale_);
    }
    if (effective.collectors().empty()) {
      for (const auto id : requested_collectors_) effective.add_collectors(id);
    }
    if (!effective.has_structure_validation() && structure_validation_.has_value()) {
      effective.set_structure_validation(*structure_validation_);
    }
    if (effective.structure_validation_rules().empty()) {
      effective.mutable_structure_validation_rules()->CopyFrom(structure_.rules);
    }
    if (!effective.has_structure_repairs() && structure_.repairs.has_value()) {
      *effective.mutable_structure_repairs() = *structure_.repairs;
    }
    if (!effective.has_structure_table_cell_limits() && structure_.cell_limits.has_value()) {
      *effective.mutable_structure_table_cell_limits() = *structure_.cell_limits;
    }
    if (!effective.has_unlimited_ocr_options() && unlimited_ocr_.has_value()) {
      *effective.mutable_unlimited_ocr_options() = *unlimited_ocr_;
    }
    return effective;
  }

  // The plan one stream resolves to: the legs that will run and what the CV
  // leg runs with. `started` is false when the stream was finished instead,
  // either by an invalid tuning or by a plan with no runnable leg in it.
  struct StreamPlan {
    std::shared_ptr<const std::string> bytes;
    // The upload's FNV-1a, finished from the per-chunk state.
    uint64_t content_hash = 0;
    PageScheduler::OcrTuning tuning;
    std::vector<pipestream::parse::v1::Collector> remotes;
    std::vector<pipestream::parse::v1::Collector> locals;
    bool pdf = false;
    bool want_cv = false;
    bool pdf_routing = false;
    bool started = false;
    // The upload's resolved type, decided once: the format refusal reads it
    // and the terminal event's origin stamps it (read_origin).
    MimetypeResolution mimetype;
  };

  // The request's content hash and sniffed mimetype, stamped on the
  // terminal event's origin.
  struct DocumentOrigin {
    uint64_t hash = 0;
    MimetypeResolution mimetype;
  };

  // A stream worker resolves the plan, sniffs the upload (up to 500 MiB;
  // its digests were fed chunk by chunk) and spawns the legs, which is not
  // work a gRPC event-manager thread may be handed: every call multiplexed
  // on it, Health included, would stall behind it. It reaches the reactor
  // through the gate like every other off-reactor callback. A full pool
  // refuses the stream instead of growing a thread for it.
  void start_processing() {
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

  // Pins the reactor, runs `fn`, then unpins. The gate mutex is held only
  // to read the pointer and update the pin count, not for `fn`. Compute
  // that does not need the reactor belongs before this call.
  template <typename Fn>
  static void with_reactor(const std::weak_ptr<CallbackGate>& weak_gate, Fn&& fn) {
    const auto gate = weak_gate.lock();
    if (gate == nullptr) return;
    DocumentStreamReactor* reactor = nullptr;
    {
      std::lock_guard<std::mutex> lock(gate->mutex);
      if (gate->reactor == nullptr) return;
      reactor = gate->reactor;
      ++gate->pins;
    }
    struct Unpin {
      std::shared_ptr<CallbackGate> gate;
      ~Unpin() {
        DocumentStreamReactor* dying = nullptr;
        {
          std::lock_guard<std::mutex> lock(gate->mutex);
          --gate->pins;
          if (gate->pins == 0 && gate->orphaned != nullptr) {
            dying = gate->orphaned;
            gate->orphaned = nullptr;
          }
        }
        if (dying != nullptr) delete dying;
      }
    } unpin{gate};
    std::forward<Fn>(fn)(*reactor);
  }

  // A throw on the processing thread finishes the call with its mapped
  // status instead of terminating the process.
  static void process_guarded(const std::weak_ptr<CallbackGate>& weak_gate) {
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
  static void process(const std::weak_ptr<CallbackGate>& weak_gate) {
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

  void launch(const StreamPlan& plan, const DocumentOrigin& origin) {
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
  std::shared_ptr<const std::string> take_bytes_locked() {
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
  StreamPlan resolve_plan() {
    StreamPlan plan;
    std::lock_guard<ReactorMutex> lock(mutex_);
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
      const grpc::Status option_status = validate_options(*convert_options_, kStreamSurface);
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
  void count_parts_locked(const std::vector<pipestream::parse::v1::Collector>& plan_ids,
                          StreamPlan* plan) {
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
  static DocumentOrigin read_origin(uint64_t hash, const MimetypeResolution& mimetype,
                                    const fs::path& filename) {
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

  void stamp_origin(const DocumentOrigin& origin) {
    std::lock_guard<ReactorMutex> lock(mutex_);
    document_bytes_hash_ = origin.hash;
    origin_mimetype_ = origin.mimetype;
    doctype_ = classify_doctype(pipestream::parse::v1::INPUT_FORMAT_UNSPECIFIED,
                                filename_.string(), origin.mimetype.mimetype);
  }

  void record_collector_done_cv_locked(const grpc::Status& status) {
    if (!cv_active_ || cv_recorded_) return;
    cv_recorded_ = true;
    const auto elapsed_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - cv_started_)
            .count());
    record_collector_call(pipestream::parse::v1::COLLECTOR_GRPARSE_CV,
                          collector_call_status_for(status.ok(), status.error_code()),
                          elapsed_ns, assembly_warnings_.size());
  }

  // Submits the document to the in-process CV pipeline and wires its
  // callbacks through the gate. Shared by the plain CV plan leg and by the
  // pdf routing leg once the inspector's classification has named the pages
  // needing OCR; a submission failure degrades like any CV failure.
  void submit_cv(std::shared_ptr<const std::string> bytes, bool pdf,
                 PageScheduler::OcrTuning tuning) {
    {
      std::lock_guard<ReactorMutex> lock(mutex_);
      cv_started_ = std::chrono::steady_clock::now();
      cv_active_ = true;
      cv_tuning_ = tuning;
      // page_range keeps original page numbers, so the in-order emitter
      // starts at the span's first page rather than at 1.
      if (tuning.page_range.has_value() && next_page_ < tuning.page_range->first) {
        next_page_ = tuning.page_range->first;
      }
      // The CV pages of a PDF get its AcroForm widgets on their repair
      // event. The bytes are kept for that read, which starts once the
      // pages are recognized (on_scheduler_finish).
      if (pdf && form_widgets_deliverable(false)) form_widget_bytes_ = bytes;
      // Catalog families the CV path cannot read. Held until the inspector
      // has either lent its catalog or failed; a CV run with no inspector
      // starts the backend read before recognition is submitted, so the
      // catalog part is pending before any page can finish.
      if (pdf && pdf_catalog_backend_configured() && !inspector_catalog_.has_value()) {
        catalog_bytes_ = bytes;
      }
    }
    // Count the catalog part before the scheduler can finish: a fast CV
    // run, especially with the repair event off, can settle the stream in
    // the gap after submit and drop the catalog warnings and fields.
    start_backend_catalog_fetch();
    try {
      const std::weak_ptr<CallbackGate> weak_gate = callback_gate_;
      auto ticket = scheduler_.submit(
          std::move(bytes), pdf, tuning,
          PageScheduler::Callbacks{
              [weak_gate](int total_pages) {
                with_reactor(weak_gate, [total_pages](DocumentStreamReactor& reactor) {
                  reactor.on_document(total_pages);
                });
              },
              [weak_gate](int page_number, std::shared_ptr<const OcrPage> page) {
                PageScheduler::DeliveryResult result =
                    PageScheduler::DeliveryResult::kCancelled;
                with_reactor(weak_gate, [&](DocumentStreamReactor& reactor) {
                  result = reactor.on_page(page_number, std::move(page));
                });
                return result;
              },
              [weak_gate](std::exception_ptr failure) {
                with_reactor(weak_gate, [&failure](DocumentStreamReactor& reactor) {
                  reactor.on_scheduler_finish(std::move(failure));
                });
              }});
      std::lock_guard<ReactorMutex> lock(mutex_);
      ticket_ = std::move(ticket);
      if (finish_requested_) cancel_ticket_locked();
      start_cv_deadline_watch_locked();
    } catch (...) {
      std::unique_lock<ReactorMutex> lock(mutex_);
      const grpc::Status status = status_from_exception(std::current_exception());
      record_collector_done_cv_locked(status);
      record_part_failure_locked(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, status);
      settle_part(lock);
      return;
    }
  }

  OutcomePrep outcome_prep() {
    std::lock_guard<ReactorMutex> lock(mutex_);
    OutcomePrep prep;
    prep.repair = repair_;
    if (enrichment_deliverable(true)) prep.enrich = endpoints_;
    prep.deadline = inbound_deadline_;
    return prep;
  }

  StructureRequest structure_snapshot() {
    std::lock_guard<ReactorMutex> lock(mutex_);
    return structure_;
  }

  // A collector's Document is complete the moment its leg has it, so the
  // whole-document steps run on it there, on the leg's thread and outside
  // every lock, in the order ConvertSource keeps: the repair pass, then the
  // enrichment leg (a blocking call to another service). Streamed pages
  // went out before the pass; the renumbering it applies is what lets the
  // repair event name renamed refs instead of resending every item after a
  // retired one.
  //
  // The same goes for the spelling of held images: a collector that still
  // writes a base64 data: URI is read here, once, as the unary surface
  // reads it at the merge, so the stream answers with bytes too.
  //
  // The stream has no request options, so the enrichment leg runs the jobs
  // ConvertSource runs under its default options: the deployment's own
  // (ChartDerenderOptions as GRPARSE_ENRICH_* configure it), which ask for
  // no code or formula crop.
  static PreparedOutcome prepare_outcome(const OutcomePrep& prep,
                                         const std::weak_ptr<CallbackGate>& weak_gate,
                                         CollectorOutcome* outcome) {
    PreparedOutcome prepared;
    hold_image_bytes(&outcome->document);
    if (!outcome->success) return prepared;
    if (prep.repair.has_value()) {
      const ReferenceRenameLog log;
      run_repair_pass(&outcome->document, *prep.repair);
      prepared.renamed = log.renames();
    }
    if (prep.enrich != nullptr) {
      ChartDerenderReport report =
          derender_charts(prep.enrich->enrich_channel(), prep.enrich->derender(),
                          &outcome->document, prep.deadline, leg_cancelled(weak_gate));
      prepared.enriched = true;
      prepared.enrich_status = enrich_leg_status(report);
      prepared.enrich_failures = std::move(report.failures);
      prepared.warnings = std::move(report.warnings);
    }
    return prepared;
  }

  static void deliver(const std::weak_ptr<CallbackGate>& weak_gate,
                      pipestream::parse::v1::Collector id, CollectorOutcome outcome,
                      bool pages_streamed = false, uint64_t duration_ns = 0,
                      std::optional<PdfFormWidgetAnswer> form_widgets = std::nullopt) {
    reject_invalid_table_cells(&outcome);
    reject_invalid_tracks(&outcome);
    PreparedOutcome prepared;
    if (outcome.success) {
      std::optional<OutcomePrep> prep;
      with_reactor(weak_gate,
                   [&prep](DocumentStreamReactor& reactor) { prep = reactor.outcome_prep(); });
      if (!prep.has_value()) return;  // the call is gone
      prepared = prepare_outcome(*prep, weak_gate, &outcome);
    }
    // Repair already ran off the gate. Widgets and the structural check
    // do too, so OnDone on a gRPC thread never waits on a document-sized
    // pass; the gate is pinned only to enqueue.
    if (outcome.success) {
      if (form_widgets.has_value() && form_widgets->answered) {
        fold_pdf_form_widgets(form_widgets->pages, form_widgets->engine, &outcome.document);
      }
      StructureRequest structure;
      bool have_structure = false;
      with_reactor(weak_gate, [&structure, &have_structure](DocumentStreamReactor& reactor) {
        structure = reactor.structure_snapshot();
        have_structure = true;
      });
      if (!have_structure) return;
      prepared.structure_status =
          check_structure(outcome.document, structure, kStreamSurface, &prepared.findings);
    }
    with_reactor(weak_gate, [id, &outcome, pages_streamed, duration_ns, &form_widgets,
                             &prepared](DocumentStreamReactor& reactor) {
      reactor.on_collector_done(id, std::move(outcome), pages_streamed, duration_ns,
                                std::move(form_widgets), std::move(prepared));
    });
  }

  // Whether this stream has an event that can carry a PDF's AcroForm
  // widgets, which is what decides whether it asks a PDF backend for them.
  // The repair event carries them for any pages; without it only a whole
  // collector Document does, and a slimmed one leaves its items to the
  // repair event. A stream with neither names the step as left out
  // (name_omitted_steps_locked) instead of reading widgets for nobody.
  bool form_widgets_deliverable(bool collector_document) const {
    return pdf_form_widget_backend_configured() && post_steps_deliverable(collector_document);
  }

  // The same question for what the enrichment leg adds (a chart's table on
  // its picture), with the same answer: the repair event, or a whole
  // collector Document.
  bool enrichment_deliverable(bool collector_document) const {
    return enrichment_configured() && post_steps_deliverable(collector_document);
  }

  bool post_steps_deliverable(bool collector_document) const {
    if (repair_delta_wanted()) return true;
    return collector_document && !slim_collector_documents_.value_or(false);
  }

  // The enrichment leg exists on this deployment and has a job to run
  // under default options: the condition ConvertSource runs it on.
  bool enrichment_configured() const {
    return endpoints_ != nullptr && endpoints_->has_derender() &&
           endpoints_->derender().any_job();
  }

  // The streamed pages' fold once the whole-document passes ran on it: the
  // terminal event's heading levels, the list grouping for CV pages, the
  // repair pass, and the renumbering those applied.
  struct PreparedFold {
    pipestream::document::v1::Document after;
    std::map<std::string, std::string> renamed;
  };

  // What the CV pages' post leg brings back.
  struct CvPostAnswer {
    // The fold the enrichment leg ran on, and what the leg said; absent
    // when the leg was not asked for it.
    std::optional<PreparedFold> fold;
    std::vector<Warning> enrichment_warnings;
    // DEADLINE_EXCEEDED when the enrichment leg ran out of time.
    grpc::Status enrich_status;
    // Enrichment work that was not done.
    std::vector<EnrichFailure> enrich_failures;
    // The PDF backend's answer for the AcroForm widgets; absent when the
    // leg was not asked for them.
    std::optional<PdfFormWidgetAnswer> form_widgets;
  };

  // The heading levels the terminal event ships, clustered once from every
  // CV page's header heights. The post leg needs them as soon as the pages
  // are recognized, the complete event when the last part lands.
  const std::map<std::string, int32_t>& levels_locked() {
    if (!levels_.has_value()) {
      levels_.emplace();
      if (!header_heights_.empty()) {
        if (!heading_.enabled) {
          for (const HeaderHeight& header : header_heights_) {
            (*levels_)[header.self_ref] = 1;
          }
        } else {
          *levels_ = infer_heading_levels(std::move(header_heights_), heading_);
        }
      }
    }
    return *levels_;
  }

  // The whole-document passes on the streamed pages' fold, as the unary
  // path runs them on the CV Document: the heading levels, the list
  // grouping for CV pages, the repair pass. Throws what the passes throw.
  PreparedFold prepare_fold_locked() {
    PreparedFold fold;
    fold.after = stream_fold_.document();
    apply_section_header_levels(levels_locked(), &fold.after);
    const ReferenceRenameLog log;
    if (fold_has_cv_) group_list_items(&fold.after);
    std::optional<RepairOptions> repair;
    {
      std::lock_guard<ReactorMutex> lock(mutex_);
      repair = repair_;
    }
    if (repair.has_value()) {
      // The CV pages' pass counts toward the server's repair totals as
      // the unary path's does; inspector pages already counted with
      // their collector's Document.
      if (fold_has_cv_) {
        run_repair_pass(&fold.after, *repair);
      } else {
        repair_document(&fold.after, *repair);
      }
    }
    fold.renamed = log.renames();
    return fold;
  }

  // The steps ConvertSource runs on the finished CV Document that call
  // another service: the enrichment leg over the repaired pages, and the
  // AcroForm widget read of a PDF. Both run on one stream worker, off the
  // reactor, cancelled with the client like every leg's; the leg holds the
  // terminal event as one more part and its answer waits for
  // settle_fold_locked, which folds it in and computes the repair event.
  //
  // It starts when recognition is done, not beside it. The enrichment leg
  // reads the repaired document, which needs every page. The widget read
  // then finds the document the page source uploaded already held by the
  // backend, and names it by its hash instead of sending the bytes a
  // second time.
  //
  // A worker the full queue refuses is a step that ran and failed, said on
  // the complete event in each step's own words; the pages are not failed
  // for it.
  void start_cv_post_leg() {
    std::shared_ptr<const std::string> bytes;
    {
      std::lock_guard<ReactorMutex> lock(mutex_);
      bytes = std::move(form_widget_bytes_);
      form_widget_bytes_.reset();
    }
    std::shared_ptr<PreparedFold> fold;
    if (enrichment_configured()) {
      bool want_fold = false;
      {
        std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
        {
          std::lock_guard<ReactorMutex> lock(mutex_);
          want_fold = enrichment_deliverable(false);
        }
        want_fold = want_fold && !stream_fold_.empty() && !fold_settled_;
        if (want_fold) {
          try {
            fold = std::make_shared<PreparedFold>(prepare_fold_locked());
          } catch (const std::exception&) {
            // settle_fold_locked runs the same passes when the last part
            // lands, meets the same failure and says it there; the
            // enrichment leg has no document to read.
            fold.reset();
          }
        }
      }
      // No repair event to carry what the leg adds to these pages (the
      // client turned it off, so the stream kept no fold of them), or no
      // repaired document to read: the step is named as left out.
      if (fold == nullptr) {
        std::lock_guard<ReactorMutex> lock(mutex_);
        enrichment_left_out_ = true;
      }
    }
    if (bytes == nullptr && fold == nullptr) return;
    const std::weak_ptr<CallbackGate> weak_gate = callback_gate_;
    const std::chrono::system_clock::time_point deadline = inbound_deadline_;
    std::string refused;
    grpc::StatusCode refused_code = grpc::StatusCode::RESOURCE_EXHAUSTED;
    {
      // Count the part before the worker can finish it: the completion
      // takes mutex_, so it cannot settle a part that is not yet pending.
      std::lock_guard<ReactorMutex> lock(mutex_);
      if (client_cancelled_ || finish_requested_) return;
      ++pending_parts_;
    }
    try {
      const bool queued =
          executor_.submit([weak_gate, bytes, fold, endpoints = endpoints_, deadline] {
            // The part this leg holds is settled whatever happens in it:
            // a step that throws is a step that failed, said in its words.
            CvPostAnswer answer;
            if (fold != nullptr) {
              try {
                ChartDerenderReport report =
                    derender_charts(endpoints->enrich_channel(), endpoints->derender(),
                                    &fold->after, deadline, leg_cancelled(weak_gate));
                answer.enrich_status = enrich_leg_status(report);
                answer.enrich_failures = std::move(report.failures);
                answer.enrichment_warnings = std::move(report.warnings);
              } catch (const std::exception& error) {
                say_enrichment_not_run(fold->after, endpoints->derender(),
                                       grpc::StatusCode::INTERNAL, error.what(), &answer);
              }
              answer.fold = std::move(*fold);
            }
            if (bytes != nullptr) {
              try {
                answer.form_widgets = fetch_pdf_form_widgets_from_backend(
                    *bytes, deadline, {}, leg_cancelled(weak_gate));
              } catch (const std::exception& error) {
                answer.form_widgets.emplace();
                answer.form_widgets->warnings.emplace_back(
                    pipestream::document::v1::WARNING_CODE_FORM_FIELDS_UNREADABLE,
                    std::string("AcroForm widgets not read: ") + error.what());
              }
            }
            with_reactor(weak_gate, [&answer](DocumentStreamReactor& reactor) {
              reactor.on_cv_post_done(std::move(answer));
            });
          });
      if (queued) return;
      refused = "the stream worker queue is full (GRPARSE_STREAM_QUEUE)";
    } catch (const std::exception& error) {
      refused = error.what();
      refused_code = grpc::StatusCode::INTERNAL;
    }
    std::unique_lock<ReactorMutex> lock(mutex_);
    keep_cv_post_locked(unrun_cv_post(bytes != nullptr, fold, refused_code, refused));
    settle_part(lock);
  }

  // An enrichment leg that never ran is a warning, and a failure when the
  // pages held something for it to do.
  static void say_enrichment_not_run(const pipestream::document::v1::Document& document,
                                     const ChartDerenderOptions& options, grpc::StatusCode code,
                                     const std::string& why, CvPostAnswer* answer) {
    answer->enrichment_warnings.emplace_back("document enrich: not run: " + why);
    if (const auto items = enrichable_items(document, options); !items.empty()) {
      answer->enrich_failures.push_back(
          enrich_not_run(code, items.size(), "the leg was not run: " + why));
    }
  }

  // The answer of a post leg that could not run: each step it was asked for
  // is stated as failed, and the prepared fold comes back as it went.
  CvPostAnswer unrun_cv_post(bool widgets, const std::shared_ptr<PreparedFold>& fold,
                             grpc::StatusCode code, const std::string& why) const {
    CvPostAnswer answer;
    if (fold != nullptr) {
      say_enrichment_not_run(fold->after, endpoints_->derender(), code, why, &answer);
      answer.fold = std::move(*fold);
    }
    if (widgets) {
      answer.form_widgets.emplace();
      answer.form_widgets->warnings.emplace_back(
          pipestream::document::v1::WARNING_CODE_FORM_FIELDS_UNREADABLE,
          "AcroForm widgets not read: " + why);
    }
    return answer;
  }

  void keep_cv_post_locked(CvPostAnswer answer) {
    prepared_fold_ = std::move(answer.fold);
    fold_enrichment_warnings_ = std::move(answer.enrichment_warnings);
    report_enrich_failures_locked(answer.enrich_failures);
    form_widgets_ = std::move(answer.form_widgets);
  }

  void on_cv_post_done(CvPostAnswer answer) {
    std::unique_lock<ReactorMutex> lock(mutex_);
    if (client_cancelled_ || finish_requested_) return;
    if (!answer.enrich_status.ok()) {
      // An enrichment cut short fails the stream as it fails the request:
      // no complete event passes the pages for the enriched document.
      request_finish_locked(answer.enrich_status);
      return;
    }
    keep_cv_post_locked(std::move(answer));
    settle_part(lock);
  }

  // Asks the PDF backend for catalog families the CV path cannot read.
  // Starts once we know pdf-inspector will not lend them: no inspector on
  // this stream, the inspector already failed, or an early CV start whose
  // inspector then failed. The inspector still in flight holds the bytes
  // until release_inspector_hold decides.
  void start_backend_catalog_fetch() {
    std::shared_ptr<const std::string> bytes;
    {
      std::lock_guard<ReactorMutex> lock(mutex_);
      if (client_cancelled_ || finish_requested_) return;
      if (catalog_fetch_started_ || inspector_waiting_ || inspector_catalog_.has_value() ||
          catalog_bytes_ == nullptr) {
        return;
      }
      catalog_fetch_started_ = true;
      bytes = std::move(catalog_bytes_);
      catalog_bytes_.reset();
      ++pending_parts_;
    }
    const std::weak_ptr<CallbackGate> weak_gate = callback_gate_;
    const std::chrono::system_clock::time_point deadline = context_->deadline();
    std::string refused;
    try {
      const bool queued = executor_.submit([weak_gate, bytes, deadline] {
        PdfCatalogAnswer answer;
        try {
          answer = fetch_pdf_catalog_from_backend(*bytes, deadline, {}, leg_cancelled(weak_gate));
        } catch (const std::exception& error) {
          answer.warnings.emplace_back(pipestream::document::v1::WARNING_CODE_UNSPECIFIED,
                                       std::string("PDF catalog not read: ") + error.what());
        }
        with_reactor(weak_gate, [&answer](DocumentStreamReactor& reactor) {
          reactor.on_catalog_done(std::move(answer));
        });
      });
      if (queued) return;
      refused = "the stream worker queue is full (GRPARSE_STREAM_QUEUE)";
    } catch (const std::exception& error) {
      refused = error.what();
    }
    PdfCatalogAnswer answer;
    answer.warnings.emplace_back(pipestream::document::v1::WARNING_CODE_UNSPECIFIED,
                                 "PDF catalog not read: " + refused);
    std::unique_lock<ReactorMutex> lock(mutex_);
    catalog_answer_ = std::move(answer);
    settle_part(lock);
  }

  void on_catalog_done(PdfCatalogAnswer answer) {
    std::optional<std::exception_ptr> deferred_finish;
    {
      std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
      {
        std::unique_lock<ReactorMutex> lock(mutex_);
        if (client_cancelled_ || finish_requested_) return;
        catalog_answer_ = std::move(answer);
      }
      drain_ready_cv_pages();
      std::unique_lock<ReactorMutex> lock(mutex_);
      if (client_cancelled_ || finish_requested_) return;
      deferred_finish = std::move(deferred_cv_finish_);
      deferred_cv_finish_.reset();
      if (!deferred_finish.has_value()) {
        settle_part(lock);
        return;
      }
    }
    on_scheduler_finish(std::move(*deferred_finish));
    std::unique_lock<ReactorMutex> lock(mutex_);
    if (client_cancelled_ || finish_requested_) return;
    settle_part(lock);
  }

  // True while a backend catalog read is in flight and pdf-inspector is
  // not the catalog source. CV pages wait so their events can carry the
  // answer. An inspector still in flight does not hold pages: the early
  // OCR route must emit the first CV page before the trailer.
  bool hold_cv_pages_for_backend_catalog() {
    std::lock_guard<ReactorMutex> lock(mutex_);
    return catalog_fetch_started_ && !catalog_answer_.has_value() &&
           !inspector_catalog_.has_value() && !inspector_waiting_;
  }

  // Assembles every consecutive completed CV page into events_. Caller
  // holds assembly_mutex_.
  void drain_ready_cv_pages() {
    std::vector<std::unique_ptr<Event>> ready;
    std::vector<Warning> page_warnings;
    while (true) {
      auto page_it = completed_pages_.find(next_page_);
      if (page_it == completed_pages_.end()) break;
      auto event = std::make_unique<Event>();
      append_page_data(*page_it->second, next_page_, &assembly_cursor_,
                       event->message.mutable_page(), &page_warnings);
      std::optional<PdfCatalog> page_catalog;
      {
        std::lock_guard<ReactorMutex> catalog_lock(mutex_);
        if (inspector_catalog_.has_value()) {
          page_catalog = inspector_catalog_;
        } else if (catalog_answer_.has_value() && catalog_answer_->answered) {
          page_catalog = catalog_answer_->catalog;
        }
      }
      if (page_catalog.has_value()) {
        apply_pdf_catalog_to_page(*page_catalog, event->message.mutable_page());
      }
      pass_demand_.note(*page_it->second);
      page_scores_.push_back(page_confidence(*page_it->second, next_page_));
      fold_locked(event->message.page());
      fold_has_cv_ = true;
      collect_header_heights(event->message.page(), &header_heights_);
      completed_pages_.erase(page_it);
      event->scheduler_credit = true;
      ready.push_back(std::move(event));
      ++next_page_;
    }
    std::lock_guard<ReactorMutex> lock(mutex_);
    if (client_cancelled_ || finish_requested_) return;
    for (Warning& warning : page_warnings) assembly_warnings_.push_back(std::move(warning));
    for (auto& event : ready) {
      event->message.set_document_id(document_id_);
      event->message.set_total_pages(total_pages_);
      events_.push_back(std::move(event));
    }
    pump_locked();
  }

  // The widget step's warnings join the complete event's, as they join the
  // CV collector's on the unary Document, and one the CV leg already said
  // in the same words is not said twice.
  void take_form_widget_warnings_locked(std::vector<Warning> warnings) {
    form_widgets_ran_ = true;
    for (Warning& warning : warnings) {
      if (std::ranges::find(assembly_warnings_, warning) != assembly_warnings_.end()) continue;
      assembly_warnings_.push_back(std::move(warning));
    }
  }

  // The enrichment leg ran on one of the stream's documents. What it could
  // not add it said, item by item where it knows the item, and that joins
  // the complete event's warnings, the CV collector's on the unary
  // Document.
  void take_enrichment_warnings_locked(std::vector<Warning> warnings) {
    std::ranges::move(warnings, std::back_inserter(assembly_warnings_));
  }

  // Queues one leg on the stream pool. A throw inside the leg (an
  // allocation, a thread the leg itself could not start) becomes the leg's
  // failure through the same gate path as any failed outcome, never
  // std::terminate. A leg the full queue refuses fails that collector on the
  // spot with RESOURCE_EXHAUSTED (a capacity failure on the complete event),
  // and the parse degrades as it does for any failed leg. Called with the
  // gate held, so the reactor is alive.
  template <typename Body>
  void start_leg(pipestream::parse::v1::Collector id, Body body) {
    const std::weak_ptr<CallbackGate> weak_gate = callback_gate_;
    bool queued = false;
    try {
      queued = executor_.submit(
          [weak_gate, id, body = std::make_shared<Body>(std::move(body))]() mutable {
            try {
              (*body)(weak_gate);
            } catch (...) {
              deliver(weak_gate, id, outcome_from_exception(std::current_exception()));
            }
          });
    } catch (...) {
      on_collector_done(id, outcome_from_exception(std::current_exception()));
      return;
    }
    if (queued) return;
    CollectorOutcome refused;
    refused.code = grpc::StatusCode::RESOURCE_EXHAUSTED;
    refused.error = std::string(collector_name(id)) +
                    " collector: not started, the stream worker queue is full "
                    "(GRPARSE_STREAM_QUEUE)";
    on_collector_done(id, std::move(refused));
  }

  // How a leg's own calls learn the client is gone: a cancel, a client
  // that stopped reading, a failing finish, or a torn-down reactor. Pushed
  // through the stream's registry, so each outbound ClientContext is
  // cancelled the moment the reactor is; the gate check stays as the answer
  // for code that asks between calls.
  static CollectorCancelled leg_cancelled(std::weak_ptr<CallbackGate> weak_gate) {
    std::weak_ptr<CancelRegistry> registry;
    if (const auto gate = weak_gate.lock()) registry = gate->cancel;
    return CollectorCancelled(std::move(registry), [weak_gate = std::move(weak_gate)] {
      // Pin like every other off-reactor callback: holding the gate mutex
      // while client_gone() takes mutex_ deadlocks with a pin that holds
      // mutex_ and then needs the gate to unpin.
      bool gone = true;
      with_reactor(weak_gate, [&gone](DocumentStreamReactor& reactor) {
        gone = reactor.client_gone();
      });
      return gone;
    });
  }

  // What the pdf routing leg runs with, copied off the reactor.
  struct PdfLeg {
    std::shared_ptr<CollectorEndpoints> endpoints;
    std::shared_ptr<const std::string> bytes;
    bool pdf = false;
    CollectorDeadline deadline;
    PageScheduler::OcrTuning tuning;
    bool previews = false;
    // The fast path's Document gets the AcroForm widgets (see
    // form_widgets_deliverable).
    bool form_widgets = false;
  };

  // The pdf routing leg: the inspector's classification decides whether the
  // parse is the collector's own fast-path Document (text-based) or the
  // in-process CV pipeline restricted to the pages the inspector named as
  // needing OCR. A failed classification degrades to the unrouted CV path,
  // never to a failed parse. Runs on a stream worker for the same reason
  // spawn_remote_collector does: the collector call is a blocking client,
  // cancelled like the other remote legs once the client is gone.
  //
  // The fast path streams: each clean page's slice of the inspector's fold
  // goes to the client as it arrives, while the rest of the document is
  // still being read. The first page that is not clean stops the run, and
  // once the trailer is in, the pages after the run take whichever route
  // the whole document would have taken: their held slices when it is
  // still the fast path, the CV pipeline over just those pages otherwise.
  void spawn_pdf_router(std::shared_ptr<const std::string> bytes, bool pdf,
                        PageScheduler::OcrTuning tuning) {
    PdfLeg leg{endpoints_, std::move(bytes), pdf, inbound_deadline_, std::move(tuning),
               previews_, pdf && form_widgets_deliverable(true)};
    start_leg(pipestream::parse::v1::COLLECTOR_PDF,
              [leg = std::move(leg)](const std::weak_ptr<CallbackGate>& weak_gate) mutable {
                run_pdf_route(weak_gate, std::move(leg));
              });
  }

  static void run_pdf_route(const std::weak_ptr<CallbackGate>& weak_gate, PdfLeg leg) {
    // Previews rendered for streamed pages, kept to dress the whole
    // Document's pages without rendering them a second time. One lazy
    // PagePreviewSession serves the whole stream so the PDF is hashed and
    // probed at most once instead of once per page.
    std::optional<PagePreviewSession> preview_session;
    if (leg.previews) {
      CollectorCancelled gone = leg_cancelled(weak_gate);
      const CollectorDeadline deadline = leg.deadline;
      std::shared_ptr<CancelRegistry> registry = gone.registry();
      preview_session.emplace(
          leg.bytes,
          [gone = std::move(gone), deadline] {
            return std::chrono::system_clock::now() >= deadline || gone();
          },
          deadline, leg.tuning.passwords, std::move(registry));
    }
    std::map<int, pipestream::document::v1::PageItem> previews;
    // The previews that could not be rendered, kept until the leg knows
    // which event carries its warnings.
    std::vector<Warning> preview_warnings;
    const auto stream_page = [&weak_gate, &preview_session, &previews,
                              &preview_warnings](PdfPageSlice slice) {
      if (preview_session.has_value()) {
        std::ranges::move(preview_session->attach(
                              &slice.document, std::pair<int, int>{slice.page_no, slice.page_no}),
                          std::back_inserter(preview_warnings));
        if (const auto page = slice.document.pages().find(slice.page_no);
            page != slice.document.pages().end()) {
          previews[slice.page_no] = page->second;
        }
      }
      bool accepted = false;
      with_reactor(weak_gate, [&slice, &accepted](DocumentStreamReactor& reactor) {
        accepted = reactor.on_streamed_page(std::move(slice));
      });
      return accepted;
    };
    // An info event that already forces recognition on every page settles
    // the route before the inspector has read a page: the CV run starts
    // right there, beside the inspector's drain, instead of after its
    // trailer. Its tuning is the one the trailer would have produced (kForce
    // and kOff ignore the OCR page set the trailer could still widen).
    bool submitted_early = false;
    const auto submit_on_info = [&weak_gate, &leg, &submitted_early](const PdfClassification& info) {
      if (!pdf_info_forces_ocr(info)) return;
      PageScheduler::OcrTuning tuning = leg.tuning;
      if (tuning.mode == PageScheduler::OcrTuning::Mode::kSelective) {
        tuning.mode = PageScheduler::OcrTuning::Mode::kForce;
      }
      with_reactor(weak_gate, [&](DocumentStreamReactor& reactor) {
        submitted_early = true;
        reactor.hold_for_inspector();
        reactor.submit_cv(leg.bytes, leg.pdf, std::move(tuning));
      });
    };
    const auto pdf_started = std::chrono::steady_clock::now();
    PdfParseResult parsed = collect_pdf(
        leg.endpoints == nullptr
            ? nullptr
            : leg.endpoints->channel(pipestream::parse::v1::COLLECTOR_PDF),
        *leg.bytes, leg.deadline, leg.tuning.page_range, leg_cancelled(weak_gate), stream_page,
        submit_on_info);
    const auto pdf_elapsed_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - pdf_started)
            .count());
    const PdfRouteDecision route = route_pdf_by_classification(parsed.classification);
    // The request's own mode, before the route touches it: the CV run was
    // forced exactly when the route had a selective request to force.
    const bool forced =
        route.force_ocr && leg.tuning.mode == PageScheduler::OcrTuning::Mode::kSelective;
    if (submitted_early) {
      // The CV run owns the result; the drained inspector settles the hold
      // it kept on the terminal event, adding its failure if it failed and
      // what the CV pages take from it if it did not.
      preview_session.reset();
      record_collector_call(
          pipestream::parse::v1::COLLECTOR_PDF,
          collector_call_status_for(parsed.outcome.success, parsed.outcome.code),
          pdf_elapsed_ns, parsed.outcome.warnings.size());
      with_reactor(weak_gate, [&parsed, &route, forced](DocumentStreamReactor& reactor) {
        if (parsed.outcome.success) reactor.note_cv_route(parsed, route, forced);
        reactor.release_inspector_hold(parsed.outcome);
      });
      return;
    }
    const bool streamed = parsed.streamed_pages > 0;
    if (parsed.outcome.success && route.fast_path) {
      if (streamed) {
        // Every page the run left behind is the fast path's too.
        for (auto& slice : parsed.held_pages) {
          if (!stream_page(std::move(slice))) break;
        }
        for (const auto& [page_no, page] : previews) {
          auto& whole = (*parsed.outcome.document.mutable_pages())[page_no];
          if (page.has_image()) *whole.mutable_image() = page.image();
        }
      } else if (preview_session.has_value()) {
        // Rendered before the reactor sees the document, on this thread,
        // where the blocking work already is.
        std::ranges::move(
            preview_session->attach(&parsed.outcome.document, leg.tuning.page_range),
            std::back_inserter(preview_warnings));
      }
      preview_session.reset();
      std::ranges::move(preview_warnings, std::back_inserter(parsed.outcome.warnings));
      // The widgets are the PDF backend's to read, and this thread is where
      // the leg's blocking calls already are; the reactor folds the answer
      // in once the repair pass has run on the Document.
      std::optional<PdfFormWidgetAnswer> form_widgets;
      if (leg.form_widgets) {
        form_widgets = fetch_pdf_form_widgets_from_backend(*leg.bytes, leg.deadline, {},
                                                           leg_cancelled(weak_gate));
      }
      deliver(weak_gate, pipestream::parse::v1::COLLECTOR_PDF, std::move(parsed.outcome),
              streamed, pdf_elapsed_ns, std::move(form_widgets));
      return;
    }
    preview_session.reset();
    if (streamed) {
      // The run's pages are on the wire; what is left is recognition's,
      // starting at the first page the run did not reach.
      int first_left = 0;
      int page_count = 0;
      with_reactor(weak_gate, [&first_left, &page_count](DocumentStreamReactor& reactor) {
        std::lock_guard<AssemblyMutex> assembly(reactor.assembly_mutex_);
        std::lock_guard<ReactorMutex> lock(reactor.mutex_);
        first_left = reactor.next_page_;
        page_count = reactor.total_pages_;
      });
      if (first_left == 0) return;  // the call is gone
      with_reactor(weak_gate, [first_left](DocumentStreamReactor& reactor) {
        reactor.note_streamed_prefix(first_left);
      });
      if (first_left > page_count) {
        // Every page went out and only the Document's own checks failed:
        // the part settles on the collector's outcome, with nothing left
        // to recognize.
        std::ranges::move(preview_warnings, std::back_inserter(parsed.outcome.warnings));
        deliver(weak_gate, pipestream::parse::v1::COLLECTOR_PDF, std::move(parsed.outcome),
                /*pages_streamed=*/true, pdf_elapsed_ns);
        return;
      }
      // The run's pages keep the previews they streamed with, and no
      // collector document follows them: the ones that got none are said on
      // the complete event.
      with_reactor(weak_gate, [&preview_warnings](DocumentStreamReactor& reactor) {
        reactor.note_preview_failures(std::move(preview_warnings));
      });
      leg.tuning.page_range =
          std::pair<int, int>{first_left, leg.tuning.page_range.has_value()
                                              ? leg.tuning.page_range->second
                                              : std::numeric_limits<int>::max()};
    }
    record_collector_call(
        pipestream::parse::v1::COLLECTOR_PDF,
        collector_call_status_for(parsed.outcome.success, parsed.outcome.code),
        pdf_elapsed_ns, parsed.outcome.warnings.size());
    if (parsed.outcome.success) {
      apply_route_pages(route, &leg.tuning);
      if (forced) leg.tuning.mode = PageScheduler::OcrTuning::Mode::kForce;
      with_reactor(weak_gate, [&parsed, &route, forced](DocumentStreamReactor& reactor) {
        reactor.note_cv_route(parsed, route, forced);
      });
    } else {
      // The degradation stays visible: the pdf collector's failure rides
      // the complete event as a failure entry while the in-process CV path
      // parses the document, same as any collector failing beside a
      // surviving one. The pending part itself is settled by the CV run.
      with_reactor(weak_gate, [&parsed](DocumentStreamReactor& reactor) {
        reactor.note_pdf_fallback(parsed.outcome);
      });
    }
    with_reactor(weak_gate, [&leg](DocumentStreamReactor& reactor) {
      reactor.submit_cv(std::move(leg.bytes), leg.pdf, std::move(leg.tuning));
    });
  }

  // Pages before first_left came from the inspector's text layer as they
  // arrived; the rest go to recognition. The complete event says so, since
  // one document now carries both readings.
  void note_streamed_prefix(int first_left) {
    std::lock_guard<ReactorMutex> lock(mutex_);
    assembly_warnings_.push_back(
        "pages 1-" + std::to_string(first_left - 1) +
        " streamed from the pdf inspector's text layer as they were read; pages " +
        std::to_string(first_left) + " onward went through the CV path");
  }

  // Page images a streamed run asked for and did not get, when recognition
  // takes the rest of the document and the run's own outcome is never
  // delivered.
  void note_preview_failures(std::vector<Warning> warnings) {
    std::lock_guard<ReactorMutex> lock(mutex_);
    std::ranges::move(warnings, std::back_inserter(assembly_warnings_));
  }

  // The inspector read the document and the CV path produces its pages. No
  // collector Document stands for those pages, so what the unary leg puts on
  // the CV Document from the inspector's read (route_pdf_leg: the source
  // metadata the CV path cannot read itself, and the route's typed warning)
  // is kept here for the complete event. The inspector's own extraction
  // warnings describe the extraction that was not taken, and stay behind on
  // both surfaces.
  void note_cv_route(const PdfParseResult& parsed, const PdfRouteDecision& route, bool forced) {
    std::lock_guard<ReactorMutex> lock(mutex_);
    inspector_catalog_ = catalog_from_inspector_document(parsed.outcome.document);
    catalog_bytes_.reset();
    if (parsed.outcome.document.has_source_meta()) {
      inspector_source_meta_ = parsed.outcome.document.source_meta();
      // Each field names the collector that answered it, the record the
      // merge leaves on the unary Document's source metadata.
      pipestream::document::v1::CollectorSource claimant;
      claimant.set_collector(collector_name(pipestream::parse::v1::COLLECTOR_PDF));
      claim_fields(&*inspector_source_meta_, claimant);
    }
    route_warnings_.push_back(cv_route_warning(parsed.classification, route, forced));
  }

  // The CV run started on the info event while the inspector still
  // streams: the terminal event waits for the inspector as one more part,
  // so a failure it ends with still rides the complete event.
  void hold_for_inspector() {
    std::lock_guard<ReactorMutex> lock(mutex_);
    inspector_waiting_ = true;
    ++pending_parts_;
  }

  // An inspector that fails is a failure entry on the complete event, and
  // a typed warning there too (WARNING_CODE_COLLECTOR_FALLBACK, as on the
  // unary Document): the pages were read without the inspector's result,
  // and a client learns how a document was read from its warnings.
  void release_inspector_hold(const CollectorOutcome& outcome) {
    {
      std::lock_guard<ReactorMutex> lock(mutex_);
      inspector_waiting_ = false;
      if (!outcome.success) {
        static constexpr std::string_view kAlreadyReading =
            "the CV path was already reading the document on the inspector's OCR recommendation";
        record_part_failure_locked(
            pipestream::parse::v1::COLLECTOR_PDF,
            grpc::Status(outcome.code, outcome.error + "; " + std::string(kAlreadyReading)));
        route_warnings_.push_back(
            Warning(pipestream::document::v1::WARNING_CODE_COLLECTOR_FALLBACK,
                    "pdf collector failed (" + outcome.error + "); " +
                        std::string(kAlreadyReading)));
      } else {
        catalog_bytes_.reset();
      }
    }
    if (!outcome.success) start_backend_catalog_fetch();
    std::unique_lock<ReactorMutex> lock(mutex_);
    settle_part(lock);
  }

  void note_pdf_fallback(const CollectorOutcome& outcome) {
    std::lock_guard<ReactorMutex> lock(mutex_);
    record_part_failure_locked(
        pipestream::parse::v1::COLLECTOR_PDF,
        grpc::Status(outcome.code, outcome.error + "; fell back to the in-process CV path"));
    route_warnings_.push_back(pdf_fallback_warning(outcome.error));
  }

  // An in-process collector runs on a stream worker for the same reason a
  // remote one does: the fold is straight-line work on the request bytes,
  // not a gRPC reaction, and the gate keeps its completion safe against
  // reactor teardown.
  void spawn_local_collector(pipestream::parse::v1::Collector id,
                             std::shared_ptr<const std::string> bytes) {
    start_leg(id, [id, bytes](const std::weak_ptr<CallbackGate>& weak_gate) {
      const auto started = std::chrono::steady_clock::now();
      CollectorOutcome outcome = run_local_collector(id, *bytes);
      const auto elapsed_ns = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - started)
              .count());
      deliver(weak_gate, id, std::move(outcome), /*pages_streamed=*/false, elapsed_ns);
    });
  }

  // True once the client is gone: it cancelled or stopped reading.
  bool client_gone() {
    std::lock_guard<ReactorMutex> lock(mutex_);
    return client_cancelled_ || context_->IsCancelled();
  }

  // A remote collector runs on a stream worker: it is a blocking client
  // stream, not a gRPC reaction. The gate keeps its completion safe against
  // reactor teardown exactly like the scheduler callbacks. A client cancel
  // abandons the result and cancels the leg's own call (pushed through the
  // stream's cancel registry, and a torn-down reactor reads as gone); the
  // leg's deadline, the sooner of this call's own and the collector's cap,
  // still bounds it. ConvertDocumentOptions.ebcdic_layout,
  // lol_html_options, and render_scale fill CollectorRules, which
  // run_remote_collector already forwards.
  void spawn_remote_collector(pipestream::parse::v1::Collector id,
                              std::shared_ptr<const std::string> bytes) {
    std::string document_id;
    std::string filename;
    std::string content_type;
    CollectorRules rules;
    {
      std::lock_guard<ReactorMutex> lock(mutex_);
      document_id = document_id_;
      filename = filename_.string();
      content_type = content_type_;
      rules = collector_rules_;
      rules.passwords = passwords_;
      if (unlimited_ocr_) rules.unlimited_ocr = *unlimited_ocr_;
      const pipestream::parse::v1::ConvertDocumentOptions effective = effective_options_locked();
      if (effective.has_render_scale()) rules.render_scale = effective.render_scale();
    }
    start_leg(id, [endpoints = endpoints_, id, bytes, document_id, filename, content_type,
                   rules = std::move(rules), inbound_deadline = inbound_deadline_](
                      const std::weak_ptr<CallbackGate>& weak_gate) {
      const auto started = std::chrono::steady_clock::now();
      CollectorOutcome outcome =
          run_remote_collector(id, endpoints, document_id, filename, content_type, bytes,
                               rules, inbound_deadline, leg_cancelled(weak_gate));
      const auto elapsed_ns = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - started)
              .count());
      deliver(weak_gate, id, std::move(outcome), /*pages_streamed=*/false, elapsed_ns);
    });
  }

  // The scheduler counts the pages it will deliver; pages the inspector
  // already streamed come before them.
  void on_document(int total_pages) {
    std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
    std::lock_guard<ReactorMutex> lock(mutex_);
    total_pages_ = (next_page_ - 1) + total_pages;
  }

  // One page of the inspector's fast path, the moment its slice is final.
  // It takes the next page number, continues the stream's text offsets,
  // and advances the ref cursor past its items, so a CV run that takes over
  // after it neither reuses a ref nor restarts the offsets. False once the
  // call is gone or finishing, which stops the run.
  bool on_streamed_page(PdfPageSlice slice) {
    PageEvents pages;
    {
      std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
      project_page_data_into(slice.document, pipestream::parse::v1::TEXT_SOURCE_DIGITAL_PDF,
                             page_in(&pages), &assembly_cursor_.utf_offset);
      assembly_cursor_.text_index += static_cast<uint64_t>(slice.document.texts_size());
      assembly_cursor_.table_index += static_cast<uint64_t>(slice.document.tables_size());
      assembly_cursor_.picture_index += static_cast<uint64_t>(slice.document.pictures_size());
      if (slice.document.texts_size() > 0) assembly_cursor_.has_text = true;
      // A slice names its own page; a page with nothing on it still goes out
      // as an empty page, so the client sees every page number once.
      if (pages.empty()) {
        auto* empty = page_in(&pages)(slice.page_no);
        empty->set_page_number(slice.page_no);
        empty->mutable_page_meta()->set_page_no(slice.page_no);
      }
      for (auto& [_, event] : pages) fold_locked(event->message.page());
      next_page_ = slice.page_no + 1;
      std::lock_guard<ReactorMutex> lock(mutex_);
      if (client_cancelled_ || finish_requested_) return false;
      total_pages_ = std::max({total_pages_, slice.page_count, slice.page_no});
      for (auto& [_, event] : pages) {
        event->message.set_document_id(document_id_);
        event->message.set_total_pages(total_pages_);
        events_.push_back(std::move(event));
      }
      pump_locked();
      return true;
    }
  }

  PageScheduler::DeliveryResult on_page(int page_number, std::shared_ptr<const OcrPage> page) {
    // Drain and enqueue stay under assembly_mutex_ together: two assembly
    // workers can finish pages out of order, and releasing the lock between
    // the drain and the enqueue would let a later page reach events_ first.
    std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
    {
      std::lock_guard<ReactorMutex> lock(mutex_);
      if (client_cancelled_) return PageScheduler::DeliveryResult::kCancelled;
      if (buffered_pages_ >= maximum_buffered_pages_) {
        completed_pages_.clear();
        if (write_in_flight_ && !events_.empty()) {
          events_.erase(std::next(events_.begin()), events_.end());
          buffered_pages_ = events_.front()->scheduler_credit ? 1 : 0;
        } else {
          events_.clear();
          buffered_pages_ = 0;
        }
        request_finish_locked(grpc::Status(
            grpc::StatusCode::RESOURCE_EXHAUSTED,
            "client did not consume page events within the bounded stream buffer"));
        return PageScheduler::DeliveryResult::kCancelled;
      }
      ++buffered_pages_;
    }
    completed_pages_.emplace(page_number, std::move(page));
    if (hold_cv_pages_for_backend_catalog()) {
      return PageScheduler::DeliveryResult::kAccepted;
    }
    drain_ready_cv_pages();
    std::lock_guard<ReactorMutex> lock(mutex_);
    if (client_cancelled_ || finish_requested_) {
      return PageScheduler::DeliveryResult::kCancelled;
    }
    return PageScheduler::DeliveryResult::kAccepted;
  }

  void on_scheduler_finish(std::exception_ptr failure) {
    int next_page = 0;
    bool leftover_pages = false;
    PassDemand demand;
    {
      std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
      next_page = next_page_;
      leftover_pages = !completed_pages_.empty();
      demand = pass_demand_;
    }
    bool start_post = false;
    {
      std::unique_lock<ReactorMutex> lock(mutex_);
      if (client_cancelled_ || context_->IsCancelled()) {
        const grpc::Status cancelled(grpc::StatusCode::CANCELLED, "request cancelled");
        record_collector_done_cv_locked(cancelled);
        request_finish_locked(cancelled);
        return;
      }
      if (leftover_pages && catalog_fetch_started_ && !catalog_answer_.has_value() &&
          !inspector_catalog_.has_value() && !inspector_waiting_) {
        deferred_cv_finish_ = std::move(failure);
        return;
      }
      grpc::Status status = status_from_exception(std::move(failure));
      // Unary CvCollector fails the CV leg when document_timeout (or the
      // call deadline) passes, even if the scheduler later finishes. Raster
      // sources ignore tuning.deadline, so the stream applies the same cut.
      if (inbound_deadline_ != kNoCollectorDeadline &&
          std::chrono::system_clock::now() >= inbound_deadline_) {
        status = grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED,
                              "document deadline exceeded before every page was read");
      } else if (status.ok() && (next_page != total_pages_ + 1 || leftover_pages)) {
        status = grpc::Status(grpc::StatusCode::INTERNAL,
                              "scheduler completed before every page was assembled");
      }
      if (status.ok()) {
        // A pass this deployment runs without is said once for the document,
        // on the complete event, now that every page has shown what it held.
        for (Warning& warning :
             disabled_pass_warnings(scheduler_.model_passes(), cv_tuning_, demand)) {
          assembly_warnings_.push_back(std::move(warning));
        }
      }
      record_collector_done_cv_locked(status);
      if (status.ok()) {
        ++succeeded_parts_;
        start_post = true;
      } else {
        record_part_failure_locked(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, status);
        settle_part(lock);
        return;
      }
    }
    if (start_post) start_cv_post_leg();
    std::unique_lock<ReactorMutex> lock(mutex_);
    settle_part(lock);
  }

  // `pages_streamed`: the collector's pages already went out one by one
  // (the inspector's streamed fast path), so only the whole Document
  // follows here.
  //
  // `form_widgets`: what a PDF backend answered for the document's AcroForm
  // widgets, when this is the inspector's fast-path Document and the leg
  // asked (run_pdf_route).
  void on_collector_done(pipestream::parse::v1::Collector collector, CollectorOutcome outcome,
                         bool pages_streamed = false, uint64_t duration_ns = 0,
                         std::optional<PdfFormWidgetAnswer> form_widgets = std::nullopt,
                         PreparedOutcome prepared = {}) {
    record_collector_call(collector,
                          collector_call_status_for(outcome.success, outcome.code),
                          duration_ns, outcome.warnings.size());
    // A successful outcome arrives prepared (prepare_outcome, on the leg's
    // thread): repaired, enriched where the stream runs that leg, its held
    // images as bytes.
    const std::map<std::string, std::string>& renamed = prepared.renamed;
    // Widgets and the structural check already ran off the gate in deliver.
    const bool widgets_folded = outcome.success && form_widgets.has_value();
    google::protobuf::RepeatedPtrField<pipestream::parse::v1::StructureFinding> findings =
        std::move(prepared.findings);
    const grpc::Status structure_status = prepared.structure_status;

    // Compute the page events, fold copy and delta into locals under
    // assembly_mutex_; mutex_ is taken only to enqueue.
    PageEvents pages;
    std::optional<pipestream::parse::v1::DocumentRepairDelta> delta;
    if (outcome.success) {
      // Projection and the repair delta are the compute phase: mutex_ stays
      // free so OnWriteDone can return a CV page credit while they run.
      if (lock_probe_ != nullptr) {
        lock_probe_->collector_delta_computing.store(true, std::memory_order_release);
        if (lock_probe_->on_collector_delta_compute) lock_probe_->on_collector_delta_compute();
      }
      if (!pages_streamed) {
        namespace parse = pipestream::parse::v1;
        auto source = parse::TEXT_SOURCE_UNSPECIFIED;
        if (collector == parse::COLLECTOR_PDF) source = parse::TEXT_SOURCE_DIGITAL_PDF;
        if (collector == parse::COLLECTOR_UNLIMITED_OCR) source = parse::TEXT_SOURCE_OCR;
        project_page_data_into(outcome.document, source, page_in(&pages));
      }
      if (pages_streamed) {
        std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
        bool want_delta = false;
        {
          std::lock_guard<ReactorMutex> lock(mutex_);
          want_delta = repair_delta_wanted();
        }
        if (!fold_has_cv_ && !fold_settled_) {
          fold_settled_ = true;
          if (want_delta) {
            delta = repair_delta(stream_fold_.document(), outcome.document, renamed, collector,
                                 &stream_fold_.preview_digests());
          }
        }
      } else if (!pages.empty()) {
        bool want_delta = false;
        {
          std::lock_guard<ReactorMutex> lock(mutex_);
          want_delta = repair_delta_wanted();
        }
        if (want_delta) {
          PageFold fold;
          for (const auto& [_, event] : pages) fold.fold(event->message.page());
          count_folded_pages(pages.size());
          delta = repair_delta(fold.document(), outcome.document, {}, collector,
                               &fold.preview_digests());
        }
      }
      if (lock_probe_ != nullptr) {
        lock_probe_->collector_delta_computing.store(false, std::memory_order_release);
      }
    }

    std::unique_lock<ReactorMutex> lock(mutex_);
    if (client_cancelled_ || finish_requested_) return;
    if (!prepared.enrich_status.ok()) {
      // An enrichment cut short fails the stream, as it fails the request.
      request_finish_locked(prepared.enrich_status);
      return;
    }
    if (!structure_status.ok()) {
      // ENFORCE: the first collector Document that breaks a rule fails the
      // stream, the way the unary surfaces fail the request.
      request_finish_locked(structure_status);
      return;
    }
    if (outcome.success) {
      // The order the unary Document's warnings keep: enrichment, then the
      // widgets.
      if (prepared.enriched) {
        take_enrichment_warnings_locked(std::move(prepared.warnings));
        report_enrich_failures_locked(prepared.enrich_failures);
      } else if (enrichment_configured()) {
        enrichment_left_out_ = true;
      }
    }
    if (widgets_folded) take_form_widget_warnings_locked(std::move(form_widgets->warnings));
    if (outcome.success) {
      // A collector's finished document reaches the stream as page events
      // first, the same shape the CV pipeline emits page by page, so a
      // consumer that renders pages sees an inspector-routed text PDF
      // exactly as it sees a rasterized one. The whole document follows
      // as the collector-document event for consumers that want it intact.
      const bool paged = pages_streamed || !pages.empty();
      if (!pages.empty()) {
        total_pages_ = std::max(total_pages_, static_cast<int>(pages.size()));
        for (auto& [_, page_event] : pages) {
          page_event->message.set_document_id(document_id_);
          page_event->message.set_total_pages(total_pages_);
          events_.push_back(std::move(page_event));
        }
      }
      const bool delta_sent = delta.has_value();
      if (delta.has_value()) {
        auto delta_event = std::make_unique<Event>();
        delta_event->message.set_document_id(document_id_);
        delta_event->message.set_total_pages(total_pages_);
        *delta_event->message.mutable_repair() = std::move(*delta);
        events_.push_back(std::move(delta_event));
      }
      if (paged && slim_collector_documents_.value_or(false)) {
        slim(&outcome.document);
        // The form subtree goes with the items its field items name, when a
        // repair event went out to carry it.
        if (delta_sent) {
          outcome.document.clear_field_regions();
          outcome.document.clear_field_items();
        }
      }
      auto event = std::make_unique<Event>();
      event->message.set_document_id(document_id_);
      event->message.set_total_pages(total_pages_);
      auto* collector_document = event->message.mutable_collector_document();
      collector_document->set_collector(collector);
      if (transfer_observer_ && transfer_observer_->before_transfer) {
        transfer_observer_->before_transfer();
      }
      *collector_document->mutable_document() = std::move(outcome.document);
      if (transfer_observer_ && transfer_observer_->after_transfer) {
        transfer_observer_->after_transfer();
      }
      for (const Warning& warning : outcome.warnings) {
        report_time_limit_locked(collector, warning);
        collector_document->add_warnings(warning.message);
        stamp_warning(warning, collector_name(collector),
                      collector_document->add_typed_warnings());
      }
      collector_document->mutable_structure_findings()->Swap(&findings);
      events_.push_back(std::move(event));
      ++succeeded_parts_;
    } else {
      record_part_failure_locked(collector,
                                 grpc::Status(outcome.code, outcome.error));
    }
    settle_part(lock);
  }

  void record_part_failure_locked(pipestream::parse::v1::Collector collector,
                                  grpc::Status status) {
    report_collector_failure(collector, status.error_code(), status.error_message(),
                             collector_failures_.Add());
    if (first_failure_status_.ok()) first_failure_status_ = std::move(status);
  }

  // Work a time limit cut short is a failure beside its warning, as the
  // unary surface reports it (report_time_limits): the part still counts as
  // delivered, and the stream's parse is partial.
  void report_time_limit_locked(pipestream::parse::v1::Collector collector,
                                const Warning& warning) {
    if (!warning.ran_out_of_time) return;
    report_collector_failure(collector, grpc::StatusCode::DEADLINE_EXCEEDED, warning.message,
                             collector_failures_.Add());
  }

  // Enrichment that was asked for and not done is a failure of the CV
  // collector, as on the unary surface: the pages are delivered and the
  // stream's parse is partial.
  void report_enrich_failures_locked(const std::vector<EnrichFailure>& failures) {
    for (const EnrichFailure& failure : failures) {
      report_collector_failure(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, failure.code,
                               failure.error, collector_failures_.Add());
    }
  }

  // One collector part finished. True when this was the last part of a
  // successful parse: the caller drops mutex_ and runs finish_last_part
  // so the fold delta is computed off the reactor lock.
  bool part_done_locked() {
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

  void settle_part(std::unique_lock<ReactorMutex>& lock) {
    if (!part_done_locked()) {
      pump_locked();
      return;
    }
    lock.unlock();
    finish_last_part();
  }

  // Fold delta and the complete event, computed on the calling non-gRPC
  // thread. Every part is done, so no on_page or on_collector_done races
  // the computation; OnCancel during it sets client_cancelled_ and the
  // commit drops the events.
  void finish_last_part() {
    std::optional<PreparedFold> prepared;
    std::optional<PdfFormWidgetAnswer> widgets;
    std::vector<Warning> fold_enrichment_warnings;
    {
      std::lock_guard<ReactorMutex> lock(mutex_);
      if (client_cancelled_ || finish_requested_) return;
      prepared = std::move(prepared_fold_);
      prepared_fold_.reset();
      widgets = std::move(form_widgets_);
      form_widgets_.reset();
      fold_enrichment_warnings = std::move(fold_enrichment_warnings_);
    }
    if (lock_probe_ != nullptr) {
      lock_probe_->fold_delta_computing.store(true, std::memory_order_release);
      if (lock_probe_->on_fold_delta_compute) lock_probe_->on_fold_delta_compute();
    }
    std::map<std::string, int32_t> levels;
    google::protobuf::RepeatedPtrField<pipestream::parse::v1::StructureFinding> findings;
    std::optional<pipestream::parse::v1::DocumentRepairDelta> delta;
    std::vector<Warning> extra_warnings;
    std::optional<pipestream::parse::v1::ConfidenceScores> confidence;
    grpc::Status fold_status = grpc::Status::OK;
    bool enrichment_left_out = false;
    bool widgets_ran = false;
    {
      std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
      levels = levels_locked();
      fold_status = settle_fold_assembly(levels, &findings, &delta, &extra_warnings,
                                         std::move(prepared), std::move(widgets),
                                         std::move(fold_enrichment_warnings),
                                         &enrichment_left_out, &widgets_ran);
      confidence = document_confidence(page_scores_);
    }
    if (lock_probe_ != nullptr) {
      lock_probe_->fold_delta_computing.store(false, std::memory_order_release);
    }
    std::lock_guard<ReactorMutex> lock(mutex_);
    if (client_cancelled_ || finish_requested_) return;
    if (enrichment_left_out) enrichment_left_out_ = true;
    if (widgets_ran) form_widgets_ran_ = true;
    for (Warning& warning : extra_warnings) assembly_warnings_.push_back(std::move(warning));
    if (!fold_status.ok()) {
      request_finish_locked(fold_status);
      return;
    }
    if (delta.has_value()) {
      auto repair = std::make_unique<Event>();
      repair->message.set_document_id(document_id_);
      repair->message.set_total_pages(total_pages_);
      *repair->message.mutable_repair() = std::move(*delta);
      events_.push_back(std::move(repair));
    }
    auto event = std::make_unique<Event>();
    event->message.set_document_id(document_id_);
    event->message.set_total_pages(total_pages_);
    auto* complete = event->message.mutable_complete();
    auto* origin = complete->mutable_origin();
    origin->set_filename(filename_.string());
    origin->set_mimetype(origin_mimetype_.mimetype);
    origin->set_mimetype_evidence(origin_mimetype_.evidence);
    origin->set_binary_hash(document_bytes_hash_);
    complete->mutable_section_header_levels()->insert(levels.begin(), levels.end());
    if (!repair_delta_wanted()) complete->set_repair_delta_omitted(true);
    complete->mutable_structure_findings()->Swap(&findings);
    for (const Warning& warning : assembly_warnings_) {
      report_time_limit_locked(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, warning);
      complete->add_warnings(warning.message);
      stamp_warning(warning, collector_name(pipestream::parse::v1::COLLECTOR_GRPARSE_CV),
                    complete->add_typed_warnings());
    }
    for (const Warning& warning : route_warnings_) {
      complete->add_warnings(warning.message);
      stamp_warning(warning, collector_name(pipestream::parse::v1::COLLECTOR_GRPARSE_CV),
                    complete->add_typed_warnings());
    }
    *complete->mutable_collector_failures() = collector_failures_;
    if (inspector_source_meta_.has_value()) {
      *complete->mutable_source_meta() = std::move(*inspector_source_meta_);
    } else if (catalog_answer_.has_value() && catalog_answer_->answered &&
               catalog_answer_->catalog.source_meta.has_value()) {
      *complete->mutable_source_meta() = *catalog_answer_->catalog.source_meta;
    } else if (inspector_catalog_.has_value() && inspector_catalog_->source_meta.has_value()) {
      *complete->mutable_source_meta() = *inspector_catalog_->source_meta;
    }
    name_omitted_steps_locked(complete);
    if (confidence.has_value()) *complete->mutable_confidence() = *confidence;
    events_.push_back(std::move(event));
    request_finish_locked(grpc::Status::OK);
  }

  // The unary path ends with two steps over the whole document, each a
  // call to another service, and the stream runs both: the AcroForm widgets
  // of a PDF, delivered on the repair event or in the PDF collector's own
  // Document, and the enrichment leg, run on every collector Document
  // before it is delivered and on the CV pages' fold before its repair
  // event. A step is named here when this stream did not run it on a
  // document it delivered: no event could carry what the step adds
  // (post_steps_deliverable), or, for the widgets, the pages came from
  // neither the PDF collector nor the CV pipeline. Each is named only when
  // ConvertSource with default options would have run it for this document
  // on this deployment, so the complete event never lets a stream pass for
  // the unary result where it is not. A step that ran and failed is not
  // named: its warning on the complete event says what it could not add.
  void name_omitted_steps_locked(pipestream::parse::v1::DocumentComplete* complete) const {
    if (pdf_ && pdf_form_widget_backend_configured() && !form_widgets_ran_) {
      complete->add_omitted_steps(pipestream::parse::v1::STREAM_OMITTED_STEP_FORM_FIELDS);
    }
    if (enrichment_configured() && enrichment_left_out_) {
      complete->add_omitted_steps(pipestream::parse::v1::STREAM_OMITTED_STEP_ENRICHMENT);
    }
  }

  // The CV pipeline's pages (and an inspector-streamed prefix ahead of
  // them) went out as recognized, before anything whole-document could run
  // on them. Here the stream catches up with the unary path: the fold of
  // those pages, with the terminal event's heading levels applied, gets the
  // list grouping and the repair pass, the structural rules check the
  // result when the request validates, and whatever the passes changed goes
  // out as the repair event. Inspector-only pages whose collector Document
  // never arrived get the repair pass alone.
  //
  // No collector Document stands for these pages, so this is the one place
  // their structure can be checked. REPORT appends to `findings`; a non-OK
  // return ends the stream: ENFORCE's FAILED_PRECONDITION, or the failure
  // that kept a requested check from running. Only a request that does not
  // validate may lose its repair event to a warning.
  grpc::Status settle_fold_assembly(
      const std::map<std::string, int32_t>& levels,
      google::protobuf::RepeatedPtrField<pipestream::parse::v1::StructureFinding>* findings,
      std::optional<pipestream::parse::v1::DocumentRepairDelta>* delta,
      std::vector<Warning>* extra_warnings, std::optional<PreparedFold> prepared,
      std::optional<PdfFormWidgetAnswer> widgets, std::vector<Warning> fold_enrichment_warnings,
      bool* enrichment_left_out, bool* widgets_ran) {
    std::optional<PdfCatalog> inspector_catalog;
    std::optional<PdfCatalogAnswer> catalog_answer;
    {
      std::lock_guard<ReactorMutex> lock(mutex_);
      inspector_catalog = inspector_catalog_;
      catalog_answer = catalog_answer_;
    }
    const auto take_catalog_warnings = [&] {
      if (inspector_catalog.has_value() || !catalog_answer.has_value()) return;
      for (const Warning& warning : catalog_answer->warnings) {
        extra_warnings->push_back(warning);
      }
    };
    // A client that opted out of the repair event leaves no fold, and a
    // fold already settled has nothing left to repair. Catalog warnings
    // still belong on the complete event: they describe a backend read
    // that ran, whether or not a Document remains to apply the answer to.
    if (stream_fold_.empty() || fold_settled_) {
      take_catalog_warnings();
      return grpc::Status::OK;
    }
    fold_settled_ = true;
    bool validates = false;
    bool want_delta = false;
    // Copy-constructed under the lock, not default-constructed and then
    // assigned. GCC's ASan build annotates the RepeatedField a default
    // StructureRequest holds and, once this function inlines that chain,
    // can report the annotation as a maybe-uninitialized read of
    // `structure`; -Werror makes that a failed Sanitizer battery build.
    // Whether GCC reports it depends on its inlining, so this keeps the
    // object from being built in the shape that trips it; it does not
    // change what GCC may decide. The battery's compile is the check.
    const StructureRequest structure = [&] {
      std::lock_guard<ReactorMutex> lock(mutex_);
      validates = structure_.validates();
      want_delta = repair_delta_wanted();
      return structure_;
    }();
    pipestream::document::v1::Document before;
    pipestream::document::v1::Document after;
    std::map<std::string, std::string> renamed;
    try {
      if (want_delta) {
        before = stream_fold_.document();
        apply_section_header_levels(levels, &before);
      }
      if (prepared.has_value()) {
        // The post leg ran the passes when the pages were recognized, and
        // the enrichment leg on their result.
        after = std::move(prepared->after);
        renamed = std::move(prepared->renamed);
        std::ranges::move(fold_enrichment_warnings, std::back_inserter(*extra_warnings));
      } else {
        PreparedFold fold = prepare_fold_locked();
        after = std::move(fold.after);
        renamed = std::move(fold.renamed);
        // These pages never met the enrichment leg: no repair event to
        // carry what it adds, or pages the CV pipeline did not finish.
        if (enrichment_configured()) *enrichment_left_out = true;
      }
      // The AcroForm widgets join the repaired body, the order ConvertSource
      // keeps; the delta below carries them as the form subtree. Only a
      // client that takes the repair event had them read
      // (form_widgets_deliverable).
      if (widgets.has_value()) {
        if (widgets->answered) {
          fold_pdf_form_widgets(widgets->pages, widgets->engine, &after);
        }
        *widgets_ran = true;
        std::ranges::move(widgets->warnings, std::back_inserter(*extra_warnings));
      }
      if (inspector_catalog.has_value()) {
        apply_pdf_catalog(*inspector_catalog, &after);
      } else if (catalog_answer.has_value()) {
        if (catalog_answer->answered) apply_pdf_catalog(catalog_answer->catalog, &after);
        take_catalog_warnings();
      }
    } catch (const std::exception& error) {
      if (validates) {
        // The document the rules were asked to check does not exist, and
        // an unchecked stream must not finish as a checked one.
        return grpc::Status(grpc::StatusCode::INTERNAL,
                            std::string(kStreamSurface) +
                                ": structure_validation could not run, the whole-document "
                                "passes failed on the streamed pages: " +
                                error.what());
      }
      extra_warnings->push_back(
          Warning(pipestream::document::v1::WARNING_CODE_REPAIR_EVENT_SKIPPED,
                  std::string("the streamed pages' repair event was skipped: ") + error.what()));
      return grpc::Status::OK;
    }
    if (validates) {
      // Outside the handlers that turn a lost repair event into a warning:
      // a finding, or a check that threw, is the stream's status.
      try {
        const grpc::Status structure_status =
            check_structure(after, structure, kStreamSurface, findings);
        if (!structure_status.ok()) return structure_status;
      } catch (...) {
        return status_from_exception(std::current_exception());
      }
    }
    if (!want_delta) return grpc::Status::OK;
    try {
      *delta = repair_delta(before, after, renamed,
                            fold_has_cv_ ? pipestream::parse::v1::COLLECTOR_GRPARSE_CV
                                         : pipestream::parse::v1::COLLECTOR_PDF,
                            &stream_fold_.preview_digests());
    } catch (const std::exception& error) {
      extra_warnings->push_back(
          Warning(pipestream::document::v1::WARNING_CODE_REPAIR_EVENT_SKIPPED,
                  std::string("the streamed pages' repair event was skipped: ") + error.what()));
    }
    return grpc::Status::OK;
  }

  // DocumentChunk.repair_delta: unset or true keeps the repair events.
  bool repair_delta_wanted() const { return repair_delta_.value_or(true); }

  // Folds one streamed page event into stream_fold_, unless nothing will
  // read the fold: the client opted out of the repair event and asked for
  // no structural check. Then the stream keeps no second copy of the pages
  // it sent, and settle_fold_locked finds the fold empty. A request that
  // validates keeps the fold whatever repair_delta says, because the fold
  // is the only whole document these pages ever form on the server.
  void fold_locked(const pipestream::parse::v1::PageData& page) {
    bool keep_fold = false;
    {
      std::lock_guard<ReactorMutex> lock(mutex_);
      keep_fold = repair_delta_wanted() || structure_.validates();
    }
    if (!keep_fold) return;
    stream_fold_.fold(page);
    count_folded_pages(1);
  }

  void count_folded_pages(size_t pages) const {
    if (folded_pages_ != nullptr) folded_pages_->fetch_add(pages, std::memory_order_relaxed);
  }

  // What slim_collector_documents drops from a collector Document whose
  // pages went out: everything the page events and repair event rebuild.
  static void slim(pipestream::document::v1::Document* document) {
    document->clear_texts();
    document->clear_tables();
    document->clear_pictures();
    document->clear_groups();
    document->clear_pages();
    document->mutable_body()->clear_children();
    document->mutable_furniture()->clear_children();
  }

  void record_stream_completion_locked() {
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

  void request_finish_locked(grpc::Status status) {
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

  void cancel_ticket_locked() {
    if (ticket_cancelled_ || !ticket_.valid()) return;
    ticket_cancelled_ = true;
    ticket_.cancel();
  }

  // Raster CV ignores OcrTuning.deadline, so a watcher cancels the ticket
  // when document_timeout (or the call deadline) passes, the same cut
  // unary CvCollector applies while it waits for pages.
  void start_cv_deadline_watch_locked() {
    if (inbound_deadline_ == kNoCollectorDeadline || cv_deadline_watch_.joinable()) return;
    const std::weak_ptr<CallbackGate> weak_gate = callback_gate_;
    const CollectorDeadline deadline = inbound_deadline_;
    cv_deadline_watch_ = std::jthread([weak_gate, deadline](std::stop_token stop) {
      while (!stop.stop_requested()) {
        if (std::chrono::system_clock::now() >= deadline) {
          with_reactor(weak_gate, [](DocumentStreamReactor& reactor) {
            std::lock_guard<ReactorMutex> lock(reactor.mutex_);
            if (reactor.cv_active_) reactor.cancel_ticket_locked();
          });
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
      }
    });
  }

  void stop_cv_deadline_watch() {
    if (!cv_deadline_watch_.joinable()) return;
    cv_deadline_watch_.request_stop();
    // The watcher can be the thread that drops the last pin and destroys
    // this reactor; joining ourselves would deadlock.
    if (cv_deadline_watch_.get_id() == std::this_thread::get_id()) {
      cv_deadline_watch_.detach();
      return;
    }
    cv_deadline_watch_.join();
  }

  void pump_locked() {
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

  grpc::CallbackServerContext* context_;
  PageScheduler& scheduler_;
  // The service's stream pool: the plan and every leg run there.
  CallExecutor& executor_;
  std::shared_ptr<StreamLockProbe> lock_probe_;
  // Every outbound call this stream's legs have open, cancelled at once
  // when the stream ends early. Legs hold it weakly through the gate.
  const std::shared_ptr<CancelRegistry> cancel_registry_ = std::make_shared<CancelRegistry>();
  // The server's stream count this call holds a slot of; null when it was
  // refused at the cap, and again once the slot has been returned.
  std::shared_ptr<std::atomic<size_t>> active_streams_;
  std::shared_ptr<CollectorEndpoints> endpoints_;
  // The server's repair pass, and the one this stream runs once its
  // structural options resolve (fixed before any collector starts).
  const std::optional<RepairOptions> server_repair_;
  std::optional<RepairOptions> repair_;
  // The structural validation and repairs, resolved from the chunks like
  // the recognition fields.
  std::optional<pipestream::parse::v1::StructureValidation> structure_validation_;
  StructureRequest structure_;
  // The call's candidate passwords, read once when the plan resolves.
  DocumentPasswords passwords_;
  const size_t maximum_buffered_pages_;
  std::shared_ptr<CallbackGate> callback_gate_;
  std::shared_ptr<InflightBytes> inflight_;
  std::shared_ptr<const CollectorDocumentTransferObserver> transfer_observer_;
  // What this stream's chunks charged to inflight_ and still owns: moved
  // onto the shared buffer when the legs take the bytes, else returned on
  // teardown.
  uint64_t charged_bytes_ = 0;
  // Protects the stream fold, assembly cursor, header_heights_,
  // page_scores_, completed_pages_, next_page_, and the fold flags.
  // Taken before mutex_ when both are needed.
  AssemblyMutex assembly_mutex_;
  // Protects events_, counters, and the finish flags gRPC callbacks need.
  // OnReadDone, OnWriteDone and OnCancel take only this lock.
  ReactorMutex mutex_;
  std::chrono::steady_clock::time_point stream_started_{std::chrono::steady_clock::now()};
  std::chrono::steady_clock::time_point cv_started_{};
  std::string_view doctype_ = "other";
  pipestream::parse::v1::DocumentChunk incoming_;
  std::string document_id_;
  fs::path filename_;
  std::string content_type_;
  std::string bytes_;
  // The payload size the first chunk declared (DocumentChunk.total_bytes),
  // already charged and reserved; unset when no chunk declared one.
  std::optional<uint64_t> total_bytes_;
  // The upload's digests, fed chunk by chunk as the payload lands: the
  // origin's FNV-1a, and the SHA-256 a PDF source addresses its backend
  // by, kept only for an upload that may be a PDF.
  ContentHash upload_hash_;
  std::optional<targets::Sha256> upload_sha256_;
  uint64_t document_bytes_hash_ = 0;
  // The origin mimetype and its evidence, resolved while the bytes were
  // still in hand.
  MimetypeResolution origin_mimetype_;
  PageScheduler::Ticket ticket_;
  std::map<int, std::shared_ptr<const OcrPage>> completed_pages_;
  std::deque<std::unique_ptr<Event>> events_;
  AssemblyCursor assembly_cursor_;
  // Level-less section headers streamed so far, clustered into depths for
  // the terminal event.
  std::vector<HeaderHeight> header_heights_;
  // Every page event this stream emitted page by page (CV pages and the
  // inspector's streamed fast path), folded the way a client folds them,
  // so the end of the stream can say what the whole-document passes
  // changed and check the structural rules on the result. Settled once its
  // repair event and its check are decided.
  PageFold stream_fold_;
  bool fold_has_cv_ = false;
  bool fold_settled_ = false;
  std::optional<bool> slim_collector_documents_;
  // DocumentChunk.repair_delta, resolved from the first chunk that sets it
  // and fixed before any page streams (the plan starts on the complete
  // chunk).
  std::optional<bool> repair_delta_;
  // The service's count of page events folded for repair events (or for
  // the structural check of a stream that opted out of them), shared
  // by every stream it serves (DocumentStreamingService::folded_page_events).
  std::shared_ptr<std::atomic<uint64_t>> folded_pages_;
  // Each streamed CV page's read quality, folded into the terminal event.
  std::vector<PageConfidence> page_scores_;
  // What the page assembly had to approximate rather than map, shipped with
  // the terminal event.
  std::vector<Warning> assembly_warnings_;
  // The AcroForm widget step of a PDF. The bytes are held from the CV
  // run's submission until its pages are recognized and the widget leg
  // takes them; the leg's answer waits here for settle_fold_locked. `ran`:
  // the step's result is on the stream (folded into the fast path's
  // Document or into the CV pages' repair event, or said as a typed
  // warning), so it is not named as left out.
  std::shared_ptr<const std::string> form_widget_bytes_;
  std::shared_ptr<const std::string> catalog_bytes_;
  bool catalog_fetch_started_ = false;
  bool inspector_waiting_ = false;
  std::optional<std::exception_ptr> deferred_cv_finish_;
  bool form_widgets_ran_ = false;
  std::optional<PdfFormWidgetAnswer> form_widgets_;
  // The enrichment leg. A document of this stream went out without it (a
  // collector Document or the streamed pages' fold that no event could
  // deliver its additions for): the complete event names the step. The
  // fold the CV pages' post leg prepared and enriched, and what the leg
  // said, wait here for settle_fold_locked.
  bool enrichment_left_out_ = false;
  std::optional<PreparedFold> prepared_fold_;
  std::vector<Warning> fold_enrichment_warnings_;
  // section_header_levels of the CV pages, computed once (levels_locked).
  std::optional<std::map<std::string, int32_t>> levels_;
  // What the routed CV pages take from the inspector's read (see
  // note_cv_route), held for the complete event.
  std::vector<Warning> route_warnings_;
  std::optional<pipestream::document::v1::DocumentMeta> inspector_source_meta_;
  std::optional<PdfCatalog> inspector_catalog_;
  std::optional<PdfCatalogAnswer> catalog_answer_;
  // What the CV pages held for the table and figure passes, and the tuning
  // they ran under: together they decide which pass the deployment runs
  // without is named on the complete event (model_pass_report.h).
  PassDemand pass_demand_;
  PageScheduler::OcrTuning cv_tuning_;
  grpc::Status finish_status_;
  std::vector<pipestream::parse::v1::Collector> requested_collectors_;
  // Recognition fields resolved from the first chunk that set each one;
  // empty means the chunk stream never set it.
  std::optional<bool> do_ocr_;
  std::optional<bool> force_ocr_;
  std::optional<double> render_scale_;
  std::optional<pipestream::parse::v1::UnlimitedOcrOptions> unlimited_ocr_;
  // ConvertDocumentOptions from the first chunk that set DocumentChunk.options.
  std::optional<pipestream::parse::v1::ConvertDocumentOptions> convert_options_;
  CollectorRules collector_rules_;
  HeadingOptions heading_;
  CollectorDeadline inbound_deadline_ = kNoCollectorDeadline;
  std::jthread cv_deadline_watch_;
  bool previews_ = false;
  google::protobuf::RepeatedPtrField<pipestream::parse::v1::CollectorFailure>
      collector_failures_;
  grpc::Status first_failure_status_ = grpc::Status::OK;
  int pending_parts_ = 0;
  int succeeded_parts_ = 0;
  int total_pages_ = 0;
  int next_page_ = 1;
  size_t buffered_pages_ = 0;
  bool pdf_ = false;
  bool complete_seen_ = false;
  bool write_in_flight_ = false;
  bool client_cancelled_ = false;
  bool ticket_cancelled_ = false;
  bool finish_requested_ = false;
  bool finish_started_ = false;
  // Last part landed; fold delta is computing off mutex_.
  bool finishing_ = false;
  bool plan_started_ = false;
  bool metrics_recorded_ = false;
  bool cv_active_ = false;
  bool cv_recorded_ = false;
};

// The surface StreamDocument's rejections name.
constexpr const char* kSourceStreamSurface = "StreamDocument";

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

// StreamDocument's reactor. Each source of the request is converted in turn
// the way ConvertSource converts it: parse_source (the fetch behind the
// remote fetch slots and the in-flight budget, plan, collector legs, merge
// and repair), then fill_conversion_outputs (exports, chunks, structure
// findings, confidence, offset table), on an executor worker; the reaction
// threads only write. The feed is:
//
//   status QUEUED                      once the call is admitted
//   status STARTED                     when a worker picks it up
//   per source, in request order:
//     status PROCESSING                source_index set
//     status EXPORTING                 the source parsed; its outputs render
//     final_document, source_outputs,  the merged Document, what the unary
//       source_result                  response carries beside it, success
//   or error, source_result            a failed source; the next one runs
//   status COMPLETED                   at least one source converted
//   or status FAILED                   none did
//
// and the call then finishes OK. A source's final_document and
// source_outputs are queued together or not at all: outputs that fail to
// render, or either message past the write limit, fail the source. A
// request refused before any work (no source, a target to deliver to,
// invalid options, no room in the budget or the executor) finishes with
// that status and no envelope; a client that goes away ends the call
// CANCELLED.
//
// The worker waits for each source's envelopes to be written before it
// parses the next, so at most one source's Document and outputs are held
// beyond the one being parsed, and a remote source's fetched copy stays
// charged until they are on the wire.
class SourceStreamReactor final
    : public grpc::ServerWriteReactor<pipestream::parse::v1::StreamDocumentResponse> {
 public:
  using Envelope = pipestream::parse::v1::StreamDocumentResponse;
  using Phase = pipestream::parse::v1::StreamStatus::Phase;

  // A call refused before any work: finished at once with `status`.
  explicit SourceStreamReactor(grpc::Status status) { Finish(std::move(status)); }

  SourceStreamReactor(grpc::CallbackServerContext* context,
                      const pipestream::parse::v1::StreamDocumentRequest* request,
                      PageScheduler& scheduler, std::shared_ptr<CollectorEndpoints> endpoints,
                      std::optional<RepairOptions> repair, SourceAdmission admission,
                      CallExecutor& executor)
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

  void OnWriteDone(bool ok) override {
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

  void OnDone() override {
    if (admission_.inflight != nullptr) admission_.inflight->release(charge_);
    delete this;
  }

 private:
  // The worker's whole share of the call; its last statement finishes it,
  // after which the reactor may already be gone.
  void run() {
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
          status = fill_conversion_outputs(convert.options(), final_document->final_document(),
                                           &parsed, outputs->mutable_exports(), outputs);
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
  void abandon(std::exception_ptr failure) {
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

  bool stopped() {
    if (context_->IsCancelled()) return true;
    std::lock_guard<std::mutex> lock(mutex_);
    return broken_;
  }

  // Waits until every queued envelope is written or the stream broke. A
  // cancelled call's write in flight still completes (with ok false), so
  // the wait always ends.
  void wait_drained(std::unique_lock<std::mutex>& lock) {
    drained_.wait(lock, [this] { return envelopes_.empty() && !write_in_flight_; });
  }

  void record_source_completion(const SourceParse& parsed, const grpc::Status& status,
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

  void queue_status_locked(Phase phase, std::optional<uint32_t> source_index) {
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
  void queue_locked(std::unique_ptr<Envelope> envelope) {
    if (broken_) return;
    if (request_->has_request_id()) envelope->set_request_id(request_->request_id());
    envelope->set_sequence_number(++sequence_);
    envelope->set_timestamp_ms(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
    envelopes_.push_back(std::move(envelope));
  }

  void pump_locked() {
    if (write_in_flight_ || envelopes_.empty() || broken_) return;
    write_in_flight_ = true;
    StartWrite(envelopes_.front().get());
  }

  grpc::CallbackServerContext* context_ = nullptr;
  const pipestream::parse::v1::StreamDocumentRequest* request_ = nullptr;
  PageScheduler* scheduler_ = nullptr;
  std::shared_ptr<CollectorEndpoints> endpoints_;
  std::optional<RepairOptions> repair_;
  SourceAdmission admission_;
  uint64_t charge_ = 0;

  std::mutex mutex_;
  std::condition_variable drained_;
  // Written front first; the front is the write in flight, if any.
  std::deque<std::unique_ptr<Envelope>> envelopes_;
  bool write_in_flight_ = false;
  // A write failed: the client is gone and nothing more is queued.
  bool broken_ = false;
  uint64_t sequence_ = 0;
  uint32_t processed_ = 0;
  uint32_t succeeded_ = 0;
  uint32_t partially_succeeded_ = 0;
  uint32_t failed_ = 0;
  // The worker's own: a source is being converted and its completion has
  // not been counted yet.
  bool source_open_ = false;
};

}  // namespace

DocumentStreamingService::DocumentStreamingService(PageScheduler& scheduler,
                                                   std::shared_ptr<CollectorEndpoints> endpoints,
                                                   std::optional<RepairOptions> repair,
                                                   std::shared_ptr<InflightBytes> inflight,
                                                   std::shared_ptr<const CollectorDocumentTransferObserver> transfer_observer,
                                                   StreamingLimits limits)
    : scheduler_(scheduler),
      endpoints_(std::move(endpoints)),
      repair_(std::move(repair)),
      inflight_(std::move(inflight)),
      transfer_observer_(std::move(transfer_observer)),
      max_active_streams_(std::max<size_t>(1, limits.max_active_streams)),
      executor_(limits.executor) {}

grpc::ServerWriteReactor<pipestream::parse::v1::StreamDocumentResponse>*
DocumentStreamingService::StreamDocument(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::StreamDocumentRequest* request) {
  // What can be refused without a worker is refused here, before any
  // envelope: the request as a whole, not one of its sources, is wrong.
  const auto& convert = request->request();
  if (convert.sources().empty()) {
    return new SourceStreamReactor(grpc::Status(
        grpc::StatusCode::INVALID_ARGUMENT, "StreamDocument needs at least one source"));
  }
  // The stream has no envelope to report a delivery in, so a target that
  // asks for one is turned down, typed, rather than accepted and skipped.
  if (targets::needs_delivery(convert.target())) {
    return new SourceStreamReactor(option_rejected(
        "target", pipestream::parse::v1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
        storage::target_kind(convert.target()),
        "StreamDocument does not deliver to a target; its documents return on the stream only"));
  }
  if (grpc::Status options = validate_options(convert.options(), kSourceStreamSurface);
      !options.ok()) {
    return new SourceStreamReactor(std::move(options));
  }
  return new SourceStreamReactor(context, request, scheduler_, endpoints_, repair_,
                                 SourceAdmission{inflight_, fetch_slots_}, executor_);
}

grpc::ServerBidiReactor<pipestream::parse::v1::DocumentChunk, pipestream::parse::v1::DocumentStreamEvent>*
DocumentStreamingService::StreamProcessDocument(grpc::CallbackServerContext* context) {
  return new DocumentStreamReactor(context, scheduler_, endpoints_, repair_, inflight_,
                                   transfer_observer_, folded_pages_, executor_, active_streams_,
                                   max_active_streams_, stream_lock_probe_);
}

}  // namespace grparse
