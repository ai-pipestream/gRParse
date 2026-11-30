#pragma once

// Checks for the VLM custom-config fields that docling-serve carries twice,
// as a closed enum and as the raw string it was parsed from: the Nemotron
// Parse multi-pass options and an engine override's torch dtype.
//
// The rule is the same for every such pair. A typed value must be a member
// of its enum. A raw string that names a member must name the same member as
// a typed value set beside it. A raw string that names no member is kept for
// the caller while the typed value is unset, unless docling's own field is
// closed (Nemotron's pass names are a Literal), which makes it unknown.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <grpcpp/support/status.h>

#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "ai/pipestream/vlm/v1/vlm_convert.pb.h"

namespace grparse {

// passes and triple_regions against their *_raw strings, and
// crop_batch_size of at least 1.
grpc::Status validate_nemotron_parse(
    const ai::pipestream::parse::v1::NemotronParseOptions& options, const std::string& path,
    const std::string& surface);

// A checked NemotronParseOptions as the VLM convert collector's own
// message: the typed value where it is set, else the member the raw string
// names. Omitted fields stay omitted, so the collector's docling defaults
// apply.
ai::pipestream::vlm::v1::NemotronParseOptions collector_nemotron_parse(
    const ai::pipestream::parse::v1::NemotronParseOptions& options);

// docling's preset id for a VlmPipelinePreset member ("granite_docling_v2_2b");
// nullopt for UNSPECIFIED and a number the enum does not have.
std::optional<std::string_view> vlm_pipeline_preset_id(
    ai::pipestream::parse::v1::VlmPipelinePreset preset);

// The member a docling preset id names; nullopt for an id the enum does not
// have (a raw id, forwarded as the model name).
std::optional<ai::pipestream::parse::v1::VlmPipelinePreset> vlm_pipeline_preset_named(
    std::string_view id);

// vlm_pipeline_preset_enum (field 77) against vlm_pipeline_preset (field
// 30, the raw id): a typed value must be a member other than UNSPECIFIED,
// and a raw id set beside it must name the same member.
grpc::Status validate_vlm_pipeline_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);

// The preset a checked request selects: the typed value, else the member
// the raw id names. nullopt when neither names a member.
std::optional<ai::pipestream::parse::v1::VlmPipelinePreset> selected_vlm_pipeline_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);

// What docling's preset registry gives a preset gRParse forwards with its
// collector preset, model repository, response format and page prompt
// (Granite Docling v2). nullopt for every other preset.
struct VlmPresetModel {
  ai::pipestream::vlm::v1::VlmPreset collector_preset;
  std::string_view repo_id;
  ai::pipestream::parse::v1::ResponseFormat response_format;
  std::string_view prompt;
};
std::optional<VlmPresetModel> vlm_preset_model(
    ai::pipestream::parse::v1::VlmPipelinePreset preset);

// docling DocLangOptions.tasks checks: a present selection must name at
// least one task, values and values_raw are mutually exclusive, every value
// is a member other than UNSPECIFIED and every raw name names one, and
// tasks need the doclang response format (`format`, the model spec's).
grpc::Status validate_doclang(const ai::pipestream::parse::v1::DocLangOptions& options,
                              const std::string& path,
                              std::optional<ai::pipestream::parse::v1::ResponseFormat> format,
                              const std::string& surface);

// The tasks of a checked DocLangOptions, duplicates collapsed in first-seen
// order (docling's dict.fromkeys). nullopt is docling's None: the full page.
std::optional<std::vector<ai::pipestream::parse::v1::DocLangTask>> doclang_tasks(
    const ai::pipestream::parse::v1::DocLangOptions& options);

// docling's doclang_prompt: "<doclang>" for no tasks, else
// "<doclang> [<table>, <layout>]".
std::string doclang_prompt(const std::vector<ai::pipestream::parse::v1::DocLangTask>& tasks);

// docling's name for a DocLangTask member ("section_header").
std::optional<std::string_view> doclang_task_name(ai::pipestream::parse::v1::DocLangTask task);

// Maps a checked DocLangOptions onto grpc-vlm-convert's DocLangOptions:
// absent doclang_tasks stays absent (None, full page); present tasks collapse
// duplicates in first-seen order into typed DocLangTask values.
ai::pipestream::vlm::v1::DocLangOptions collector_doclang(
    const ai::pipestream::parse::v1::DocLangOptions& options);

// Each engine override's torch_dtype_enum against its torch_dtype string.
grpc::Status validate_engine_overrides(const ai::pipestream::parse::v1::VlmModelSpec& spec,
                                       const std::string& path, const std::string& surface);

}  // namespace grparse
