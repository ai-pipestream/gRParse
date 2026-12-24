// The end of the stream: the fold of the streamed pages, their repair event
// and the complete event.

#include "document_stream_reactor.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "grparse/collector_coordinator.h"
#include "grparse/confidence.h"
#include "grparse/pdf_catalog.h"
#include "grparse/pdf_form_widgets.h"
#include "grparse/stream_delta.h"
#include "../parse_support.h"
#include "../structure_validation.h"

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

// Fold delta and the complete event, computed on the calling non-gRPC
// thread. Every part is done, so no on_page or on_collector_done races
// the computation; OnCancel during it sets client_cancelled_ and the
// commit drops the events.
void DocumentStreamReactor::finish_last_part() {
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
// neither the PDF collector nor the CV pipeline. What a PDF's catalog says
// of its pages (links, labels) is named the same way when it says something
// of a page that went out ahead of it. Each is named only when
// ConvertSource with default options would have run it for this document on
// this deployment, so the complete event never lets a stream pass for the
// unary result where it is not. A step that ran and failed is not named:
// its warning on the complete event says what it could not add.
void DocumentStreamReactor::name_omitted_steps_locked(
    pipestream::parse::v1::DocumentComplete* complete) const {
  if (pdf_ && pdf_form_widget_backend_configured() && !form_widgets_ran_) {
    complete->add_omitted_steps(pipestream::parse::v1::STREAM_OMITTED_STEP_FORM_FIELDS);
  }
  if (enrichment_configured() && enrichment_left_out_) {
    complete->add_omitted_steps(pipestream::parse::v1::STREAM_OMITTED_STEP_ENRICHMENT);
  }
  // A backend that did not answer leaves a catalog that says nothing.
  const PdfCatalog* const catalog = inspector_catalog_.has_value() ? &*inspector_catalog_
                                    : catalog_answer_.has_value()  ? &catalog_answer_->catalog
                                                                   : nullptr;
  if (catalog != nullptr && describes_any_of(*catalog, pages_before_catalog_) &&
      !repair_delta_wanted()) {
    complete->add_omitted_steps(pipestream::parse::v1::STREAM_OMITTED_STEP_PDF_CATALOG);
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
grpc::Status DocumentStreamReactor::settle_fold_assembly(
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

// Folds one streamed page event into stream_fold_, unless nothing will
// read the fold: the client opted out of the repair event and asked for
// no structural check. Then the stream keeps no second copy of the pages
// it sent, and settle_fold_assembly finds the fold empty. A request that
// validates keeps the fold whatever repair_delta says, because the fold
// is the only whole document these pages ever form on the server.
void DocumentStreamReactor::fold_locked(const pipestream::parse::v1::PageData& page) {
  bool keep_fold = false;
  {
    std::lock_guard<ReactorMutex> lock(mutex_);
    keep_fold = repair_delta_wanted() || structure_.validates();
  }
  if (!keep_fold) return;
  stream_fold_.fold(page);
  count_folded_pages(1);
}

void DocumentStreamReactor::count_folded_pages(size_t pages) const {
  if (folded_pages_ != nullptr) folded_pages_->fetch_add(pages, std::memory_order_relaxed);
}

}  // namespace grparse::streaming
