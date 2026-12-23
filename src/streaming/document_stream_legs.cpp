// The collector legs: how each is queued, and what a finished one delivers.

#include "document_stream_reactor.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "grparse/chart_derender.h"
#include "grparse/collector_cancel.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_merge.h"
#include "grparse/document_repair.h"
#include "grparse/image_ref.h"
#include "grparse/page_projection.h"
#include "grparse/pdf_form_widgets.h"
#include "grparse/prometheus_metrics.h"
#include "grparse/stream_delta.h"
#include "grparse/table_cell_offsets.h"
#include "grparse/track_validation.h"
#include "../parse_support.h"
#include "../structure_validation.h"

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

// Queues one leg on the stream pool. A throw inside the leg (an
// allocation, a thread the leg itself could not start) becomes the leg's
// failure through the same gate path as any failed outcome, never
// std::terminate. A leg the full queue refuses fails that collector on the
// spot with RESOURCE_EXHAUSTED (a capacity failure on the complete event),
// and the parse degrades as it does for any failed leg. Called with the
// gate held, so the reactor is alive.
template <typename Body>
void DocumentStreamReactor::start_leg(pipestream::parse::v1::Collector id, Body body) {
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
CollectorCancelled DocumentStreamReactor::leg_cancelled(std::weak_ptr<CallbackGate> weak_gate) {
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
void DocumentStreamReactor::spawn_pdf_router(std::shared_ptr<const std::string> bytes, bool pdf,
                                             PageScheduler::OcrTuning tuning) {
  PdfLeg leg{endpoints_, std::move(bytes), pdf, inbound_deadline_, std::move(tuning),
             previews_, pdf && form_widgets_deliverable(true)};
  start_leg(pipestream::parse::v1::COLLECTOR_PDF,
            [leg = std::move(leg)](const std::weak_ptr<CallbackGate>& weak_gate) mutable {
              run_pdf_route(weak_gate, std::move(leg));
            });
}

// An in-process collector runs on a stream worker for the same reason a
// remote one does: the fold is straight-line work on the request bytes,
// not a gRPC reaction, and the gate keeps its completion safe against
// reactor teardown.
void DocumentStreamReactor::spawn_local_collector(pipestream::parse::v1::Collector id,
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

// A remote collector runs on a stream worker: it is a blocking client
// stream, not a gRPC reaction. The gate keeps its completion safe against
// reactor teardown exactly like the scheduler callbacks. A client cancel
// abandons the result and cancels the leg's own call (pushed through the
// stream's cancel registry, and a torn-down reactor reads as gone); the
// leg's deadline, the sooner of this call's own and the collector's cap,
// still bounds it. ConvertDocumentOptions.ebcdic_layout,
// lol_html_options, and render_scale fill CollectorRules, which
// run_remote_collector already forwards.
void DocumentStreamReactor::spawn_remote_collector(pipestream::parse::v1::Collector id,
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

OutcomePrep DocumentStreamReactor::outcome_prep() {
  std::lock_guard<ReactorMutex> lock(mutex_);
  OutcomePrep prep;
  prep.repair = repair_;
  if (enrichment_deliverable(true)) prep.enrich = endpoints_;
  prep.deadline = inbound_deadline_;
  return prep;
}

StructureRequest DocumentStreamReactor::structure_snapshot() {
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
PreparedOutcome DocumentStreamReactor::prepare_outcome(const OutcomePrep& prep,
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

void DocumentStreamReactor::deliver(const std::weak_ptr<CallbackGate>& weak_gate,
                                    pipestream::parse::v1::Collector id, CollectorOutcome outcome,
                                    bool pages_streamed, uint64_t duration_ns,
                                    std::optional<PdfFormWidgetAnswer> form_widgets) {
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

// `pages_streamed`: the collector's pages already went out one by one
// (the inspector's streamed fast path), so only the whole Document
// follows here.
//
// `form_widgets`: what a PDF backend answered for the document's AcroForm
// widgets, when this is the inspector's fast-path Document and the leg
// asked (run_pdf_route).
void DocumentStreamReactor::on_collector_done(pipestream::parse::v1::Collector collector,
                                              CollectorOutcome outcome, bool pages_streamed,
                                              uint64_t duration_ns,
                                              std::optional<PdfFormWidgetAnswer> form_widgets,
                                              PreparedOutcome prepared) {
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

// What slim_collector_documents drops from a collector Document whose
// pages went out: everything the page events and repair event rebuild.
void DocumentStreamReactor::slim(pipestream::document::v1::Document* document) {
  document->clear_texts();
  document->clear_tables();
  document->clear_pictures();
  document->clear_groups();
  document->clear_pages();
  document->mutable_body()->clear_children();
  document->mutable_furniture()->clear_children();
}

}  // namespace grparse::streaming
