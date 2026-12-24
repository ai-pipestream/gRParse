// Which collectors one unary parse runs, and what each leg does: the pdf
// routing leg, the CV collector, an in-process fold or a dialed service.

#include "collector_plan.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_field.h>
#include <grpcpp/grpcpp.h>

#include "grparse/content_sniff.h"
#include "grparse/document_collectors.h"
#include "grparse/page_layer_route.h"
#include "grparse/page_previews.h"
#include "grparse/pdf_catalog.h"
#include "grparse/prometheus_metrics.h"
#include "../parse_support.h"

namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

std::vector<pipestream::parse::v1::Collector> requested_collectors(
    const google::protobuf::RepeatedField<int>& raw) {
  std::vector<pipestream::parse::v1::Collector> collectors;
  collectors.reserve(raw.size());
  for (const int value : raw) {
    collectors.push_back(static_cast<pipestream::parse::v1::Collector>(value));
  }
  return collectors;
}

// The CV path reads pixels and the text layer, never the file's own
// dictionaries; what the inspector read from them (title, authors, dates,
// the catalog /Lang, outline, attachments, anchors, page labels, links)
// is the same file's account, so the CV document takes it unless it
// already has its own.
void lend_source_meta(const PdfParseResult& inspector, CollectorOutcome* cv) {
  if (!cv->success) return;
  lend_pdf_catalog(inspector.outcome.document, inspector.links, &cv->document);
}

// The inspector's own extraction as the leg's result: the fast path, or
// pipeline NATIVE taking it whatever the classification said.
CollectorOutcome take_inspector_extraction(const ParseInputs& inputs,
                                           const PdfParseResult& parsed,
                                           const PdfRouteDecision& route) {
  PdfParseResult fast = parsed;
  if (inputs.previews) {
    // The request asked for page images: the ones that could not be rendered
    // ride the leg's warnings, so their absence is not the only sign.
    for (Warning& missing : attach_page_previews(
             inputs.bytes, &fast.outcome.document, inputs.tuning.page_range,
             [&inputs] {
               return inputs.call.cancelled() ||
                      std::chrono::system_clock::now() >= inputs.inbound_deadline;
             },
             inputs.inbound_deadline, inputs.tuning.passwords)) {
      fast.outcome.warnings.push_back(std::move(missing));
    }
  }
  if (!route.fast_path) {
    // NATIVE asked for the text layer as it is; say what the models would
    // have been run for, so a caller can tell a thin result from a thin
    // document.
    fast.outcome.warnings.push_back(Warning(
        pipestream::document::v1::WARNING_CODE_TEXT_LAYER_TAKEN_AS_IS,
        "pipeline NATIVE took the pdf collector's extraction although the inspector "
        "classified the document as " +
        std::string(pdf_class_name(parsed.classification.pdf_class)) +
        (parsed.classification.encoding_issues ? " with encoding issues in the text layer"
                                               : "") +
        (parsed.classification.empty_body ? " and its extraction carried no body text" : "") +
        (parsed.classification.ocr_recommended ? " and recommended OCR for it" : "") +
        "; no layout, OCR, or table-structure model ran"));
  }
  return fast.outcome;
}

// Whether the enrichment the request asked for needs layout items the inspector's own
// Document does not carry: formula enrichment with no formula item in it, or code
// enrichment with no code item. The inspector labels neither today, so such a request
// goes through layout; an extraction that already has them keeps the fast path.
bool enrichment_needs_layout(const ParseInputs& inputs,
                             const pipestream::document::v1::Document& extraction) {
  using pipestream::document::v1::BaseTextItem;
  const bool has_formula = std::ranges::any_of(
      extraction.texts(), [](const BaseTextItem& item) { return item.has_formula(); });
  const bool has_code = std::ranges::any_of(
      extraction.texts(), [](const BaseTextItem& item) { return item.has_code(); });
  return (inputs.do_formula_enrichment && !has_formula) || (inputs.do_code_enrichment && !has_code);
}

// The pdf routing leg: the inspector's classification decides between the
// collector's own fast-path Document and a CV run restricted to the pages it
// named as needing OCR. A failed classification degrades to the unrouted CV
// path, never to a failed parse.
CollectorOutcome route_pdf_leg(const ParseInputs& inputs, const CvCollector& run_cv) {
  // Same pre-dial cancellation check as the plain collector legs: a call
  // that died after the dequeue check must not dial the inspector either.
  if (inputs.call.cancelled()) return cancelled_outcome();
  const PdfParseResult parsed =
      collect_pdf(inputs.endpoints->channel(pipestream::parse::v1::COLLECTOR_PDF),
                  *inputs.bytes, inputs.inbound_deadline, inputs.tuning.page_range,
                  [call = inputs.call] { return call.cancelled(); });
  const PdfRouteDecision route = route_pdf_for_request(
      parsed.classification,
      {.needs_layout_items = enrichment_needs_layout(inputs, parsed.outcome.document),
       .forces_ocr = inputs.tuning.mode == PageScheduler::OcrTuning::Mode::kForce});
  if (parsed.outcome.success && (route.fast_path || inputs.native_pipeline)) {
    CollectorOutcome extracted = take_inspector_extraction(inputs, parsed, route);
    if (extracted.success && inputs.inspector_supplied_catalog) {
      inputs.inspector_supplied_catalog->store(true);
    }
    return extracted;
  }
  if (!parsed.outcome.success && inputs.native_pipeline) {
    // Degrading to the CV path would run the models NATIVE excludes.
    CollectorOutcome outcome;
    outcome.code = grpc::StatusCode::FAILED_PRECONDITION;
    outcome.error = "pipeline NATIVE needs the pdf collector's extraction and it failed: " +
                    parsed.outcome.error;
    return outcome;
  }
  if (!parsed.outcome.success) {
    // Degrade, don't sink: an unreachable inspector leaves the parse on
    // exactly the path it would have taken without the collector.
    const auto cv_started = std::chrono::steady_clock::now();
    CollectorOutcome outcome = run_cv(inputs.tuning);
    const auto cv_elapsed_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - cv_started)
            .count());
    record_collector_call(pipestream::parse::v1::COLLECTOR_GRPARSE_CV,
                          collector_call_status_for(outcome.success, outcome.code),
                          cv_elapsed_ns, 0);
    outcome.warnings.push_back(pdf_fallback_warning(parsed.outcome.error));
    return outcome;
  }
  PageScheduler::OcrTuning routed_tuning = inputs.tuning;
  apply_route_pages(route, &routed_tuning);
  const bool forced =
      route.force_ocr && routed_tuning.mode == PageScheduler::OcrTuning::Mode::kSelective;
  if (forced) routed_tuning.mode = PageScheduler::OcrTuning::Mode::kForce;
  const auto cv_started = std::chrono::steady_clock::now();
  CollectorOutcome outcome = run_cv(routed_tuning);
  const auto cv_elapsed_ns = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - cv_started)
          .count());
  record_collector_call(pipestream::parse::v1::COLLECTOR_GRPARSE_CV,
                        collector_call_status_for(outcome.success, outcome.code),
                        cv_elapsed_ns, 0);
  lend_source_meta(parsed, &outcome);
  if (inputs.inspector_supplied_catalog) inputs.inspector_supplied_catalog->store(true);
  outcome.warnings.push_back(cv_route_warning(parsed.classification, route, forced));
  return outcome;
}

}  // namespace

RoutedPlan route_plan(const google::protobuf::RepeatedField<int>& requested, bool pdf,
                      const ParseInputs& inputs) {
  const auto selected = requested_collectors(requested);
  auto routed = route_document(inputs.filename.string(), std::string(), *inputs.bytes);
  const bool inspector =
      inputs.endpoints != nullptr && inputs.endpoints->has(pipestream::parse::v1::COLLECTOR_PDF);
  if (selected.empty() && pdf && routed == pipestream::parse::v1::COLLECTOR_GRPARSE_CV &&
      inspector) {
    routed = pipestream::parse::v1::COLLECTOR_PDF;
  }
  RoutedPlan plan;
  plan.ids = resolve_collectors(selected, routed);
  // A routed office default fans out to calamine for workbooks when its
  // endpoint is configured. An explicit selection stays verbatim. Word
  // processing and presentation formats have libreoffice alone, so its
  // failure is the parse's failure (all_failed_status), never an empty body.
  if (selected.empty() && inputs.endpoints != nullptr) {
    plan.office_fanout = true;
    append_office_fanout(&plan.ids, inputs.filename.string(), inputs.content_type,
                         inputs.endpoints->has(pipestream::parse::v1::COLLECTOR_CALAMINE),
                         encrypted_office_document(*inputs.bytes).has_value());
  }
  // Classification routing applies when the pdf collector is the whole plan:
  // by the swap above or by explicit sole selection. Shared with other
  // collectors it is a plain Document-emitting leg.
  plan.pdf_routing = pdf && plan.ids.size() == 1 &&
                     plan.ids[0] == pipestream::parse::v1::COLLECTOR_PDF && inspector;
  return plan;
}

std::vector<PlannedCollector> build_plan(
    const std::vector<pipestream::parse::v1::Collector>& plan_ids, bool pdf_routing,
    bool office_fanout, const ParseInputs& inputs, const CvCollector& run_cv) {
  std::vector<PlannedCollector> plan;
  for (const auto id : plan_ids) {
    PlannedCollector collector;
    collector.id = id;
    // The fan-out leg reads the same bytes as the routed libreoffice
    // default: beside a live primary its body reading drops and only its
    // claims merge. An explicit selection stays verbatim, readings and all.
    collector.office_fanout =
        office_fanout && id == pipestream::parse::v1::COLLECTOR_CALAMINE;
    if (id == pipestream::parse::v1::COLLECTOR_GRPARSE_CV) {
      collector.run = [run_cv, tuning = inputs.tuning] { return run_cv(tuning); };
    } else if (local_collector(id)) {
      collector.run = [id, bytes = inputs.bytes] { return run_local_collector(id, *bytes); };
    } else if (pdf_routing) {
      collector.run = [inputs, run_cv] { return route_pdf_leg(inputs, run_cv); };
    } else {
      collector.run = [id, inputs] {
        // The dequeue check answered "still listening" before this parse
        // started; a cancel can land any time after. Ask again before
        // dialing so a dead call costs no collector leg.
        if (inputs.call.cancelled()) return cancelled_outcome();
        // The leg's own call ends with this one: a client that cancels
        // mid-leg leaves no collector working for nobody.
        return run_remote_collector(id, inputs.endpoints, inputs.document_id,
                                    inputs.filename.string(), inputs.content_type,
                                    inputs.bytes, *inputs.collector_rules,
                                    inputs.inbound_deadline,
                                    [call = inputs.call] { return call.cancelled(); });
      };
    }
    plan.push_back(std::move(collector));
  }
  return plan;
}

}  // namespace grparse
