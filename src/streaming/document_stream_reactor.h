#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "grparse/call_executor.h"
#include "grparse/chart_derender.h"
#include "grparse/collector_cancel.h"
#include "grparse/collector_coordinator.h"
#include "grparse/confidence.h"
#include "grparse/content_sniff.h"
#include "grparse/document_assembly.h"
#include "grparse/document_collectors.h"
#include "grparse/document_passwords.h"
#include "grparse/document_repair.h"
#include "grparse/heading_hierarchy.h"
#include "grparse/pdf_catalog.h"
#include "grparse/pdf_form_widgets.h"
#include "grparse/stream_delta.h"
#include "grparse/document_parser_service.h"
#include "../model_pass_report.h"
#include "../parse_support.h"
#include "../structure_validation.h"
#include "../targets/sha256.h"
#include "../targets/target_step.h"
#include "stream_locks.h"

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

// The surface the structural option rejections name.
inline constexpr const char* kStreamSurface = "StreamProcessDocument";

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
inline std::function<pipestream::parse::v1::PageData*(int)> page_in(PageEvents* events) {
  return [events](int page_number) {
    auto& event = (*events)[page_number];
    if (event == nullptr) event = std::make_unique<Event>();
    return event->message.mutable_page();
  };
}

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

// StreamProcessDocument's reactor: one upload in chunks, its pages out as they
// are ready. The members are defined by responsibility in the
// document_stream_*.cpp files named beside their declarations.
class DocumentStreamReactor final
    : public grpc::ServerBidiReactor<pipestream::parse::v1::DocumentChunk,
                                     pipestream::parse::v1::DocumentStreamEvent> {
 public:
  DocumentStreamReactor(grpc::CallbackServerContext* context, PageScheduler& scheduler,
                        std::shared_ptr<CollectorEndpoints> endpoints,
                        std::optional<RepairOptions> repair,
                        std::shared_ptr<InflightBytes> inflight,
                        std::shared_ptr<const CollectorDocumentTransferObserver> transfer_observer,
                        std::shared_ptr<std::atomic<uint64_t>> folded_pages, CallExecutor& executor,
                        std::shared_ptr<std::atomic<size_t>> active_streams,
                        size_t max_active_streams, std::shared_ptr<StreamLockProbe> lock_probe);
  ~DocumentStreamReactor() override;

  void OnReadDone(bool ok) override;
  void OnWriteDone(bool ok) override;
  void OnCancel() override;
  void OnDone() override;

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

  // Admission and the stream's slot (document_stream_reactor.cpp).
  bool admit(std::shared_ptr<std::atomic<size_t>> active_streams, size_t max_active_streams);
  void return_slot();
  bool is_over();

  // The parts still pending, the event queue and the finish
  // (document_stream_reactor.cpp).
  void record_part_failure_locked(pipestream::parse::v1::Collector collector, grpc::Status status);
  void report_time_limit_locked(pipestream::parse::v1::Collector collector, const Warning& warning);
  void report_enrich_failures_locked(const std::vector<EnrichFailure>& failures);
  bool part_done_locked();
  void settle_part(std::unique_lock<ReactorMutex>& lock);
  void record_stream_completion_locked();
  void request_finish_locked(grpc::Status status);
  void cancel_ticket_locked();
  void pump_locked();

  // The upload (document_stream_upload.cpp).
  bool ready_to_parse();
  void accept_chunk_locked();
  bool resolve_total_bytes_locked();
  bool resolve_identity_locked();
  void resolve_options_locked();
  grpc::Status scalar_options_conflict_locked() const;
  pipestream::parse::v1::ConvertDocumentOptions effective_options_locked() const;

  // The plan (document_stream_plan.cpp).
  void start_processing();
  static void process_guarded(const std::weak_ptr<CallbackGate>& weak_gate);
  static void process(const std::weak_ptr<CallbackGate>& weak_gate);
  void launch(const StreamPlan& plan, const DocumentOrigin& origin);
  std::shared_ptr<const std::string> take_bytes_locked();
  StreamPlan resolve_plan();
  void count_parts_locked(const std::vector<pipestream::parse::v1::Collector>& plan_ids,
                          StreamPlan* plan);
  static DocumentOrigin read_origin(uint64_t hash, const MimetypeResolution& mimetype,
                                    const std::filesystem::path& filename);
  void stamp_origin(const DocumentOrigin& origin);

  // The collector legs (document_stream_legs.cpp).
  template <typename Body>
  void start_leg(pipestream::parse::v1::Collector id, Body body);
  static CollectorCancelled leg_cancelled(std::weak_ptr<CallbackGate> weak_gate);
  void spawn_pdf_router(std::shared_ptr<const std::string> bytes, bool pdf,
                        PageScheduler::OcrTuning tuning);
  void spawn_local_collector(pipestream::parse::v1::Collector id,
                             std::shared_ptr<const std::string> bytes);
  void spawn_remote_collector(pipestream::parse::v1::Collector id,
                              std::shared_ptr<const std::string> bytes);
  OutcomePrep outcome_prep();
  StructureRequest structure_snapshot();
  static PreparedOutcome prepare_outcome(const OutcomePrep& prep,
                                         const std::weak_ptr<CallbackGate>& weak_gate,
                                         CollectorOutcome* outcome);
  static void deliver(const std::weak_ptr<CallbackGate>& weak_gate,
                      pipestream::parse::v1::Collector id, CollectorOutcome outcome,
                      bool pages_streamed = false, uint64_t duration_ns = 0,
                      std::optional<PdfFormWidgetAnswer> form_widgets = std::nullopt);
  void on_collector_done(pipestream::parse::v1::Collector collector, CollectorOutcome outcome,
                         bool pages_streamed = false, uint64_t duration_ns = 0,
                         std::optional<PdfFormWidgetAnswer> form_widgets = std::nullopt,
                         PreparedOutcome prepared = {});
  static void slim(pipestream::document::v1::Document* document);

  // The pdf routing leg (document_stream_pdf_route.cpp).
  static void run_pdf_route(const std::weak_ptr<CallbackGate>& weak_gate, PdfLeg leg);
  bool on_streamed_page(PdfPageSlice slice);
  void note_streamed_prefix(int first_left);
  void note_preview_failures(std::vector<Warning> warnings);
  void note_cv_route(const PdfParseResult& parsed, const PdfRouteDecision& route, bool forced);
  void drop_links_of_streamed_pages_locked(PdfCatalog* catalog) const;
  void take_early_catalog(PdfCatalog catalog);
  void note_pages_ahead_of_locked(const PdfCatalog& catalog);
  void hold_for_inspector();
  void release_inspector_hold(const CollectorOutcome& outcome, bool ocr_requested);
  void note_pdf_fallback(const CollectorOutcome& outcome);

  // The CV leg and the PDF catalog its pages wait for
  // (document_stream_cv.cpp).
  void submit_cv(std::shared_ptr<const std::string> bytes, bool pdf,
                 PageScheduler::OcrTuning tuning);
  void record_collector_done_cv_locked(const grpc::Status& status);
  void start_cv_deadline_watch_locked();
  void stop_cv_deadline_watch();
  void on_document(int total_pages);
  PageScheduler::DeliveryResult on_page(int page_number, std::shared_ptr<const OcrPage> page);
  void drain_ready_cv_pages();
  void on_scheduler_finish(std::exception_ptr failure);
  void settle_cv(grpc::Status status);
  void start_backend_catalog_fetch();
  void on_catalog_done(PdfCatalogAnswer answer);
  std::vector<const PdfCatalog*> catalogs_locked() const;
  bool catalog_awaited_locked() const;

  // The steps on the recognized pages (document_stream_post.cpp).
  bool form_widgets_deliverable(bool collector_document) const;
  bool enrichment_deliverable(bool collector_document) const;
  bool post_steps_deliverable(bool collector_document) const;
  bool enrichment_configured() const;
  const std::map<std::string, int32_t>& levels_locked();
  PreparedFold prepare_fold_locked();
  void start_cv_post_leg();
  static void say_enrichment_not_run(const pipestream::document::v1::Document& document,
                                     const ChartDerenderOptions& options, grpc::StatusCode code,
                                     const std::string& why, CvPostAnswer* answer);
  CvPostAnswer unrun_cv_post(bool widgets, const std::shared_ptr<PreparedFold>& fold,
                             grpc::StatusCode code, const std::string& why) const;
  void keep_cv_post_locked(CvPostAnswer answer);
  void on_cv_post_done(CvPostAnswer answer);
  void take_form_widget_warnings_locked(std::vector<Warning> warnings);
  void take_enrichment_warnings_locked(std::vector<Warning> warnings);

  // The end of the stream (document_stream_finish.cpp).
  void finish_last_part();
  void name_omitted_steps_locked(pipestream::parse::v1::DocumentComplete* complete) const;
  grpc::Status settle_fold_assembly(
      const std::map<std::string, int32_t>& levels,
      google::protobuf::RepeatedPtrField<pipestream::parse::v1::StructureFinding>* findings,
      std::optional<pipestream::parse::v1::DocumentRepairDelta>* delta,
      std::vector<Warning>* extra_warnings, std::optional<PreparedFold> prepared,
      std::optional<PdfFormWidgetAnswer> widgets, std::vector<Warning> fold_enrichment_warnings,
      bool* enrichment_left_out, bool* widgets_ran);
  void fold_locked(const pipestream::parse::v1::PageData& page);
  void count_folded_pages(size_t pages) const;

  void at_step(StreamStep step) const {
    if (lock_probe_ != nullptr && lock_probe_->on_step) lock_probe_->on_step(step);
  }

  // DocumentChunk.repair_delta: unset or true keeps the repair events.
  bool repair_delta_wanted() const { return repair_delta_.value_or(true); }

  // When the call has to be over. This and the passwords are all its context
  // has to say, and they are read as the stream starts: gRPC destroys the
  // context with the end of the call, and a worker may still run then.
  const std::chrono::system_clock::time_point call_deadline_;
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
  // The call's candidate passwords, and whether they could be read.
  DocumentPasswords passwords_;
  grpc::Status passwords_read_;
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
  std::filesystem::path filename_;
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
  // takes them; the leg's answer waits here for settle_fold_assembly. `ran`:
  // the step's result is on the stream (folded into the fast path's
  // Document or into the CV pages' repair event, or said as a typed
  // warning), so it is not named as left out.
  std::shared_ptr<const std::string> form_widget_bytes_;
  std::shared_ptr<const std::string> catalog_bytes_;
  bool catalog_fetch_started_ = false;
  bool inspector_waiting_ = false;
  // Every page was read, and the end of the CV part waits for the catalog.
  bool cv_end_waits_ = false;
  bool form_widgets_ran_ = false;
  std::optional<PdfFormWidgetAnswer> form_widgets_;
  // The enrichment leg. A document of this stream went out without it (a
  // collector Document or the streamed pages' fold that no event could
  // deliver its additions for): the complete event names the step. The
  // fold the CV pages' post leg prepared and enriched, and what the leg
  // said, wait here for settle_fold_assembly.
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
  // What the file says of its pages when recognition runs beside the inspector:
  // what the inspector said of them before it went on to read.
  std::optional<PdfCatalog> early_catalog_;
  // Whether one of the three came with something new about a page that had
  // gone out already. That is the repair event's to carry.
  bool pages_miss_catalog_ = false;
  // The first page that recognition reads. Those before it the inspector
  // streamed, or the request left them out.
  int first_recognized_page_ = 1;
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

}  // namespace grparse::streaming
