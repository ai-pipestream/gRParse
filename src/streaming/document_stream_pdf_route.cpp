// The pdf routing leg, and the notes it leaves on the stream.

#include "document_stream_reactor.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "grparse/collector_cancel.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_collectors.h"
#include "grparse/document_merge.h"
#include "grparse/page_layer_route.h"
#include "grparse/page_previews.h"
#include "grparse/page_projection.h"
#include "grparse/pdf_catalog.h"
#include "grparse/pdf_form_widgets.h"
#include "grparse/prometheus_metrics.h"
#include "stream_support.h"

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

void DocumentStreamReactor::run_pdf_route(const std::weak_ptr<CallbackGate>& weak_gate,
                                          PdfLeg leg) {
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
  // A request that has every page recognized settles the route itself, and
  // an info event that already forces recognition on every page settles it
  // before the inspector has read one: the CV run starts right there, beside
  // the inspector's drain, instead of after its trailer. Its tuning is the
  // one the trailer would have produced (kForce and kOff ignore the OCR page
  // set the trailer could still widen).
  bool submitted_early = false;
  const auto submit_early = [&weak_gate, &leg, &submitted_early] {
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
  const bool ocr_requested = leg.tuning.mode == PageScheduler::OcrTuning::Mode::kForce;
  PdfPageSink page_sink;
  if (ocr_requested) {
    submit_early();
  } else {
    page_sink = stream_page;
  }
  const auto info_sink = [&](const PdfClassification& info, PdfCatalog catalog) {
    if (!ocr_requested && !pdf_info_forces_ocr(info)) return;
    with_reactor(weak_gate, [&catalog](DocumentStreamReactor& reactor) {
      reactor.take_early_catalog(std::move(catalog));
    });
    if (!ocr_requested) submit_early();
  };
  const auto pdf_started = std::chrono::steady_clock::now();
  PdfParseResult parsed = collect_pdf(
      leg.endpoints == nullptr
          ? nullptr
          : leg.endpoints->channel(pipestream::parse::v1::COLLECTOR_PDF),
      *leg.bytes, leg.deadline, leg.tuning.page_range, leg_cancelled(weak_gate),
      std::move(page_sink), info_sink);
  const auto pdf_elapsed_ns = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - pdf_started)
          .count());
  const PdfRouteDecision route =
      route_pdf_for_request(parsed.classification, {.forces_ocr = ocr_requested});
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
      reactor.release_inspector_hold(parsed.outcome, route.ocr_requested);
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

// One page of the inspector's fast path, the moment its slice is final.
// It takes the next page number, continues the stream's text offsets,
// and advances the ref cursor past its items, so a CV run that takes over
// after it neither reuses a ref nor restarts the offsets. False once the
// call is gone or finishing, which stops the run.
bool DocumentStreamReactor::on_streamed_page(PdfPageSlice slice) {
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

// Pages before first_left came from the inspector's text layer as they
// arrived; the rest go to recognition. The complete event says so, since
// one document now carries both readings.
void DocumentStreamReactor::note_streamed_prefix(int first_left) {
  std::lock_guard<ReactorMutex> lock(mutex_);
  first_recognized_page_ = first_left;
  assembly_warnings_.push_back(
      "pages 1-" + std::to_string(first_left - 1) +
      " streamed from the pdf inspector's text layer as they were read; pages " +
      std::to_string(first_left) + " onward went through the CV path");
}

// Page images a streamed run asked for and did not get, when recognition
// takes the rest of the document and the run's own outcome is never
// delivered.
void DocumentStreamReactor::note_preview_failures(std::vector<Warning> warnings) {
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
void DocumentStreamReactor::note_cv_route(const PdfParseResult& parsed,
                                          const PdfRouteDecision& route, bool forced) {
  std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
  std::lock_guard<ReactorMutex> lock(mutex_);
  PdfCatalog catalog = catalog_from_inspector_document(parsed.outcome.document, parsed.links);
  drop_links_of_streamed_pages_locked(&catalog);
  note_pages_ahead_of_locked(catalog);
  inspector_catalog_ = std::move(catalog);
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

// The pages the inspector streamed came with its links on their words. A
// catalog that is put on the whole document at the end has none for them.
void DocumentStreamReactor::drop_links_of_streamed_pages_locked(PdfCatalog* catalog) const {
  std::erase_if(catalog->hyperlinks, [this](const PdfHyperlinkRegion& link) {
    return link.page_no < first_recognized_page_;
  });
}

// What the file says of its pages, for those recognized while the inspector
// still reads.
void DocumentStreamReactor::take_early_catalog(PdfCatalog catalog) {
  std::lock_guard<AssemblyMutex> assembly(assembly_mutex_);
  std::lock_guard<ReactorMutex> lock(mutex_);
  note_pages_ahead_of_locked(catalog);
  early_catalog_ = std::move(catalog);
}

// Called with each catalog as it comes, before it is kept, and with
// assembly_mutex_ held. The pages recognized so far went out with what was
// known until now, which is the early catalog or nothing.
void DocumentStreamReactor::note_pages_ahead_of_locked(const PdfCatalog& catalog) {
  const PdfCatalog nothing;
  if (adds_to_pages(catalog, early_catalog_.has_value() ? *early_catalog_ : nothing,
                    first_recognized_page_, next_page_ - 1)) {
    pages_miss_catalog_ = true;
  }
}

// The CV run started while the inspector still streams: the terminal event
// waits for the inspector as one more part, so a failure it ends with still
// rides the complete event.
void DocumentStreamReactor::hold_for_inspector() {
  std::lock_guard<ReactorMutex> lock(mutex_);
  inspector_waiting_ = true;
  ++pending_parts_;
}

// An inspector that fails is a failure entry on the complete event, and
// a typed warning there too (WARNING_CODE_COLLECTOR_FALLBACK, as on the
// unary Document): the pages were read without the inspector's result,
// and a client learns how a document was read from its warnings. It is not
// the failure of a part: the CV run owns the result, so when that fails as
// well its status is the stream's, whichever of the two came first.
void DocumentStreamReactor::release_inspector_hold(const CollectorOutcome& outcome,
                                                   bool ocr_requested) {
  {
    std::lock_guard<ReactorMutex> lock(mutex_);
    inspector_waiting_ = false;
    if (!outcome.success) {
      const std::string already_reading =
          std::string("the CV path was already reading the document on the ") +
          (ocr_requested ? "request's demand that every page be recognized"
                         : "inspector's OCR recommendation");
      report_collector_failure(pipestream::parse::v1::COLLECTOR_PDF, outcome.code,
                               outcome.error + "; " + already_reading,
                               collector_failures_.Add());
      route_warnings_.push_back(
          Warning(pipestream::document::v1::WARNING_CODE_COLLECTOR_FALLBACK,
                  "pdf collector failed (" + outcome.error + "); " + already_reading));
    } else {
      catalog_bytes_.reset();
    }
  }
  if (!outcome.success) start_backend_catalog_fetch();
  std::unique_lock<ReactorMutex> lock(mutex_);
  settle_part(lock);
}

void DocumentStreamReactor::note_pdf_fallback(const CollectorOutcome& outcome) {
  std::lock_guard<ReactorMutex> lock(mutex_);
  record_part_failure_locked(
      pipestream::parse::v1::COLLECTOR_PDF,
      grpc::Status(outcome.code, outcome.error + "; fell back to the in-process CV path"));
  route_warnings_.push_back(pdf_fallback_warning(outcome.error));
}

}  // namespace grparse::streaming
