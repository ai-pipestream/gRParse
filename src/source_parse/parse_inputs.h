#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ai/pipestream/parse/v1/parse.pb.h"
#include "grparse/chart_derender.h"
#include "grparse/document_collectors.h"
#include "grparse/document_passwords.h"
#include "grparse/heading_hierarchy.h"
#include "grparse/page_scheduler.h"
#include "../parse_support.h"
#include "../source_parse.h"

namespace grparse {

// Everything one parse's collector legs read: the request's bytes and
// identity, the endpoints they dial, and the ceilings they run under. Copied
// into each leg, which is why every member is a value or a shared handle.
struct ParseInputs {
  ParseCall call;
  std::shared_ptr<CollectorEndpoints> endpoints;
  std::shared_ptr<const std::string> bytes;
  std::shared_ptr<const CollectorRules> collector_rules;
  std::filesystem::path filename;
  // What the dialed collectors log and correlate this parse by: the name
  // plus a per-call sequence, so two concurrent uploads of one filename
  // stay apart.
  std::string document_id;
  std::string content_type;
  PageScheduler::OcrTuning tuning;
  CollectorDeadline inbound_deadline = kNoCollectorDeadline;
  bool previews = false;
  // PROCESSING_PIPELINE_NATIVE: the pdf collector's own model-free Document
  // is the answer whatever its classification said.
  bool native_pipeline = false;
  // PROCESSING_PIPELINE_VLM: grpc-vlm-convert produces the body.
  bool vlm_pipeline = false;
  HeadingOptions heading;
  // Docling enrichment switches for the post-parse enrich dial. Unset chart
  // extraction keeps the env opt-in (run when GRPARSE_ENRICH_TARGET is set);
  // false skips; true runs when configured. Picture/code/formula default off
  // unless the request sets them true.
  std::optional<bool> do_chart_extraction;
  bool do_picture_description = false;
  bool do_code_enrichment = false;
  bool do_formula_enrichment = false;
  double picture_description_area_threshold = 0.0;
  std::string picture_description_preset;
  // Validated (resolve_code_formula_preset); Docling's default when unset.
  ai::pipestream::parse::v1::CodeFormulaPresetId code_formula_preset =
      ai::pipestream::parse::v1::CODE_FORMULA_PRESET_ID_CODEFORMULAV2;
  // code_formula_custom_config's crop margin and repetition stop, unset
  // when the request leaves them to the defaults.
  std::optional<double> code_formula_expansion_factor;
  std::optional<bool> code_formula_stop_on_repetition;
  // The chart-extraction preset the server policy resolved (outputs,
  // prompts, model, endpoint); nullopt when the request switched charts off
  // without naming a preset.
  std::optional<ChartExtractionPreset> chart_extraction;
  // From picture_description_api.url / local.repo_id when set; empty means keep
  // the enrich service (or env) default.
  std::string picture_description_vlm_endpoint;
  // picture_description_api's prompt, params and headers, typed for enrich.
  PictureDescriptionCall picture_description_call;
  std::optional<uint32_t> enrich_concurrency;
  std::optional<std::chrono::milliseconds> enrich_timeout;
  std::vector<std::string> picture_description_allow;
  std::vector<std::string> picture_description_deny;
  double picture_description_min_confidence = 0.0;
  // Set by the pdf routing leg when pdf-inspector folded the catalog onto
  // the result (fast path or CV lend). The post-merge backend catalog read
  // skips when this is true.
  std::shared_ptr<std::atomic<bool>> inspector_supplied_catalog =
      std::make_shared<std::atomic<bool>>(false);
};

// One parse's inputs, read off the request once. The mimetype is the
// origin's own resolved type, so the routing and every dialed collector see
// what the bytes were decided to be.
ParseInputs parse_inputs(const ParseCall& call,
                         const ai::pipestream::parse::v1::ConvertDocumentRequest& request,
                         const PageScheduler& scheduler,
                         const std::shared_ptr<CollectorEndpoints>& collectors,
                         std::shared_ptr<const std::string> bytes,
                         const std::filesystem::path& requested_name, std::string content_type,
                         std::optional<ChartExtractionPreset> chart_extraction,
                         PictureDescriptionCall picture_description_call,
                         const DocumentPasswords& passwords);

}  // namespace grparse
