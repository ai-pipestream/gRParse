#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/enrich/v1/enrich_service.pb.h"
#include "grparse/chart_extraction_policy.h"
#include "grparse/collector_coordinator.h"
#include "grparse/enrich_failures.h"
#include "grparse/warning.h"

namespace grparse {

// Docling's picture_description_api prompt, params and headers in
// grpc-enrich's typed form (EnrichOptions picture_description_prompt,
// picture_description_params, vlm_headers). Empty and absent send nothing,
// which leaves the enrich preset's prompt, model and budget in place.
struct PictureDescriptionCall {
  std::string prompt;
  std::optional<ai::pipestream::enrich::v1::VlmGenerationParams> params;
  // Sent only to the per-request endpoint; values are credentials, never
  // logged and never put in a warning or an error.
  std::vector<ai::pipestream::enrich::v1::VlmHeader> headers;
};

// The chart derender leg: raster charts the CV path only classified get
// their data table from grpc-enrich, the fleet's VLM face. gRParse never
// talks to a VLM itself; it sends the chart pictures (self_ref, verdict,
// pixels) to EnrichService.EnrichDocument with do_chart_extraction and folds
// what comes back into the picture: a ChartTable into its tabular-chart
// annotation and meta.tabular_chart, a ChartSummary into meta.description,
// a ChartCode into meta.code, each attributed to the model (created_by and
// a GenerationSource). Office charts already carry a typed table from their
// live model and are never sent.
//
// The leg is opt-in (GRPARSE_ENRICH_TARGET unset means it does not exist),
// bounded twice: `item_timeout` for each VLM call, and `timeout` for the
// whole leg, or the inbound call's deadline when that is sooner. Running
// out of time is an error, never a warning: the report carries it as
// `timeout_error` and the caller fails the request DEADLINE_EXCEEDED, because
// a document whose enrichment was cut short is not the one that was asked
// for. Every other failure or skip leaves the item exactly as it was, counts
// as chart_derender_skipped and is a warning. Where it means that work asked
// for was not done (an unreachable peer, a model server that failed) it is
// also one of the report's `failures`, which make the conversion
// PARTIAL_SUCCESS; enrich_failures.h says which skips those are.
struct ChartDerenderOptions {
  // grpc-enrich's dial target; empty disables the leg.
  std::string target;
  // The ceiling on the whole leg of one document (GRPARSE_ENRICH_TIMEOUT_MS).
  std::chrono::milliseconds timeout{3600000};
  // The limit on one VLM call (GRPARSE_ENRICH_ITEM_TIMEOUT_MS), so a document
  // of many items is not failed for being long and a model that stopped
  // answering does not hold the leg to its ceiling. Forwarded to the enrich
  // service, which enforces it, rounded up to whole seconds; its own
  // ENRICH_VLM_TIMEOUT_SECONDS caps it.
  std::chrono::milliseconds item_timeout{120000};
  // What set `item_timeout`, so the error names the setting that ran out: the
  // environment variable, or the request's own option.
  std::string item_timeout_setting = "GRPARSE_ENRICH_ITEM_TIMEOUT_MS";
  // Optional per-request VLM endpoint override (GRPARSE_ENRICH_VLM_ENDPOINT
  // or Convert picture_description_api.url); empty leaves the enrich service
  // on its configured default.
  std::string vlm_endpoint;
  // Docling Convert enrichment switches. Chart extraction defaults on when
  // this options object is used via derender_charts (legacy env opt-in);
  // callers that dial enrich for other jobs set these explicitly.
  bool do_chart_extraction = true;
  bool do_picture_description = false;
  bool do_code_enrichment = false;
  bool do_formula_enrichment = false;
  // Forwarded when do_picture_description is set; 0 leaves the enrich default.
  double picture_description_area_threshold = 0.0;
  // Raw preset names when the Convert option carries a string preset or a
  // picture_description_local.repo_id.
  std::string picture_description_preset_raw;
  // The typed code/formula preset; Docling's default (CodeFormulaV2) unless
  // the request names another.
  ai::pipestream::enrich::v1::CodeFormulaPreset code_formula_preset =
      ai::pipestream::enrich::v1::CODE_FORMULA_PRESET_CODE_FORMULA_V2;
  // code_formula_custom_config.expansion_factor / stop_on_repetition;
  // unset leaves the enrich service on Docling's defaults (0.18, true).
  std::optional<double> code_formula_expansion_factor;
  std::optional<bool> code_formula_stop_on_repetition;
  // EnrichOptions.formula_prompt (GRPARSE_ENRICH_FORMULA_PROMPT). Unspecified
  // lets the enrich service choose by model: the token for a CodeFormula
  // model, the hinted LaTeX prompt for a general VLM.
  ai::pipestream::enrich::v1::FormulaPrompt formula_prompt =
      ai::pipestream::enrich::v1::FORMULA_PROMPT_UNSPECIFIED;
  // The picture_description_api prompt, generation params and headers.
  PictureDescriptionCall picture_description_call;
  // The chart-extraction preset the server policy resolved for this request
  // (outputs, prompt dialect, model, endpoint), sent as
  // EnrichOptions.chart_extraction. Unset sends no chart_extraction message,
  // which leaves the enrich service on its original single CSV call.
  std::optional<ChartExtractionPreset> chart_extraction;
  // Per-request enrich concurrency; 0 leaves the enrich service default.
  uint32_t concurrency = 0;
  // Picture-description class filters (from picture_description_local/api).
  // Empty allow means no allow restriction; deny always excludes; min
  // confidence 0 means no floor.
  std::vector<std::string> picture_description_allow;
  std::vector<std::string> picture_description_deny;
  double picture_description_min_confidence = 0.0;

  bool enabled() const { return !target.empty(); }
  bool any_job() const {
    return do_chart_extraction || do_picture_description || do_code_enrichment ||
           do_formula_enrichment;
  }
};

// One picture the leg would send: its arena index and self_ref plus the
// decoded pixels and their mimetype.
struct ChartCandidate {
  int picture_index = 0;
  std::string self_ref;
  std::string mimetype;
  std::string bytes;
};

// The pictures worth derendering: a classifier verdict (top predicted class)
// of bar_chart, line_chart or pie_chart, or the CHART label, with no
// tabular-chart annotation yet and pixels held on the image reference
// (ImageRef.data, or a base64 data: URI from a producer that still spells
// them so). Pure; the order is arena order.
std::vector<ChartCandidate> chart_derender_candidates(
    const ai::pipestream::document::v1::Document& document);

// The request the leg sends: a Document holding only the candidate pictures
// (self_ref, label, classification annotations, provenance; image bytes
// stripped) so the enrich service selects exactly those, plus one ItemImage
// per candidate. Pure.
ai::pipestream::document::v1::Document chart_derender_request_document(
    const ai::pipestream::document::v1::Document& document,
    const std::vector<ChartCandidate>& candidates);

// Folds one ChartTable annotation into the picture whose self_ref it names
// (or, for a picture the arena never named, the one at the index in
// "#/pictures/<index>", the name chart_derender_candidates sent it under):
// a tabular_chart annotation (title, typed cells), the picture meta's
// tabular_chart field with created_by = model, and a GenerationSource on
// the picture naming the model (and the endpoint when known). Returns
// false, touching nothing, when no picture matches, the picture already
// carries a tabular chart, or the table is empty. Pure apart from the
// document it edits; applying the same annotation twice folds it once.
bool fold_chart_table(const ai::pipestream::enrich::v1::ItemAnnotation& annotation,
                      const std::string& endpoint,
                      ai::pipestream::document::v1::Document* document);

// Folds a ChartSummary (Docling chart2summary) into the picture's
// meta.description with created_by = model, plus a description annotation
// and a GenerationSource, the way fold_picture_description does. False when
// the picture is missing, the summary is empty, or the picture already
// carries a non-empty meta description.
bool fold_chart_summary(const ai::pipestream::enrich::v1::ItemAnnotation& annotation,
                        const std::string& endpoint,
                        ai::pipestream::document::v1::Document* document);

// Folds a ChartCode (Docling chart2code) into the picture's meta.code (text,
// language, created_by = model) plus a GenerationSource. False when the
// picture is missing, the code is empty, or the picture already carries
// meta code.
bool fold_chart_code(const ai::pipestream::enrich::v1::ItemAnnotation& annotation,
                     const std::string& endpoint,
                     ai::pipestream::document::v1::Document* document);

// Folds a PictureDescription into the picture's meta.description (and a
// description annotation) with created_by = model. False when the picture is
// missing or already carries a non-empty meta description.
bool fold_picture_description(const ai::pipestream::enrich::v1::ItemAnnotation& annotation,
                              const std::string& endpoint,
                              ai::pipestream::document::v1::Document* document);

// Replaces CodeItem / FormulaItem text (and language when known) for the
// text item named by self_ref. False when no matching code/formula item.
bool fold_code_annotation(const ai::pipestream::enrich::v1::ItemAnnotation& annotation,
                          ai::pipestream::document::v1::Document* document);
bool fold_formula_annotation(const ai::pipestream::enrich::v1::ItemAnnotation& annotation,
                             ai::pipestream::document::v1::Document* document);

struct ChartDerenderReport {
  // Why the leg ran out of time, naming the limit that ended it; empty when
  // it did not. Set when the call hit its deadline and when the peer skipped
  // an item because its VLM call timed out (SKIP_REASON_VLM_TIMEOUT); the
  // first such item ends the leg, since the request has failed by then. What
  // was answered before is in the document, so a caller must not hand the
  // document on as enriched.
  std::string timeout_error;
  // Work that was asked for and not done, one entry per cause with how many
  // items it cost. The caller reports each as a failure of the conversion.
  std::vector<EnrichFailure> failures;
  int candidates = 0;
  // Charts that received at least one chart output (table, summary, code).
  int derendered = 0;
  int chart_tables = 0;
  int chart_summaries = 0;
  int chart_codes = 0;
  int skipped = 0;
  int pictures_described = 0;
  int codes_enriched = 0;
  int formulas_enriched = 0;
  // What the stream carried, counted as it was read: every ItemAnnotation
  // (of any job), the ones among them that could not be applied to the
  // document, and every ItemSkipped.
  int annotations_received = 0;
  int annotations_not_applied = 0;
  int skips_received = 0;
  // The enrich service's own account, from its EnrichComplete trailer; a
  // stream that ended without one leaves trailer_seen false and the counts
  // zero. items_failed is EnrichComplete.failed: items that failed outside
  // the VLM call. They are not in trailer_skipped, though the peer may
  // still name each in a skip event.
  bool trailer_seen = false;
  uint32_t trailer_succeeded = 0;
  uint32_t trailer_skipped = 0;
  uint32_t items_failed = 0;
  // Pictures a job selected whose held pixels did not decode, so they
  // were never sent.
  int pictures_undecodable = 0;
  // In the order raised. What this leg decides carries its code: an
  // annotation it could not apply is WARNING_CODE_ENRICHMENT_NOT_APPLIED on
  // the item, a trailer or selection count the events do not bear out is
  // WARNING_CODE_COLLECTOR_COUNT_MISMATCH, a stream without its trailer is
  // WARNING_CODE_COLLECTOR_STREAM_INCOMPLETE, undecodable pixels are
  // WARNING_CODE_ENRICHMENT_CROP_MISSING on the picture, and so is a code
  // or formula item the peer rewrote from its text alone. Crops the peer
  // matched to no item are a WARNING_CODE_COLLECTOR_COUNT_MISMATCH. The
  // peer's own skip reasons and a failed call stay words.
  std::vector<Warning> warnings;
};

// The status a leg that ended as `report` gives its request:
// DEADLINE_EXCEEDED with timeout_error when it ran out of time, else OK.
grpc::Status enrich_leg_status(const ChartDerenderReport& report);

// The items of `document` the enabled jobs of `options` would enrich, by
// self_ref, each with how many events the peer owes it: what is lost when
// the leg cannot run. Empty means there was nothing to do.
std::map<std::string, int> enrichable_items(
    const ai::pipestream::document::v1::Document& document, const ChartDerenderOptions& options);

// The failure of a leg that did not run over `items` items, and why.
EnrichFailure enrich_not_run(grpc::StatusCode code, size_t items, const std::string& why);

// Runs the enrich leg over `document` through `channel`: selects, dials,
// folds, counts. Blocks for at most min(inbound_deadline, now + options.timeout).
// Never throws; a channel that is null or a target that fails to answer is
// reported as skipped candidates with one warning. Chart-only requests keep
// the slim candidate document; picture/code/formula jobs send the full
// document so enrich can select every matching item. `cancelled` is polled
// while the call runs and cancels it once the inbound call is gone. The
// frames go out on a writer thread while the answers are read. `item_crops`
// go out as ItemImage frames beside the picture crops: the code and formula
// crops (code_formula_crops.h) the enrich service reads those items from.
ChartDerenderReport derender_charts(const std::shared_ptr<grpc::Channel>& channel,
                                    const ChartDerenderOptions& options,
                                    ai::pipestream::document::v1::Document* document,
                                    CollectorDeadline inbound_deadline = kNoCollectorDeadline,
                                    CollectorCancelled cancelled = {},
                                    std::vector<ChartCandidate> item_crops = {});

}  // namespace grparse
