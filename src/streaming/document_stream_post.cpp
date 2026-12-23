// The steps that run on the recognized pages before the stream ends:
// enrichment and the AcroForm widgets.

#include "document_stream_reactor.h"

#include <algorithm>
#include <chrono>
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

#include "grparse/chart_derender.h"
#include "grparse/document_assembly.h"
#include "grparse/document_merge.h"
#include "grparse/document_repair.h"
#include "grparse/heading_hierarchy.h"
#include "grparse/pdf_form_widgets.h"
#include "grparse/stream_delta.h"

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

// Whether this stream has an event that can carry a PDF's AcroForm
// widgets, which is what decides whether it asks a PDF backend for them.
// The repair event carries them for any pages; without it only a whole
// collector Document does, and a slimmed one leaves its items to the
// repair event. A stream with neither names the step as left out
// (name_omitted_steps_locked) instead of reading widgets for nobody.
bool DocumentStreamReactor::form_widgets_deliverable(bool collector_document) const {
  return pdf_form_widget_backend_configured() && post_steps_deliverable(collector_document);
}

// The same question for what the enrichment leg adds (a chart's table on
// its picture), with the same answer: the repair event, or a whole
// collector Document.
bool DocumentStreamReactor::enrichment_deliverable(bool collector_document) const {
  return enrichment_configured() && post_steps_deliverable(collector_document);
}

bool DocumentStreamReactor::post_steps_deliverable(bool collector_document) const {
  if (repair_delta_wanted()) return true;
  return collector_document && !slim_collector_documents_.value_or(false);
}

// The enrichment leg exists on this deployment and has a job to run
// under default options: the condition ConvertSource runs it on.
bool DocumentStreamReactor::enrichment_configured() const {
  return endpoints_ != nullptr && endpoints_->has_derender() &&
         endpoints_->derender().any_job();
}

// The heading levels the terminal event ships, clustered once from every
// CV page's header heights. The post leg needs them as soon as the pages
// are recognized, the complete event when the last part lands.
const std::map<std::string, int32_t>& DocumentStreamReactor::levels_locked() {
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
DocumentStreamReactor::PreparedFold DocumentStreamReactor::prepare_fold_locked() {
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
// settle_fold_assembly, which folds it in and computes the repair event.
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
void DocumentStreamReactor::start_cv_post_leg() {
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
          // settle_fold_assembly runs the same passes when the last part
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
void DocumentStreamReactor::say_enrichment_not_run(
    const pipestream::document::v1::Document& document, const ChartDerenderOptions& options,
    grpc::StatusCode code, const std::string& why, CvPostAnswer* answer) {
  answer->enrichment_warnings.emplace_back("document enrich: not run: " + why);
  if (const auto items = enrichable_items(document, options); !items.empty()) {
    answer->enrich_failures.push_back(
        enrich_not_run(code, items.size(), "the leg was not run: " + why));
  }
}

// The answer of a post leg that could not run: each step it was asked for
// is stated as failed, and the prepared fold comes back as it went.
DocumentStreamReactor::CvPostAnswer DocumentStreamReactor::unrun_cv_post(
    bool widgets, const std::shared_ptr<PreparedFold>& fold, grpc::StatusCode code,
    const std::string& why) const {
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

void DocumentStreamReactor::keep_cv_post_locked(CvPostAnswer answer) {
  prepared_fold_ = std::move(answer.fold);
  fold_enrichment_warnings_ = std::move(answer.enrichment_warnings);
  report_enrich_failures_locked(answer.enrich_failures);
  form_widgets_ = std::move(answer.form_widgets);
}

void DocumentStreamReactor::on_cv_post_done(CvPostAnswer answer) {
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

// The widget step's warnings join the complete event's, as they join the
// CV collector's on the unary Document, and one the CV leg already said
// in the same words is not said twice.
void DocumentStreamReactor::take_form_widget_warnings_locked(std::vector<Warning> warnings) {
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
void DocumentStreamReactor::take_enrichment_warnings_locked(std::vector<Warning> warnings) {
  std::ranges::move(warnings, std::back_inserter(assembly_warnings_));
}

}  // namespace grparse::streaming
