#pragma once

// Typed preset enum helpers for ConvertDocumentOptions fields 78-85 and their
// raw string companions (fields 31, 32, 38, 40, 41, 42, 52, 56). Mirrors
// docling-serve's preset enums 1:1 while preserving the published string field
// names on the wire.

#include <optional>
#include <string>
#include <string_view>

#include <grpcpp/support/status.h>

#include "ai/pipestream/parse/v1/parse_types.pb.h"

namespace grparse {

std::optional<std::string_view> picture_description_preset_id(
    ai::pipestream::parse::v1::PictureDescriptionPreset preset);
std::optional<ai::pipestream::parse::v1::PictureDescriptionPreset> picture_description_preset_named(
    std::string_view id);

std::optional<std::string_view> code_formula_preset_id(
    ai::pipestream::parse::v1::CodeFormulaPreset preset);
std::optional<ai::pipestream::parse::v1::CodeFormulaPreset> code_formula_preset_named(
    std::string_view id);

std::optional<std::string_view> ocr_preset_id(ai::pipestream::parse::v1::OcrPreset preset);
std::optional<ai::pipestream::parse::v1::OcrPreset> ocr_preset_named(std::string_view id);

std::optional<std::string_view> table_structure_preset_id(
    ai::pipestream::parse::v1::TableStructurePreset preset);
std::optional<ai::pipestream::parse::v1::TableStructurePreset> table_structure_preset_named(
    std::string_view id);

std::optional<std::string_view> layout_preset_id(
    ai::pipestream::parse::v1::LayoutPreset preset);
std::optional<ai::pipestream::parse::v1::LayoutPreset> layout_preset_named(std::string_view id);

std::optional<std::string_view> picture_classification_preset_id(
    ai::pipestream::parse::v1::PictureClassificationPreset preset);
std::optional<ai::pipestream::parse::v1::PictureClassificationPreset>
picture_classification_preset_named(std::string_view id);

std::optional<std::string_view> chunking_preset_id(
    ai::pipestream::parse::v1::ChunkingPreset preset);
std::optional<ai::pipestream::parse::v1::ChunkingPreset> chunking_preset_named(
    std::string_view id);

std::optional<std::string_view> chart_extraction_preset_id(
    ai::pipestream::parse::v1::ChartExtractionPreset preset);
std::optional<ai::pipestream::parse::v1::ChartExtractionPreset> chart_extraction_preset_named(
    std::string_view id);

// Validates every ConvertDocumentOptions preset enum/raw pair (tags 78-85 vs
// 31, 32, 38, 40, 41, 42, 52, 56). Rejects UNSPECIFIED / out-of-range enum
// tags with UNKNOWN_VALUE, and raw strings set beside a typed enum that name
// no member or a different member with CONFLICT.
grpc::Status validate_convert_preset_enums(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);

// Per-family validation helpers for direct callers (OcrPresetPolicy::resolve,
// resolve_code_formula_preset, resolve_chart_extraction).
grpc::Status validate_code_formula_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);
grpc::Status validate_ocr_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);
grpc::Status validate_chart_extraction_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);

// Effective Docling preset id for each pair: typed enum id when present and
// valid, else the non-empty raw string, else empty string.
std::string resolved_picture_description_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);
std::string resolved_code_formula_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);
std::string resolved_ocr_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);
std::string resolved_table_structure_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);
std::string resolved_layout_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);
std::string resolved_picture_classification_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);
std::string resolved_chunking_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);
std::string resolved_chart_extraction_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);

bool has_chunking_preset_selection(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);
bool has_chart_extraction_preset_selection(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);

}  // namespace grparse
