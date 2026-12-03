#pragma once

// The chart-extraction stage's typed preset and its server-side policy
// (docling-serve 1.35: default_chart_extraction_preset,
// allowed_chart_extraction_presets, custom_chart_extraction_presets,
// allowed_chart_extraction_engines, allow_custom_chart_extraction_config).
//
// A preset is what one chart extraction asks grpc-enrich for: which of the
// three Docling outputs (chart2csv, chart2summary, chart2code), which prompt
// dialect, and which model and endpoint answer. Upstream a custom preset is a
// free-form dict validated per request; here it is a struct parsed once at
// startup from GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS, so a typo stops the
// process instead of failing a conversion.

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "grparse/preset_policy.h"

namespace grparse {

struct ChartExtractionPreset {
  // The preset id this came from ("custom" for a request's own config).
  std::string id;
  // Model name sent to the VLM endpoint; empty leaves the endpoint on its
  // default model.
  std::string model;
  // VLM endpoint for the chart calls only; empty falls back to the
  // request's or the server's enrich endpoint.
  std::string vlm_endpoint;
  // Docling engine, checked against allowed_chart_extraction_engines.
  // grpc-enrich always reaches the model over the OpenAI-compatible HTTP
  // API; the engine is policy input.
  ai::pipestream::parse::v1::VlmEngineType engine =
      ai::pipestream::parse::v1::VLM_ENGINE_TYPE_API_OPENAI;
  bool chart2csv = true;
  bool chart2summary = false;
  bool chart2code = false;
  bool use_natural_language_prompts = false;
  // Render scale for chart crops (1.0 = 72 dpi); 2.0 by default, 4.0 on the
  // granite_vision_v4 preset.
  double scale = 2.0;
};

using ChartExtractionPolicy = PresetPolicy<ChartExtractionPreset>;

// The built-in presets: granite_vision_v4 (Docling's default), csv only,
// special-token prompts, model "granite-vision-4.1-4b" (the name Docling's
// preset sends through its OpenAI-compatible API engines).
std::map<std::string, ChartExtractionPreset> builtin_chart_extraction_presets();

// The policy docling-serve ships with: default granite_vision_v4, every
// built-in preset and engine allowed, no custom presets, custom configs off.
ChartExtractionPolicy default_chart_extraction_policy();

// The VlmEngineType for a Docling engine name ("api_openai", ...); nullopt
// for a name Docling does not define.
std::optional<ai::pipestream::parse::v1::VlmEngineType> vlm_engine_from_name(
    std::string_view name);

// Parses GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS: a
// ChartExtractionPresetRegistry in protobuf text format, for example
//   presets { key: "charts" value { model: "granite-vision-4.1-4b"
//     engine_type: VLM_ENGINE_TYPE_API_OLLAMA chart2summary: true } }
// Throws std::invalid_argument on a parse error (unknown field, wrong type,
// unknown enum value), an unspecified engine, a padded id, or a preset that
// enables no output.
std::map<std::string, ChartExtractionPreset> parse_chart_extraction_presets(
    std::string_view text);

// The typed form: builds the presets from an already parsed registry, with
// the same checks.
std::map<std::string, ChartExtractionPreset> chart_extraction_presets_from_registry(
    const ai::pipestream::parse::v1::ChartExtractionPresetRegistry& registry);

// Reads the five GRPARSE_*CHART_EXTRACTION* variables through `lookup`
// (std::getenv in the server, a map in tests) and builds the policy. Lists
// are comma-separated or a ServerSettingNameList in protobuf text format (a
// leading '[' is refused); an empty value counts as unset. Throws std::invalid_argument naming the
// variable on any unusable value.
ChartExtractionPolicy chart_extraction_policy_from_env(
    const std::function<const char*(const char*)>& lookup);

// The preset a request's custom configuration describes: outputs and prompt
// dialect as given, the model Docling's API engines would send
// (api_overrides[engine].params.model, else model_spec.default_repo_id),
// and the engine name. The endpoint stays empty (the request has no field
// for one; the server's enrich endpoint answers).
ChartExtractionPreset chart_preset_from_custom_config(
    const ai::pipestream::parse::v1::ChartExtractionVlmEngineOptions& config);

}  // namespace grparse
