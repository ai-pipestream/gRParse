// validate_options: which options this server serves, and the checks on
// every field that is not in a group of its own (option_checks.h).

#include "../source_parse.h"

#include <algorithm>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/unknown_field_set.h>
#include <grpcpp/grpcpp.h>

#include "../form_field_keying.h"
#include "../parse_support.h"
#include "../preset_options.h"
#include "../structure_validation.h"
#include "option_checks.h"

namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

// True for the output formats ConvertSource renders: every named value of
// the wire's OutputFormat enum. UNSPECIFIED and values outside the enum are
// rejected up front by validate_options, each by name.
bool renderable(pipestream::parse::v1::OutputFormat format) {
  switch (format) {
    case pipestream::parse::v1::OUTPUT_FORMAT_TEXT:
    case pipestream::parse::v1::OUTPUT_FORMAT_MARKDOWN:
    case pipestream::parse::v1::OUTPUT_FORMAT_HTML:
    case pipestream::parse::v1::OUTPUT_FORMAT_HTML_SPLIT_PAGE:
    case pipestream::parse::v1::OUTPUT_FORMAT_JSON:
    case pipestream::parse::v1::OUTPUT_FORMAT_DOCTAGS:
    case pipestream::parse::v1::OUTPUT_FORMAT_DOCLANG:
    case pipestream::parse::v1::OUTPUT_FORMAT_VTT:
    case pipestream::parse::v1::OUTPUT_FORMAT_YAML:
    case pipestream::parse::v1::OUTPUT_FORMAT_CANONICAL_JSON:
    case pipestream::parse::v1::OUTPUT_FORMAT_GDOCS_JSON:
    case pipestream::parse::v1::OUTPUT_FORMAT_LATEX:
    case pipestream::parse::v1::OUTPUT_FORMAT_CHUNKS:
    case pipestream::parse::v1::OUTPUT_FORMAT_DCLX:
      return true;
    default:
      return false;
  }
}

// The options every conversion surface implements. Anything else populated
// on the request is rejected by name (below): an option this server would
// silently ignore is worse than one it turns down.
bool implemented_option(std::string_view name) {
  static constexpr std::string_view kImplemented[] = {
      "from_formats",
      "to_formats",
      "collectors",
      "ebcdic_layout",
      "unlimited_ocr_options",
      "lol_html_options",
      "do_ocr",
      "force_ocr",
      "render_scale",
      "pipeline",
      "include_page_images",
      "md_page_break_placeholder",
      "md_compact_tables",
      "formatting_fallback_mode",
      "do_pdf_heading_hierarchy",
      "pdf_heading_hierarchy_options",
      "chunking_preset",
      "chunking_preset_enum",
      "hierarchical_chunking",
      "hybrid_chunking",
      "document_timeout",
      "page_range",
      "include_images",
      "images_scale",
      "image_export_mode",
      "ocr_engine",
      "do_table_structure",
      "table_mode",
      "do_picture_classification",
      "ocr_lang",
      "pdf_backend",
      "table_cell_matching",
      "abort_on_error",
      "do_chart_extraction",
      "do_picture_description",
      "picture_description_area_threshold",
      "picture_description_preset",
      "picture_description_preset_enum",
      "picture_description_local",
      "picture_description_api",
      "do_code_enrichment",
      "do_formula_enrichment",
      "code_formula_preset",
      "code_formula_preset_enum",
      // Accepted for Docling clients that always populate them. PROCESSING_PIPELINE_VLM
      // dials grpc-vlm-convert when GRPARSE_VLM_CONVERT_TARGET is set. The
      // presets and maps no leg reads pass only at their Docling defaults
      // (validate_unread_options); the rest apply where a dial exists.
      "vlm_pipeline_model",
      "vlm_pipeline_model_local",
      "vlm_pipeline_model_api",
      "vlm_pipeline_preset",
      "vlm_pipeline_preset_enum",
      "ocr_preset",
      "ocr_preset_enum",
      "table_structure_preset",
      "table_structure_preset_enum",
      "layout_preset",
      "layout_preset_enum",
      "picture_classification_preset",
      "picture_classification_preset_enum",
      "vlm_pipeline_custom_config",
      "picture_description_custom_config",
      "code_formula_custom_config",
      "caption_placement",
      "chart_extraction_preset",
      "chart_extraction_preset_enum",
      "chart_extraction_custom_config",
      "table_structure_custom_config",
      "layout_custom_config",
      "ocr_custom_config",
      "picture_classification_custom_config",
      "doclang_include_namespace",
      "structure_validation",
      "structure_validation_rules",
      "structure_repairs",
      "structure_table_cell_limits",
      "extract_form_fields",
      "form_field_keying",
      "form_field_keying_raw",
      "asr_preset",
      "asr_preset_raw",
      "ocr_options",
      "ocr_auto",
      "easyocr",
      "tesseract",
      "tesseract_cli",
      "rapidocr",
      "ocrmac",
      "nemotron_ocr",
      "kserve_v2_ocr",
      "asr_options",
  };
  return std::ranges::find(kImplemented, name) != std::end(kImplemented);
}

// The pipelines this server runs: STANDARD is the default path, NATIVE the
// model-free extraction the pdf collector's own Document provides, VLM the
// grpc-vlm-convert leg (availability checked at parse time against
// GRPARSE_VLM_CONVERT_TARGET). ASR and LEGACY name engines this server does
// not host.
grpc::Status validate_pipeline(const pipestream::parse::v1::ConvertDocumentOptions& options,
                               const std::string& surface) {
  if (!options.has_pipeline()) return grpc::Status::OK;
  switch (options.pipeline()) {
    case pipestream::parse::v1::PROCESSING_PIPELINE_UNSPECIFIED:
    case pipestream::parse::v1::PROCESSING_PIPELINE_STANDARD:
    case pipestream::parse::v1::PROCESSING_PIPELINE_VLM:
      return grpc::Status::OK;
    case pipestream::parse::v1::PROCESSING_PIPELINE_NATIVE:
      if (options.force_ocr()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            surface + ": option 'force_ocr' true contradicts pipeline NATIVE, "
                                      "which recognizes no page");
      }
      return grpc::Status::OK;
    default: {
      std::string name = pipestream::parse::v1::ProcessingPipeline_Name(options.pipeline());
      if (name.empty()) name = std::to_string(static_cast<int>(options.pipeline()));
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + " does not implement pipeline '" + name + "'");
    }
  }
}

// RapidOCR is the only recognizer this binary hosts. AUTO and UNSPECIFIED
// resolve to it; every other named engine is rejected so a caller asking for
// EasyOCR/Tesseract does not silently get a different stack.
grpc::Status validate_ocr_engine(const pipestream::parse::v1::ConvertDocumentOptions& options,
                                 const std::string& surface) {
  if (!options.has_ocr_engine()) return grpc::Status::OK;
  switch (options.ocr_engine()) {
    case pipestream::parse::v1::OCR_ENGINE_UNSPECIFIED:
    case pipestream::parse::v1::OCR_ENGINE_AUTO:
    case pipestream::parse::v1::OCR_ENGINE_RAPIDOCR:
      return grpc::Status::OK;
    default: {
      std::string name = pipestream::parse::v1::OcrEngine_Name(options.ocr_engine());
      if (name.empty()) name = std::to_string(static_cast<int>(options.ocr_engine()));
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + " does not implement ocr_engine '" + name + "'");
    }
  }
}

// One RapidTable model is installed; FAST and ACCURATE both use it. The
// field is accepted so Docling clients that always set table_mode are not
// turned away for a distinction this binary does not host, and the response
// says the value selected nothing (option_notices).
grpc::Status validate_table_mode(const pipestream::parse::v1::ConvertDocumentOptions& options,
                                 const std::string& surface) {
  if (!options.has_table_mode()) return grpc::Status::OK;
  if (pipestream::parse::v1::TableFormerMode_IsValid(options.table_mode())) {
    return grpc::Status::OK;
  }
  return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                      surface + " table_mode value is not a known TableFormerMode");
}

// PDFs are read here by the PdfBackendService GRPARSE_PDF_BACKEND names, not
// by Docling's Python backends. Named PdfBackend values are accepted so
// clients that always set the field are not turned away; the deployment's
// configured backend reads the document either way, and the response says
// so (option_notices).
grpc::Status validate_pdf_backend(const pipestream::parse::v1::ConvertDocumentOptions& options,
                                  const std::string& surface) {
  if (!options.has_pdf_backend()) return grpc::Status::OK;
  if (pipestream::parse::v1::PdfBackend_IsValid(options.pdf_backend())) {
    return grpc::Status::OK;
  }
  return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                      surface + " pdf_backend value is not a known PdfBackend");
}

// Options Docling clients populate that no leg here reads. Their Docling
// defaults are what this server does anyway, so those pass; any other value
// asks for behaviour this server would silently not deliver, and is turned
// down by name. table_mode and pdf_backend stay accepted (see their
// validators): one model and the deployment's own backend serve every value.
grpc::Status validate_unread_options(const pipestream::parse::v1::ConvertDocumentOptions& options,
                                     const std::string& surface) {
  const auto rejected = [&surface](const std::string& what) {
    return option_rejected(what, pipestream::parse::v1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
                           "", surface + " does not implement option '" + what + "'");
  };
  // The installed PP-OCRv3 "ch" models read Chinese and English and nothing
  // else, which is also RapidOCR's own default language list.
  static constexpr std::string_view kReadLanguages[] = {"ch", "chinese", "zh", "en", "english"};
  for (const std::string& language : options.ocr_lang()) {
    if (std::ranges::find(kReadLanguages, language) == std::end(kReadLanguages)) {
      return rejected("ocr_lang' value '" + language);
    }
  }
  if (options.has_table_cell_matching() && !options.table_cell_matching()) {
    return rejected("table_cell_matching");
  }
  // Only the VLM pipeline stops at the first failed page; the standard path
  // always degrades to a partial result.
  const bool vlm_pipeline =
      (options.has_pipeline() &&
       options.pipeline() == pipestream::parse::v1::PROCESSING_PIPELINE_VLM) ||
      (options.collectors_size() == 1 &&
       options.collectors(0) == pipestream::parse::v1::COLLECTOR_VLM);
  if (options.has_abort_on_error() && options.abort_on_error() && !vlm_pipeline) {
    return rejected("abort_on_error");
  }
  const auto default_preset = [](const std::string& value) {
    return value.empty() || value == "default";
  };
  // ocr_preset resolves through the OCR preset policy (ocr_preset_policy.h)
  // once the server's settings are at hand, in parse_source.
  if (const std::string table_preset = resolved_table_structure_preset(options);
      !default_preset(table_preset)) {
    return rejected(options.has_table_structure_preset_enum() ? "table_structure_preset_enum"
                                                              : "table_structure_preset");
  }
  if (const std::string layout_preset = resolved_layout_preset(options);
      !default_preset(layout_preset)) {
    return rejected(options.has_layout_preset_enum() ? "layout_preset_enum" : "layout_preset");
  }
  if (const std::string picture_preset = resolved_picture_classification_preset(options);
      !default_preset(picture_preset)) {
    return rejected(options.has_picture_classification_preset_enum()
                        ? "picture_classification_preset_enum"
                        : "picture_classification_preset");
  }
  // There is no chunking preset catalog: the only preset this server can
  // honour is the hierarchical defaults it falls back to.
  if (const std::string chunk_preset = resolved_chunking_preset(options);
      !default_preset(chunk_preset) && chunk_preset != "hierarchical") {
    return rejected(options.has_chunking_preset_enum() ? "chunking_preset_enum"
                                                       : "chunking_preset");
  }
  if (!options.table_structure_custom_config().empty()) {
    return rejected("table_structure_custom_config");
  }
  if (!options.layout_custom_config().empty()) return rejected("layout_custom_config");
  // The VLM convert dial carries the endpoint and scale: a keyed API's auth
  // headers and request params would be dropped the same way.
  if (options.has_vlm_pipeline_model_api()) {
    const auto& api = options.vlm_pipeline_model_api();
    if (!api.headers().empty()) return rejected("vlm_pipeline_model_api.headers");
    if (!api.params().empty()) return rejected("vlm_pipeline_model_api.params");
  }
  // No OCR engine reads an option map: RapidOCR runs the installed models
  // as they are. A lang naming a language they read is what happens anyway
  // (as with ocr_lang); any other key, or any other lang, is turned down,
  // first key in name order.
  std::vector<std::string> ocr_keys;
  for (const auto& entry : options.ocr_custom_config()) ocr_keys.push_back(entry.first);
  std::ranges::sort(ocr_keys);
  for (const std::string& key : ocr_keys) {
    const auto& value = options.ocr_custom_config().at(key);
    if (key == "lang" && value.has_string_value() &&
        std::ranges::find(kReadLanguages, value.string_value()) != std::end(kReadLanguages)) {
      continue;
    }
    return rejected("ocr_custom_config." + key);
  }
  // The figure classifier has no settings either. threshold is the one key
  // of its map that anything reads (option_notices says which stage); any
  // other key is turned down the same way.
  std::vector<std::string> classification_keys;
  for (const auto& entry : options.picture_classification_custom_config()) {
    if (entry.first != "threshold") classification_keys.push_back(entry.first);
  }
  if (!classification_keys.empty()) {
    return rejected("picture_classification_custom_config." +
                    *std::ranges::min_element(classification_keys));
  }
  return grpc::Status::OK;
}

// The ConvertDocumentOptions tags that were retired in favour of a typed
// twin, with the field to send instead. The schema reserves them, so a
// request that still carries one parses with the tag in the unknown-field
// set; it is refused by name rather than silently dropped, since dropping
// the rules would run the collector without them.
struct RetiredOption {
  int tag;
  std::string_view name;
  std::string_view replacement;
};
constexpr RetiredOption kRetiredOptions[] = {
    {45, "ebcdic_layout_json", "ebcdic_layout"},
    {46, "lol_html_options_json", "lol_html_options"},
};

grpc::Status retired_option_status(const pipestream::parse::v1::ConvertDocumentOptions& options,
                                   const std::string& surface) {
  const google::protobuf::UnknownFieldSet& unknown =
      options.GetReflection()->GetUnknownFields(options);
  for (int index = 0; index < unknown.field_count(); ++index) {
    const int tag = unknown.field(index).number();
    for (const RetiredOption& retired : kRetiredOptions) {
      if (retired.tag != tag) continue;
      return option_rejected(
          std::string(retired.name), pipestream::parse::v1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
          "",
          std::format("{}: option '{}' (tag {}) is retired; send the typed {} instead", surface,
                      retired.name, retired.tag, retired.replacement));
    }
  }
  return grpc::Status::OK;
}

}  // namespace

grpc::Status validate_options(const pipestream::parse::v1::ConvertDocumentOptions& options,
                              const std::string& surface) {
  const grpc::Status retired_status = retired_option_status(options, surface);
  if (!retired_status.ok()) return retired_status;
  std::vector<const google::protobuf::FieldDescriptor*> populated;
  options.GetReflection()->ListFields(options, &populated);
  for (const auto* field : populated) {
    if (!implemented_option(field->name())) {
      return option_rejected(std::string(field->name()),
                             pipestream::parse::v1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED, "",
                             surface + " does not implement option '" +
                                 std::string(field->name()) + "'");
    }
  }
  const grpc::Status tuning_status =
      validate_ocr_tuning(options.has_do_ocr(), options.do_ocr(), options.force_ocr(),
                          options.has_render_scale(), options.render_scale());
  if (!tuning_status.ok()) return tuning_status;
  std::optional<bool> replace_broken;
  const grpc::Status replace_status =
      resolve_replace_broken_text_layer(options, &replace_broken);
  if (!replace_status.ok()) return replace_status;
  std::optional<bool> detect_orientation;
  const grpc::Status orientation_status =
      resolve_rapidocr_detect_orientation(options, &detect_orientation);
  if (!orientation_status.ok()) return orientation_status;
  const grpc::Status preset_enums_status = validate_convert_preset_enums(options, surface);
  if (!preset_enums_status.ok()) return preset_enums_status;
  const grpc::Status unread_status = validate_unread_options(options, surface);
  if (!unread_status.ok()) return unread_status;
  CollectorRules rules;
  const grpc::Status rules_status = resolve_collector_rules(options, surface, &rules);
  if (!rules_status.ok()) return rules_status;
  const grpc::Status pipeline_status = validate_pipeline(options, surface);
  if (!pipeline_status.ok()) return pipeline_status;
  const grpc::Status ocr_engine_status = validate_ocr_engine(options, surface);
  if (!ocr_engine_status.ok()) return ocr_engine_status;
  const grpc::Status table_mode_status = validate_table_mode(options, surface);
  if (!table_mode_status.ok()) return table_mode_status;
  const grpc::Status pdf_backend_status = validate_pdf_backend(options, surface);
  if (!pdf_backend_status.ok()) return pdf_backend_status;
  const grpc::Status picture_engine_status =
      validate_picture_description_engines(options, surface);
  if (!picture_engine_status.ok()) return picture_engine_status;
  const grpc::Status vlm_selection_status = validate_vlm_selection(options, surface);
  if (!vlm_selection_status.ok()) return vlm_selection_status;
  const grpc::Status custom_config_status = validate_custom_configs(options, surface);
  if (!custom_config_status.ok()) return custom_config_status;
  if (options.has_formatting_fallback_mode() &&
      !pipestream::parse::v1::FormattingFallbackMode_IsValid(
          options.formatting_fallback_mode())) {
    return option_rejected(
        "formatting_fallback_mode",
        pipestream::parse::v1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
        std::to_string(static_cast<int>(options.formatting_fallback_mode())),
        surface + ": formatting_fallback_mode is not a known value");
  }
  const grpc::Status heading_status = validate_heading_options(options, surface);
  if (!heading_status.ok()) return heading_status;
  const grpc::Status keying_status = validate_form_field_keying(options, surface);
  if (!keying_status.ok()) return keying_status;
  if (auto preset = resolve_code_formula_preset(options, surface); !preset.has_value()) {
    return preset.error();
  }
  const grpc::Status structure_status =
      validate_structure_request(StructureRequest::from(options), surface);
  if (!structure_status.ok()) return structure_status;
  // COLLECTOR_VLM selects the VLM convert pipeline rather than a fan-out leg.
  // By itself it runs grpc-vlm-convert; mixed with other collectors is rejected.
  bool wants_vlm_collector = false;
  for (const int raw : options.collectors()) {
    if (!pipestream::parse::v1::Collector_IsValid(raw) ||
        raw == pipestream::parse::v1::COLLECTOR_UNSPECIFIED) {
      std::string name = pipestream::parse::v1::Collector_Name(
          static_cast<pipestream::parse::v1::Collector>(raw));
      if (name.empty()) name = std::to_string(raw);
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + " collectors contains invalid value '" + name + "'");
    }
    if (raw == pipestream::parse::v1::COLLECTOR_UNLIMITED_OCR &&
        (options.pipeline() == pipestream::parse::v1::PROCESSING_PIPELINE_NATIVE ||
         options.pipeline() == pipestream::parse::v1::PROCESSING_PIPELINE_VLM)) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": COLLECTOR_UNLIMITED_OCR conflicts with pipeline " +
                              pipestream::parse::v1::ProcessingPipeline_Name(options.pipeline()));
    }
    if (raw == pipestream::parse::v1::COLLECTOR_VLM) wants_vlm_collector = true;
  }
  if (wants_vlm_collector && options.collectors_size() != 1) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + ": COLLECTOR_VLM must be the only collector "
                                  "(it maps to PROCESSING_PIPELINE_VLM)");
  }
  const bool has_chunking_preset = has_chunking_preset_selection(options);
  const bool has_chunking_options = options.chunking_options_case() !=
                                    pipestream::parse::v1::ConvertDocumentOptions::CHUNKING_OPTIONS_NOT_SET;
  if (has_chunking_preset && has_chunking_options) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + ": chunking_preset and chunking_options are mutually exclusive");
  }
  bool wants_chunks = false;
  for (const auto raw : options.to_formats()) {
    if (static_cast<pipestream::parse::v1::OutputFormat>(raw) ==
        pipestream::parse::v1::OUTPUT_FORMAT_CHUNKS) {
      wants_chunks = true;
      break;
    }
  }
  if ((has_chunking_preset || has_chunking_options) && !wants_chunks) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + ": chunking_preset/chunking_options require "
                                  "OUTPUT_FORMAT_CHUNKS in to_formats");
  }
  // The hybrid budget decides every boundary, so ConvertSource checks it
  // exactly like ChunkHybridSource does, before any parse starts.
  if (options.chunking_options_case() ==
      pipestream::parse::v1::ConvertDocumentOptions::kHybridChunking) {
    const grpc::Status hybrid_status = chunking::validate_hybrid_options(options.hybrid_chunking());
    if (!hybrid_status.ok()) {
      return grpc::Status(hybrid_status.error_code(),
                          surface + ": " + hybrid_status.error_message());
    }
  }
  for (const auto raw : options.to_formats()) {
    const auto format = static_cast<pipestream::parse::v1::OutputFormat>(raw);
    if (!renderable(format)) {
      // A value outside the enum has no name; the rejection still identifies
      // it by number.
      std::string name = pipestream::parse::v1::OutputFormat_Name(format);
      if (name.empty()) name = std::to_string(raw);
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + " does not implement output format '" + name + "'");
    }
  }
  for (const auto raw : options.from_formats()) {
    const auto format = static_cast<pipestream::parse::v1::InputFormat>(raw);
    if (format == pipestream::parse::v1::INPUT_FORMAT_UNSPECIFIED ||
        !pipestream::parse::v1::InputFormat_IsValid(raw)) {
      std::string name = pipestream::parse::v1::InputFormat_Name(format);
      if (name.empty()) name = std::to_string(raw);
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + " from_formats contains invalid value '" + name + "'");
    }
  }
  // Docling page_range is an inclusive (start, end) pair; on the wire that is
  // IntSpan (same shape as serve). Unset means the whole document.
  if (options.has_page_range()) {
    const int start = options.page_range().start();
    const int end = options.page_range().end();
    // Reject only inverted spans. Ends above int32 max cannot arrive on the
    // wire (IntSpan is int32); a start below 1 is clamped at apply time to
    // match jobkit normalize_page_range, but an explicit end < start stays
    // INVALID_ARGUMENT so clients see the mistake.
    if (end < start) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + " page_range must be a 1-indexed inclusive span");
    }
    if (std::ranges::find(options.collectors(), pipestream::parse::v1::COLLECTOR_UNLIMITED_OCR) !=
        options.collectors().end()) {
      return grpc::Status(grpc::StatusCode::UNIMPLEMENTED,
                          surface + " page_range is unsupported by COLLECTOR_UNLIMITED_OCR");
    }
  }
  if (options.has_images_scale() && !(options.images_scale() > 0.0)) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + " images_scale must be positive");
  }
  if (options.has_image_export_mode()) {
    switch (options.image_export_mode()) {
      case pipestream::parse::v1::IMAGE_REF_MODE_UNSPECIFIED:
      case pipestream::parse::v1::IMAGE_REF_MODE_EMBEDDED:
      case pipestream::parse::v1::IMAGE_REF_MODE_PLACEHOLDER:
      case pipestream::parse::v1::IMAGE_REF_MODE_REFERENCED:
        break;
      default: {
        std::string name =
            pipestream::parse::v1::ImageRefMode_Name(options.image_export_mode());
        if (name.empty()) name = std::to_string(static_cast<int>(options.image_export_mode()));
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            surface + " does not implement image_export_mode '" + name + "'");
      }
    }
    // docling-core refuses EMBEDDED for the DocLang archive, which keeps
    // its images outside the markup; so does this server, before parsing.
    if (options.image_export_mode() == pipestream::parse::v1::IMAGE_REF_MODE_EMBEDDED &&
        std::find(options.to_formats().begin(), options.to_formats().end(),
                  static_cast<int>(pipestream::parse::v1::OUTPUT_FORMAT_DCLX)) !=
            options.to_formats().end()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": image_export_mode IMAGE_REF_MODE_EMBEDDED is not supported "
                                    "for OUTPUT_FORMAT_DCLX (the archive keeps images outside "
                                    "the markup); use REFERENCED or PLACEHOLDER");
    }
  }
  return validate_document_timeout(options.has_document_timeout(), options.document_timeout(),
                                   surface);
}

}  // namespace grparse
