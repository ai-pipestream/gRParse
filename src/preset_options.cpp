#include "preset_options.h"

#include <array>
#include <span>

#include "option_rejection.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace grparse {
namespace {

struct PresetMember {
  std::string_view id;
  int number;
};

constexpr PresetMember kPictureDescriptionPresets[] = {
    {"smolvlm", parsev1::PICTURE_DESCRIPTION_PRESET_SMOLVLM},
    {"granite_vision", parsev1::PICTURE_DESCRIPTION_PRESET_GRANITE_VISION},
    {"pixtral", parsev1::PICTURE_DESCRIPTION_PRESET_PIXTRAL},
    {"qwen", parsev1::PICTURE_DESCRIPTION_PRESET_QWEN},
};

constexpr PresetMember kCodeFormulaPresets[] = {
    {"codeformulav2", parsev1::CODE_FORMULA_PRESET_CODEFORMULAV2},
    {"granite_docling", parsev1::CODE_FORMULA_PRESET_GRANITE_DOCLING},
};

constexpr PresetMember kOcrPresets[] = {
    {"auto", parsev1::OCR_PRESET_AUTO},
    {"easyocr", parsev1::OCR_PRESET_EASYOCR},
    {"kserve_v2_ocr", parsev1::OCR_PRESET_KSERVE_V2_OCR},
    {"nemotron_ocr", parsev1::OCR_PRESET_NEMOTRON_OCR},
    {"ocrmac", parsev1::OCR_PRESET_OCRMAC},
    {"rapidocr", parsev1::OCR_PRESET_RAPIDOCR},
    {"tesserocr", parsev1::OCR_PRESET_TESSEROCR},
    {"tesseract", parsev1::OCR_PRESET_TESSERACT},
};

constexpr PresetMember kTableStructurePresets[] = {
    {"tableformer_v1_accurate", parsev1::TABLE_STRUCTURE_PRESET_TABLEFORMER_V1_ACCURATE},
    {"tableformer_v1_fast", parsev1::TABLE_STRUCTURE_PRESET_TABLEFORMER_V1_FAST},
    {"tableformer_v2", parsev1::TABLE_STRUCTURE_PRESET_TABLEFORMER_V2},
};

constexpr PresetMember kLayoutPresets[] = {
    {"layout_heron_default", parsev1::LAYOUT_PRESET_LAYOUT_HERON_DEFAULT},
    {"layout_heron_101", parsev1::LAYOUT_PRESET_LAYOUT_HERON_101},
    {"layout_egret_medium", parsev1::LAYOUT_PRESET_LAYOUT_EGRET_MEDIUM},
    {"layout_egret_large", parsev1::LAYOUT_PRESET_LAYOUT_EGRET_LARGE},
    {"layout_egret_xlarge", parsev1::LAYOUT_PRESET_LAYOUT_EGRET_XLARGE},
};

constexpr PresetMember kPictureClassificationPresets[] = {
    {"document_figure_classifier_v2",
     parsev1::PICTURE_CLASSIFICATION_PRESET_DOCUMENT_FIGURE_CLASSIFIER_V2},
};

constexpr PresetMember kChunkingPresets[] = {
    {"granite_embedding_278m", parsev1::CHUNKING_PRESET_GRANITE_EMBEDDING_278M},
    {"multilingual_e5_large", parsev1::CHUNKING_PRESET_MULTILINGUAL_E5_LARGE},
    {"minilm_l6", parsev1::CHUNKING_PRESET_MINILM_L6},
    {"hierarchical", parsev1::CHUNKING_PRESET_HIERARCHICAL},
};

constexpr PresetMember kChartExtractionPresets[] = {
    {"granite_vision_v3_3", parsev1::CHART_EXTRACTION_PRESET_GRANITE_VISION_V3_3},
    {"granite_vision_v4", parsev1::CHART_EXTRACTION_PRESET_GRANITE_VISION_V4},
    {"granite_vision_v4_mlx", parsev1::CHART_EXTRACTION_PRESET_GRANITE_VISION_V4_MLX},
};

std::optional<std::string_view> id_for_member(int member, std::span<const PresetMember> table) {
  for (const auto& entry : table) {
    if (entry.number == member) return entry.id;
  }
  return std::nullopt;
}

std::optional<int> member_for_id(std::string_view id, std::span<const PresetMember> table) {
  for (const auto& entry : table) {
    if (entry.id == id) return entry.number;
  }
  return std::nullopt;
}

template <typename Enum>
std::optional<Enum> enum_for_id(std::string_view id, std::span<const PresetMember> table) {
  const auto member = member_for_id(id, table);
  if (!member.has_value()) return std::nullopt;
  return static_cast<Enum>(*member);
}

struct PresetPairView {
  std::string_view enum_path;
  bool has_enum;
  int enum_value;
  std::string_view raw_path;
  bool has_raw;
  std::string_view raw_value;
  std::span<const PresetMember> members;
};

grpc::Status validate_pair(const PresetPairView& pair, const std::string& surface) {
  if (pair.has_enum && !id_for_member(pair.enum_value, pair.members).has_value()) {
    return option_rejected(std::string(pair.enum_path),
                           parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                           std::to_string(pair.enum_value),
                           surface + ": " + std::string(pair.enum_path) + " is not a known value");
  }
  if (!pair.has_raw || pair.raw_value.empty() || !pair.has_enum) {
    return grpc::Status::OK;
  }
  const std::optional<int> named = member_for_id(pair.raw_value, pair.members);
  if (!named.has_value()) {
    return option_rejected(std::string(pair.raw_path), parsev1::OPTION_REJECTION_REASON_CONFLICT,
                           std::string(pair.raw_value),
                           surface + ": " + std::string(pair.raw_path) +
                               " is not a known value for the set " +
                               std::string(pair.enum_path));
  }
  if (*named != pair.enum_value) {
    return option_rejected(std::string(pair.raw_path), parsev1::OPTION_REJECTION_REASON_CONFLICT,
                           std::string(pair.raw_value),
                           surface + ": " + std::string(pair.enum_path) + " and " +
                               std::string(pair.raw_path) + " disagree");
  }
  return grpc::Status::OK;
}

std::string resolve_pair(bool has_enum, int enum_value, std::span<const PresetMember> members,
                         bool has_raw, std::string_view raw_value) {
  if (has_enum) {
    if (const auto id = id_for_member(enum_value, members); id.has_value()) {
      return std::string(*id);
    }
  }
  if (has_raw && !raw_value.empty()) return std::string(raw_value);
  return "";
}

PresetPairView picture_description_pair(const parsev1::ConvertDocumentOptions& options) {
  return {.enum_path = "picture_description_preset_enum",
          .has_enum = options.has_picture_description_preset_enum(),
          .enum_value = static_cast<int>(options.picture_description_preset_enum()),
          .raw_path = "picture_description_preset",
          .has_raw = options.has_picture_description_preset(),
          .raw_value = options.picture_description_preset(),
          .members = kPictureDescriptionPresets};
}

PresetPairView code_formula_pair(const parsev1::ConvertDocumentOptions& options) {
  return {.enum_path = "code_formula_preset_enum",
          .has_enum = options.has_code_formula_preset_enum(),
          .enum_value = static_cast<int>(options.code_formula_preset_enum()),
          .raw_path = "code_formula_preset",
          .has_raw = options.has_code_formula_preset(),
          .raw_value = options.code_formula_preset(),
          .members = kCodeFormulaPresets};
}

PresetPairView ocr_pair(const parsev1::ConvertDocumentOptions& options) {
  return {.enum_path = "ocr_preset_enum",
          .has_enum = options.has_ocr_preset_enum(),
          .enum_value = static_cast<int>(options.ocr_preset_enum()),
          .raw_path = "ocr_preset",
          .has_raw = options.has_ocr_preset(),
          .raw_value = options.ocr_preset(),
          .members = kOcrPresets};
}

PresetPairView table_structure_pair(const parsev1::ConvertDocumentOptions& options) {
  return {.enum_path = "table_structure_preset_enum",
          .has_enum = options.has_table_structure_preset_enum(),
          .enum_value = static_cast<int>(options.table_structure_preset_enum()),
          .raw_path = "table_structure_preset",
          .has_raw = options.has_table_structure_preset(),
          .raw_value = options.table_structure_preset(),
          .members = kTableStructurePresets};
}

PresetPairView layout_pair(const parsev1::ConvertDocumentOptions& options) {
  return {.enum_path = "layout_preset_enum",
          .has_enum = options.has_layout_preset_enum(),
          .enum_value = static_cast<int>(options.layout_preset_enum()),
          .raw_path = "layout_preset",
          .has_raw = options.has_layout_preset(),
          .raw_value = options.layout_preset(),
          .members = kLayoutPresets};
}

PresetPairView picture_classification_pair(const parsev1::ConvertDocumentOptions& options) {
  return {.enum_path = "picture_classification_preset_enum",
          .has_enum = options.has_picture_classification_preset_enum(),
          .enum_value = static_cast<int>(options.picture_classification_preset_enum()),
          .raw_path = "picture_classification_preset",
          .has_raw = options.has_picture_classification_preset(),
          .raw_value = options.picture_classification_preset(),
          .members = kPictureClassificationPresets};
}

PresetPairView chunking_pair(const parsev1::ConvertDocumentOptions& options) {
  return {.enum_path = "chunking_preset_enum",
          .has_enum = options.has_chunking_preset_enum(),
          .enum_value = static_cast<int>(options.chunking_preset_enum()),
          .raw_path = "chunking_preset",
          .has_raw = options.has_chunking_preset(),
          .raw_value = options.chunking_preset(),
          .members = kChunkingPresets};
}

PresetPairView chart_extraction_pair(const parsev1::ConvertDocumentOptions& options) {
  return {.enum_path = "chart_extraction_preset_enum",
          .has_enum = options.has_chart_extraction_preset_enum(),
          .enum_value = static_cast<int>(options.chart_extraction_preset_enum()),
          .raw_path = "chart_extraction_preset",
          .has_raw = options.has_chart_extraction_preset(),
          .raw_value = options.chart_extraction_preset(),
          .members = kChartExtractionPresets};
}

}  // namespace

std::optional<std::string_view> picture_description_preset_id(
    parsev1::PictureDescriptionPreset preset) {
  return id_for_member(static_cast<int>(preset), kPictureDescriptionPresets);
}

std::optional<parsev1::PictureDescriptionPreset> picture_description_preset_named(
    std::string_view id) {
  return enum_for_id<parsev1::PictureDescriptionPreset>(id, kPictureDescriptionPresets);
}

std::optional<std::string_view> code_formula_preset_id(parsev1::CodeFormulaPreset preset) {
  return id_for_member(static_cast<int>(preset), kCodeFormulaPresets);
}

std::optional<parsev1::CodeFormulaPreset> code_formula_preset_named(std::string_view id) {
  return enum_for_id<parsev1::CodeFormulaPreset>(id, kCodeFormulaPresets);
}

std::optional<std::string_view> ocr_preset_id(parsev1::OcrPreset preset) {
  return id_for_member(static_cast<int>(preset), kOcrPresets);
}

std::optional<parsev1::OcrPreset> ocr_preset_named(std::string_view id) {
  return enum_for_id<parsev1::OcrPreset>(id, kOcrPresets);
}

std::optional<std::string_view> table_structure_preset_id(
    parsev1::TableStructurePreset preset) {
  return id_for_member(static_cast<int>(preset), kTableStructurePresets);
}

std::optional<parsev1::TableStructurePreset> table_structure_preset_named(std::string_view id) {
  return enum_for_id<parsev1::TableStructurePreset>(id, kTableStructurePresets);
}

std::optional<std::string_view> layout_preset_id(parsev1::LayoutPreset preset) {
  return id_for_member(static_cast<int>(preset), kLayoutPresets);
}

std::optional<parsev1::LayoutPreset> layout_preset_named(std::string_view id) {
  return enum_for_id<parsev1::LayoutPreset>(id, kLayoutPresets);
}

std::optional<std::string_view> picture_classification_preset_id(
    parsev1::PictureClassificationPreset preset) {
  return id_for_member(static_cast<int>(preset), kPictureClassificationPresets);
}

std::optional<parsev1::PictureClassificationPreset> picture_classification_preset_named(
    std::string_view id) {
  return enum_for_id<parsev1::PictureClassificationPreset>(id, kPictureClassificationPresets);
}

std::optional<std::string_view> chunking_preset_id(parsev1::ChunkingPreset preset) {
  return id_for_member(static_cast<int>(preset), kChunkingPresets);
}

std::optional<parsev1::ChunkingPreset> chunking_preset_named(std::string_view id) {
  return enum_for_id<parsev1::ChunkingPreset>(id, kChunkingPresets);
}

std::optional<std::string_view> chart_extraction_preset_id(
    parsev1::ChartExtractionPreset preset) {
  return id_for_member(static_cast<int>(preset), kChartExtractionPresets);
}

std::optional<parsev1::ChartExtractionPreset> chart_extraction_preset_named(std::string_view id) {
  return enum_for_id<parsev1::ChartExtractionPreset>(id, kChartExtractionPresets);
}

grpc::Status validate_convert_preset_enums(const parsev1::ConvertDocumentOptions& options,
                                           const std::string& surface) {
  const std::array<PresetPairView, 8> pairs = {
      picture_description_pair(options),
      code_formula_pair(options),
      ocr_pair(options),
      table_structure_pair(options),
      layout_pair(options),
      picture_classification_pair(options),
      chunking_pair(options),
      chart_extraction_pair(options),
  };
  for (const auto& pair : pairs) {
    if (auto status = validate_pair(pair, surface); !status.ok()) return status;
  }
  return grpc::Status::OK;
}

grpc::Status validate_code_formula_preset(const parsev1::ConvertDocumentOptions& options,
                                          const std::string& surface) {
  return validate_pair(code_formula_pair(options), surface);
}

grpc::Status validate_ocr_preset(const parsev1::ConvertDocumentOptions& options,
                                 const std::string& surface) {
  return validate_pair(ocr_pair(options), surface);
}

grpc::Status validate_chart_extraction_preset(const parsev1::ConvertDocumentOptions& options,
                                              const std::string& surface) {
  return validate_pair(chart_extraction_pair(options), surface);
}

std::string resolved_picture_description_preset(const parsev1::ConvertDocumentOptions& options) {
  return resolve_pair(options.has_picture_description_preset_enum(),
                      static_cast<int>(options.picture_description_preset_enum()),
                      kPictureDescriptionPresets, options.has_picture_description_preset(),
                      options.picture_description_preset());
}

std::string resolved_code_formula_preset(const parsev1::ConvertDocumentOptions& options) {
  return resolve_pair(options.has_code_formula_preset_enum(),
                      static_cast<int>(options.code_formula_preset_enum()), kCodeFormulaPresets,
                      options.has_code_formula_preset(), options.code_formula_preset());
}

std::string resolved_ocr_preset(const parsev1::ConvertDocumentOptions& options) {
  return resolve_pair(options.has_ocr_preset_enum(), static_cast<int>(options.ocr_preset_enum()),
                      kOcrPresets, options.has_ocr_preset(), options.ocr_preset());
}

std::string resolved_table_structure_preset(const parsev1::ConvertDocumentOptions& options) {
  return resolve_pair(options.has_table_structure_preset_enum(),
                      static_cast<int>(options.table_structure_preset_enum()),
                      kTableStructurePresets, options.has_table_structure_preset(),
                      options.table_structure_preset());
}

std::string resolved_layout_preset(const parsev1::ConvertDocumentOptions& options) {
  return resolve_pair(options.has_layout_preset_enum(),
                      static_cast<int>(options.layout_preset_enum()), kLayoutPresets,
                      options.has_layout_preset(), options.layout_preset());
}

std::string resolved_picture_classification_preset(
    const parsev1::ConvertDocumentOptions& options) {
  return resolve_pair(options.has_picture_classification_preset_enum(),
                      static_cast<int>(options.picture_classification_preset_enum()),
                      kPictureClassificationPresets, options.has_picture_classification_preset(),
                      options.picture_classification_preset());
}

std::string resolved_chunking_preset(const parsev1::ConvertDocumentOptions& options) {
  return resolve_pair(options.has_chunking_preset_enum(),
                      static_cast<int>(options.chunking_preset_enum()), kChunkingPresets,
                      options.has_chunking_preset(), options.chunking_preset());
}

std::string resolved_chart_extraction_preset(const parsev1::ConvertDocumentOptions& options) {
  return resolve_pair(options.has_chart_extraction_preset_enum(),
                      static_cast<int>(options.chart_extraction_preset_enum()),
                      kChartExtractionPresets, options.has_chart_extraction_preset(),
                      options.chart_extraction_preset());
}

bool has_chunking_preset_selection(const parsev1::ConvertDocumentOptions& options) {
  return options.has_chunking_preset_enum() ||
         (options.has_chunking_preset() && !options.chunking_preset().empty());
}

bool has_chart_extraction_preset_selection(const parsev1::ConvertDocumentOptions& options) {
  return options.has_chart_extraction_preset_enum() ||
         (options.has_chart_extraction_preset() && !options.chart_extraction_preset().empty());
}

}  // namespace grparse
