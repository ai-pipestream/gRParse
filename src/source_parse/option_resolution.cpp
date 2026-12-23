// What the validated options resolve to: the collectors' own rules, the
// enrichment presets, the DocLang export options, and the notices for the
// options accepted and not applied.

#include "../source_parse.h"

#include <expected>
#include <optional>
#include <string>
#include <utility>

#include <google/protobuf/repeated_ptr_field.h>
#include <grpcpp/grpcpp.h>

#include "grparse/ocr_preset_policy.h"
#include "../asr_preset.h"
#include "../parse_support.h"
#include "../preset_options.h"

namespace pipestream = ai::pipestream;

namespace grparse {

// The per-collector rules in each collector's typed form, forwarded as is.
// The typed fields are the only form: the JSON spellings that once sat at
// tags 45 and 46 are retired and refused up front (retired_option_status).
grpc::Status resolve_collector_rules(const pipestream::parse::v1::ConvertDocumentOptions& options,
                                     const std::string& surface, CollectorRules* rules) {
  rules->unlimited_ocr = options.unlimited_ocr_options();
  rules->render_scale = options.render_scale();
  if (options.has_ebcdic_layout()) {
    *rules->ebcdic.mutable_layout() = options.ebcdic_layout();
  }
  if (options.has_lol_html_options()) {
    rules->lol_html = options.lol_html_options();
  }
  // asr_options with the asr_preset applied, or the refusal of a preset that
  // conflicts with them (asr_preset.h).
  if (const grpc::Status asr_status = resolve_asr_options(options, surface, &rules->asr_options);
      !asr_status.ok()) {
    return asr_status;
  }
  return grpc::Status::OK;
}

std::expected<pipestream::parse::v1::CodeFormulaPresetId, grpc::Status>
resolve_code_formula_preset(const pipestream::parse::v1::ConvertDocumentOptions& options,
                            const std::string& surface) {
  if (const grpc::Status preset_status = validate_code_formula_preset(options, surface);
      !preset_status.ok()) {
    return std::unexpected(preset_status);
  }
  // Docling's default code/formula preset is "codeformulav2"; the unset,
  // empty and "default" spellings all mean it.
  const std::string resolved = resolved_code_formula_preset(options);
  if (resolved.empty() || resolved == "default" || resolved == "codeformulav2") {
    return pipestream::parse::v1::CODE_FORMULA_PRESET_ID_CODEFORMULAV2;
  }
  if (resolved == "granite_docling") {
    return pipestream::parse::v1::CODE_FORMULA_PRESET_ID_GRANITE_DOCLING;
  }
  return std::unexpected(option_rejected(
      "code_formula_preset", pipestream::parse::v1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
      resolved,
      surface + ": code_formula_preset '" + resolved +
          "' is not a Docling code/formula preset (codeformulav2, granite_docling)"));
}

ai::pipestream::enrich::v1::CodeFormulaPreset enrich_code_formula_preset(
    pipestream::parse::v1::CodeFormulaPresetId preset) {
  switch (preset) {
    case pipestream::parse::v1::CODE_FORMULA_PRESET_ID_GRANITE_DOCLING:
      return ai::pipestream::enrich::v1::CODE_FORMULA_PRESET_GRANITE_DOCLING;
    case pipestream::parse::v1::CODE_FORMULA_PRESET_ID_CODEFORMULAV2:
    default:
      return ai::pipestream::enrich::v1::CODE_FORMULA_PRESET_CODE_FORMULA_V2;
  }
}

// `surface` names the RPC in the rejections so a caller learns which of the
// conversion surfaces turned its request down.
google::protobuf::RepeatedPtrField<pipestream::parse::v1::OptionNotice> option_notices(
    const pipestream::parse::v1::ConvertDocumentOptions& options, const OcrPreset& ocr_preset) {
  namespace parsev1 = pipestream::parse::v1;
  google::protobuf::RepeatedPtrField<parsev1::OptionNotice> notices;
  const auto notice = [&notices](std::string path, parsev1::OptionNoticeReason reason,
                                 std::string message) {
    parsev1::OptionNotice* one = notices.Add();
    one->set_option_path(std::move(path));
    one->set_reason(reason);
    one->set_message(std::move(message));
  };
  // In the order of the fields in ConvertDocumentOptions, which is the order
  // the response promises.
  if (options.has_pdf_backend() && options.pdf_backend() != parsev1::PDF_BACKEND_UNSPECIFIED) {
    notice("pdf_backend", parsev1::OPTION_NOTICE_REASON_IGNORED_SINGLE_IMPLEMENTATION,
           "pdf_backend selects nothing: the PDF backend this deployment configures "
           "(GRPARSE_PDF_BACKEND) reads every PDF");
  }
  if (options.has_table_mode() &&
      options.table_mode() != parsev1::TABLE_FORMER_MODE_UNSPECIFIED) {
    notice("table_mode", parsev1::OPTION_NOTICE_REASON_IGNORED_SINGLE_IMPLEMENTATION,
           "table_mode selects nothing: one table-structure model serves ACCURATE and FAST");
  }
  if (options.has_picture_description_local()) {
    const auto& local = options.picture_description_local();
    if (local.has_prompt() && !local.prompt().empty()) {
      notice("picture_description_local.prompt",
             parsev1::OPTION_NOTICE_REASON_IGNORED_NOT_FORWARDED,
             "picture_description_local.prompt is accepted and not forwarded: the enrich "
             "service that describes pictures is not sent it");
    }
    if (!local.generation_config().empty()) {
      notice("picture_description_local.generation_config",
             parsev1::OPTION_NOTICE_REASON_IGNORED_NOT_FORWARDED,
             "picture_description_local.generation_config is accepted and not forwarded: the "
             "enrich service that describes pictures is not sent it");
    }
  }
  if ((options.has_ocr_preset_enum() ||
       (options.has_ocr_preset() && !options.ocr_preset().empty())) &&
      !ocr_preset.lang.empty()) {
    notice(options.has_ocr_preset_enum() ? "ocr_preset_enum" : "ocr_preset",
           parsev1::OPTION_NOTICE_REASON_IGNORED_SINGLE_IMPLEMENTATION,
           "ocr_preset '" + ocr_preset.id +
               "' names languages, which select nothing: the installed OCR models read "
               "Chinese and English whatever a preset lists");
  }
  if (options.picture_classification_custom_config().contains("threshold")) {
    notice("picture_classification_custom_config.threshold",
           parsev1::OPTION_NOTICE_REASON_READ_BY_ANOTHER_STAGE,
           "picture_classification_custom_config.threshold does not reach the figure "
           "classifier: it is read only as the picture-description confidence gate, and only "
           "when no picture_description option sets one");
  }
  return notices;
}

std::expected<std::optional<ChartExtractionPreset>, grpc::Status> resolve_chart_extraction(
    const pipestream::parse::v1::ConvertDocumentOptions& options,
    const ChartExtractionPolicy& policy, const std::string& surface) {
  const auto rejected = [&surface](const grpc::Status& status) {
    return std::unexpected(
        grpc::Status(status.error_code(), surface + ": " + status.error_message()));
  };
  if (options.has_chart_extraction_custom_config()) {
    const auto& config = options.chart_extraction_custom_config();
    // A request's own configuration resolves to the preset "custom"; an
    // engine with no Docling name (UNSPECIFIED or a value outside the enum)
    // cannot be checked against the allowed engines, so it is refused by
    // field before the policy runs.
    if (const auto engine = config.engine_options().engine_type();
        vlm_engine_name(engine).empty()) {
      return std::unexpected(option_rejected(
          "chart_extraction_custom_config.engine_options.engine_type",
          pipestream::parse::v1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
          pipestream::parse::v1::VlmEngineType_IsValid(engine)
              ? pipestream::parse::v1::VlmEngineType_Name(engine)
              : std::to_string(static_cast<int>(engine)),
          surface + ": chart extraction preset 'custom': "
                    "chart_extraction_custom_config.engine_options.engine_type names no "
                    "engine"));
    }
    const grpc::Status allowed =
        policy.check_custom_config(config.engine_options().engine_type());
    if (!allowed.ok()) return rejected(allowed);
    return std::optional<ChartExtractionPreset>(chart_preset_from_custom_config(config));
  }
  if (const grpc::Status preset_status = validate_chart_extraction_preset(options, surface);
      !preset_status.ok()) {
    return std::unexpected(preset_status);
  }
  // An unset do_chart_extraction keeps the environment opt-in (the leg runs
  // when GRPARSE_ENRICH_TARGET is set), so it resolves the default preset
  // too; only an explicit false with no preset named turns charts off.
  if (!has_chart_extraction_preset_selection(options) && options.has_do_chart_extraction() &&
      !options.do_chart_extraction()) {
    return std::optional<ChartExtractionPreset>();
  }
  auto preset = policy.resolve(resolved_chart_extraction_preset(options));
  if (!preset.has_value()) return rejected(preset.error());
  return std::optional<ChartExtractionPreset>(std::move(*preset));
}

DoclangOptions doclang_options(const pipestream::parse::v1::ConvertDocumentOptions& options) {
  DoclangOptions doclang;
  if (options.has_image_export_mode()) {
    switch (options.image_export_mode()) {
      case pipestream::parse::v1::IMAGE_REF_MODE_EMBEDDED:
        doclang.image_mode = DoclangOptions::ImageMode::kEmbedded;
        break;
      case pipestream::parse::v1::IMAGE_REF_MODE_REFERENCED:
        doclang.image_mode = DoclangOptions::ImageMode::kReferenced;
        break;
      case pipestream::parse::v1::IMAGE_REF_MODE_PLACEHOLDER:
        doclang.image_mode = DoclangOptions::ImageMode::kPlaceholder;
        break;
      default:
        // UNSPECIFIED: each DocLang format keeps its own default.
        break;
    }
  }
  if (options.has_doclang_include_namespace()) {
    doclang.include_namespace = options.doclang_include_namespace();
  }
  return doclang;
}

}  // namespace grparse
