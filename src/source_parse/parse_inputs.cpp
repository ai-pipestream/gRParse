#include "parse_inputs.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_field.h>

#include "grparse/chart_derender.h"
#include "grparse/document_passwords.h"
#include "../parse_support.h"
#include "../source_parse.h"

namespace fs = std::filesystem;
namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

// Docling PictureClassificationLabel → figure-classifier class_name strings.
std::string classification_class_name(pipestream::parse::v1::PictureClassificationLabel label) {
  switch (label) {
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_BAR_CHART: return "bar_chart";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_BOX_PLOT: return "box_plot";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_FLOW_CHART: return "flow_chart";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_LINE_CHART: return "line_chart";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_PIE_CHART: return "pie_chart";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_SCATTER_PLOT: return "scatter_plot";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_TABLE: return "table";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_OTHER_CHART: return "other_chart";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_FULL_PAGE_IMAGE:
      return "full_page_image";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_PAGE_THUMBNAIL:
      return "page_thumbnail";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_PHOTOGRAPH: return "photograph";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_CHEMISTRY_STRUCTURE:
      return "chemistry_structure";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_BAR_CODE: return "bar_code";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_ICON: return "icon";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_LOGO: return "logo";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_QR_CODE: return "qr_code";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_SIGNATURE: return "signature";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_STAMP: return "stamp";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_ENGINEERING_DRAWING:
      return "engineering_drawing";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_SCREENSHOT_FROM_COMPUTER:
      return "screenshot_from_computer";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_SCREENSHOT_FROM_MANUAL:
      return "screenshot_from_manual";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_GEOGRAPHICAL_MAP:
      return "geographical_map";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_TOPOGRAPHICAL_MAP:
      return "topographical_map";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_CALENDAR: return "calendar";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_CROSSWORD_PUZZLE:
      return "crossword_puzzle";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_MUSIC: return "music";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_OTHER: return "other";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_CAD_DRAWING: return "cad_drawing";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_ELECTRICAL_DIAGRAM:
      return "electrical_diagram";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_GEOGRAPHIC_MAP: return "map";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_HEATMAP: return "heatmap";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_MARKUSH_STRUCTURE:
      return "chemistry_markush_structure";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_MOLECULAR_STRUCTURE:
      return "chemistry_molecular_structure";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_NATURAL_IMAGE: return "natural_image";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_PICTURE_GROUP: return "picture_group";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_REMOTE_SENSING: return "remote_sensing";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_SCATTER_CHART: return "scatter_chart";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_SCREENSHOT: return "screenshot";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_STACKED_BAR_CHART:
      return "stacked_bar_chart";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_STRATIGRAPHIC_CHART:
      return "stratigraphic_chart";
    case pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_UNSPECIFIED:
    default:
      return std::string();
  }
}

std::vector<std::string> classification_class_names(
    const google::protobuf::RepeatedField<int>& labels) {
  std::vector<std::string> names;
  for (const int raw : labels) {
    const auto label = static_cast<pipestream::parse::v1::PictureClassificationLabel>(raw);
    std::string name = classification_class_name(label);
    if (!name.empty()) names.push_back(std::move(name));
  }
  return names;
}

}  // namespace

ParseInputs parse_inputs(const ParseCall& call,
                         const pipestream::parse::v1::ConvertDocumentRequest& request,
                         const PageScheduler& scheduler,
                         const std::shared_ptr<CollectorEndpoints>& collectors,
                         std::shared_ptr<const std::string> bytes,
                         const fs::path& requested_name, std::string content_type,
                         std::optional<ChartExtractionPreset> chart_extraction,
                         PictureDescriptionCall picture_description_call,
                         const DocumentPasswords& passwords) {
  const auto& options = request.options();
  ParseInputs inputs;
  inputs.call = call;
  inputs.endpoints = collectors;
  inputs.bytes = std::move(bytes);
  // validate_options already refused rules that do not resolve.
  auto rules = std::make_shared<CollectorRules>();
  static_cast<void>(resolve_collector_rules(options, std::string(), rules.get()));
  // The office leg opens an encrypted document itself, so the candidates
  // ride its rules; the CV path's PDF source gets them through the tuning.
  rules->passwords = passwords;
  inputs.collector_rules = std::move(rules);
  inputs.filename = requested_name;
  static std::atomic<uint64_t> call_sequence{0};
  inputs.document_id = requested_name.string() + "#" +
                       std::to_string(call_sequence.fetch_add(1, std::memory_order_relaxed) + 1);
  inputs.content_type = std::move(content_type);
  inputs.tuning = ocr_tuning_from_options(options);
  if (options.has_do_chart_extraction()) {
    inputs.do_chart_extraction = options.do_chart_extraction();
  }
  if (options.has_do_picture_description()) {
    inputs.do_picture_description = options.do_picture_description();
  }
  if (options.has_do_code_enrichment()) {
    inputs.do_code_enrichment = options.do_code_enrichment();
  }
  if (options.has_do_formula_enrichment()) {
    inputs.do_formula_enrichment = options.do_formula_enrichment();
  }
  if (options.has_picture_description_area_threshold()) {
    inputs.picture_description_area_threshold = options.picture_description_area_threshold();
  }
  inputs.picture_description_preset = picture_description_repo_id(options);
  if (auto preset = resolve_code_formula_preset(options, "parse"); preset.has_value()) {
    inputs.code_formula_preset = *preset;
  }
  if (options.has_code_formula_custom_config()) {
    const auto& code_formula = options.code_formula_custom_config();
    if (code_formula.has_expansion_factor()) {
      inputs.code_formula_expansion_factor = code_formula.expansion_factor();
    }
    if (code_formula.has_stop_on_repetition()) {
      inputs.code_formula_stop_on_repetition = code_formula.stop_on_repetition();
    }
  }
  inputs.chart_extraction = std::move(chart_extraction);
  inputs.picture_description_call = std::move(picture_description_call);
  if (options.has_picture_description_local()) {
    // repo_id is the enrich raw preset name; presence of local does not force
    // do_picture_description — the Convert bool still gates the job.
    const auto& local = options.picture_description_local();
    inputs.picture_description_allow = classification_class_names(local.classification_allow());
    inputs.picture_description_deny = classification_class_names(local.classification_deny());
    if (local.has_classification_min_confidence()) {
      inputs.picture_description_min_confidence = local.classification_min_confidence();
    }
  }
  if (options.has_picture_description_api()) {
    const auto& api = options.picture_description_api();
    inputs.picture_description_vlm_endpoint = api.url();
    if (api.has_concurrency()) {
      inputs.enrich_concurrency = static_cast<uint32_t>(api.concurrency());
    }
    if (api.has_timeout()) {
      inputs.enrich_timeout = std::chrono::milliseconds(
          static_cast<int64_t>(std::ceil(api.timeout() * 1000.0)));
    }
    inputs.picture_description_allow = classification_class_names(api.classification_allow());
    inputs.picture_description_deny = classification_class_names(api.classification_deny());
    if (api.has_classification_min_confidence()) {
      inputs.picture_description_min_confidence = api.classification_min_confidence();
    }
  }
  if (auto it = options.picture_classification_custom_config().find("threshold");
      it != options.picture_classification_custom_config().end() &&
      inputs.picture_description_min_confidence <= 0.0) {
    if (it->second.has_double_value()) {
      inputs.picture_description_min_confidence = it->second.double_value();
    } else if (it->second.has_int_value()) {
      inputs.picture_description_min_confidence = static_cast<double>(it->second.int_value());
    }
  }
  if (options.has_picture_description_custom_config()) {
    const auto& cfg = options.picture_description_custom_config();
    if (inputs.picture_description_allow.empty()) {
      inputs.picture_description_allow = classification_class_names(cfg.classification_allow());
    }
    if (inputs.picture_description_deny.empty()) {
      inputs.picture_description_deny = classification_class_names(cfg.classification_deny());
    }
    if (cfg.has_classification_min_confidence() &&
        inputs.picture_description_min_confidence <= 0.0) {
      inputs.picture_description_min_confidence = cfg.classification_min_confidence();
    }
  }
  // Neither ocr_lang nor ocr_custom_config.lang selects a model: the one
  // installed RapidOCR set reads Chinese and English, and
  // validate_unread_options turns down any other ocr_lang value by name.
  // Every dialed leg inherits this call's own ceiling, so no collector is
  // waited on past the patience of the client that asked for the parse. A
  // call with no deadline yields time_point::max(), which leaves each leg on
  // its own static cap exactly as before. document_timeout (seconds) further
  // caps that ceiling when set — parity with Docling Convert options.
  inputs.inbound_deadline = deadline_with_document_timeout(
      call.deadline(), options.has_document_timeout(), options.document_timeout());
  inputs.tuning.deadline = inputs.inbound_deadline;
  inputs.tuning.passwords = passwords;
  // A collector-folded PDF never rasterized; when previews are on, it gets
  // them rendered so the shell has a page to paint the boxes on. The request
  // decides when it says; the server setting otherwise.
  if (options.has_include_page_images()) {
    inputs.tuning.capture_page_images = options.include_page_images();
    inputs.previews = options.include_page_images();
  } else {
    inputs.previews = scheduler.captures_page_images();
  }
  inputs.native_pipeline =
      options.has_pipeline() &&
      options.pipeline() == pipestream::parse::v1::PROCESSING_PIPELINE_NATIVE;
  const bool vlm_collector =
      options.collectors_size() == 1 &&
      options.collectors(0) == pipestream::parse::v1::COLLECTOR_VLM;
  inputs.vlm_pipeline =
      (options.has_pipeline() &&
       options.pipeline() == pipestream::parse::v1::PROCESSING_PIPELINE_VLM) ||
      vlm_collector;
  inputs.heading = heading_options_from(options);
  return inputs;
}

}  // namespace grparse
