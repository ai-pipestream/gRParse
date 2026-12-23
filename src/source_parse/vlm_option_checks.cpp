// The checks on the options that name a model or a remote endpoint: the VLM
// pipeline's selection and every custom configuration.

#include "option_checks.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>
#include <grpcpp/grpcpp.h>

#include "grparse/vlm_convert.h"
#include "../source_parse.h"
#include "../vlm_custom_options.h"

namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

// Docling's ChartExtractionOutputFormat string values, the raw form a
// Docling-JSON client sends in output_format_raw.
std::optional<std::string_view> chart_output_format_name(
    pipestream::parse::v1::ChartExtractionOutputFormat format) {
  switch (format) {
    case pipestream::parse::v1::CHART_EXTRACTION_OUTPUT_FORMAT_GRANITE_VISION_CHARTS:
      return "granite_vision_charts";
    case pipestream::parse::v1::CHART_EXTRACTION_OUTPUT_FORMAT_GRANITE_VISION_CHART2CSV:
      return "granite_vision_chart2csv";
    default:
      return std::nullopt;
  }
}

std::optional<pipestream::parse::v1::ChartExtractionOutputFormat> chart_output_format_from_name(
    std::string_view name) {
  if (name == "granite_vision_charts") {
    return pipestream::parse::v1::CHART_EXTRACTION_OUTPUT_FORMAT_GRANITE_VISION_CHARTS;
  }
  if (name == "granite_vision_chart2csv") {
    return pipestream::parse::v1::CHART_EXTRACTION_OUTPUT_FORMAT_GRANITE_VISION_CHART2CSV;
  }
  return std::nullopt;
}

// A VLM model message's response format: the typed field must be a
// member, response_format_raw must be one of docling's names, and the two
// must name the same format when both are set. A format bound for the VLM
// convert leg (`vlm_leg`) must also be one that leg's collector maps; any
// other is refused by field rather than replaced with the preset default.
template <typename Message>
grpc::Status validate_response_format(const Message& message, const std::string& path,
                                      const std::string& surface, bool vlm_leg) {
  namespace parsev1 = pipestream::parse::v1;
  const bool typed = message.has_response_format() &&
                     message.response_format() != parsev1::RESPONSE_FORMAT_UNSPECIFIED;
  if (message.has_response_format() && !parsev1::ResponseFormat_IsValid(message.response_format())) {
    return option_rejected(path + ".response_format",
                           parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                           std::to_string(static_cast<int>(message.response_format())),
                           surface + ": " + path + ".response_format is not a known ResponseFormat");
  }
  if (message.has_response_format_raw()) {
    const auto named = response_format_from_name(message.response_format_raw());
    if (!named.has_value()) {
      return option_rejected(path + ".response_format_raw",
                             parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                             message.response_format_raw(),
                             surface + ": " + path + ".response_format_raw '" +
                                 message.response_format_raw() +
                                 "' is not a docling ResponseFormat value");
    }
    if (typed && *named != message.response_format()) {
      return option_rejected(path + ".response_format_raw",
                             parsev1::OPTION_REJECTION_REASON_CONFLICT,
                             message.response_format_raw(),
                             surface + ": " + path + ".response_format and " + path +
                                 ".response_format_raw disagree");
    }
  }
  if (!vlm_leg) return grpc::Status::OK;
  const auto format = named_response_format(message);
  if (format.has_value() && !vlm_collector_response_format(*format).has_value()) {
    const std::string name(response_format_name(*format).value_or(""));
    return option_rejected(typed ? path + ".response_format" : path + ".response_format_raw",
                           parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED, name,
                           surface + ": " + path + " response format '" + name +
                               "' is not one the VLM convert collector maps");
  }
  return grpc::Status::OK;
}

}  // namespace

grpc::Status validate_remote_services(const pipestream::parse::v1::ConvertDocumentOptions& options,
                                      const CollectorEndpoints* collectors,
                                      const std::string& surface) {
  if (collectors != nullptr && collectors->remote_services_enabled()) return grpc::Status::OK;
  const auto refused = [&surface](const std::string& field) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                        surface + ": " + field +
                            " names a remote service, which this server does not call on a "
                            "request's behalf unless GRPARSE_ENABLE_REMOTE_SERVICES=on");
  };
  if (options.has_picture_description_api() && !options.picture_description_api().url().empty()) {
    return refused("picture_description_api.url");
  }
  if (options.has_vlm_pipeline_model_api()) {
    const std::string& url = options.vlm_pipeline_model_api().url();
    if (url.starts_with("http://") || url.starts_with("https://")) {
      return refused("vlm_pipeline_model_api.url");
    }
  }
  return grpc::Status::OK;
}

grpc::Status validate_vlm_selection(const pipestream::parse::v1::ConvertDocumentOptions& options,
                                    const std::string& surface) {
  int engines = 0;
  if (options.has_vlm_pipeline_model() &&
      options.vlm_pipeline_model() != pipestream::parse::v1::VLM_MODEL_TYPE_UNSPECIFIED) {
    ++engines;
  }
  if (options.has_vlm_pipeline_model_local()) {
    ++engines;
  }
  if (options.has_vlm_pipeline_model_api()) {
    ++engines;
  }
  // The typed preset (field 77) and its raw id (field 30) are one
  // selection; validate_vlm_pipeline_preset makes them agree.
  if ((options.has_vlm_pipeline_preset() && !options.vlm_pipeline_preset().empty()) ||
      options.has_vlm_pipeline_preset_enum()) {
    ++engines;
  }
  if (engines > 1) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + ": vlm_pipeline_model, vlm_pipeline_model_local, "
                                  "vlm_pipeline_model_api, and vlm_pipeline_preset "
                                  "(or vlm_pipeline_preset_enum) are mutually exclusive");
  }
  if (auto s = grparse::validate_vlm_pipeline_preset(options, surface); !s.ok()) {
    return s;
  }
  if (options.has_vlm_pipeline_model() &&
      !pipestream::parse::v1::VlmModelType_IsValid(options.vlm_pipeline_model())) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + " vlm_pipeline_model value is not a known VlmModelType");
  }
  if (options.has_vlm_pipeline_model_local()) {
    const auto& local = options.vlm_pipeline_model_local();
    if (!local.has_repo_id() || local.repo_id().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": vlm_pipeline_model_local.repo_id is required");
    }
  }
  if (options.has_vlm_pipeline_model_api()) {
    const auto& api = options.vlm_pipeline_model_api();
    if (!api.has_url() || api.url().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": vlm_pipeline_model_api.url is required");
    }
    if (api.has_timeout() && api.timeout() <= 0.0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": vlm_pipeline_model_api.timeout must be positive");
    }
    if (api.has_concurrency() && api.concurrency() < 1) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": vlm_pipeline_model_api.concurrency must be >= 1");
    }
    if (auto s = validate_response_format(api, "vlm_pipeline_model_api", surface, true); !s.ok()) {
      return s;
    }
  }
  if (options.has_vlm_pipeline_model_local()) {
    if (auto s = validate_response_format(options.vlm_pipeline_model_local(),
                                          "vlm_pipeline_model_local", surface, true);
        !s.ok()) {
      return s;
    }
  }
  return grpc::Status::OK;
}

grpc::Status validate_custom_configs(const pipestream::parse::v1::ConvertDocumentOptions& options,
                                     const std::string& surface) {
  const auto scalar_number =
      [](const pipestream::parse::v1::ScalarValue& value) -> std::optional<double> {
    if (value.has_double_value()) return value.double_value();
    if (value.has_int_value()) return static_cast<double>(value.int_value());
    if (value.has_uint_value()) return static_cast<double>(value.uint_value());
    return std::nullopt;
  };
  const auto require_engine = [&](const pipestream::parse::v1::BaseVlmEngineOptions& engine,
                                  const char* name) -> grpc::Status {
    namespace parsev1 = pipestream::parse::v1;
    const parsev1::VlmEngineType engine_type = engine.engine_type();
    if (engine_type == parsev1::VLM_ENGINE_TYPE_UNSPECIFIED) {
      return option_rejected(std::string(name) + ".engine_options.engine_type",
                             parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                             "VLM_ENGINE_TYPE_UNSPECIFIED",
                             surface + ": " + std::string(name) +
                                 ".engine_options.engine_type is required "
                                 "(VLM_ENGINE_TYPE_UNSPECIFIED names no engine)");
    }
    if (engine.has_trust_remote_code()) {
      const std::string path = std::string(name) + ".engine_options.trust_remote_code";
      const std::string raw = engine.trust_remote_code() ? "true" : "false";
      const bool api = engine_type == parsev1::VLM_ENGINE_TYPE_API ||
                       engine_type == parsev1::VLM_ENGINE_TYPE_API_OLLAMA ||
                       engine_type == parsev1::VLM_ENGINE_TYPE_API_LMSTUDIO ||
                       engine_type == parsev1::VLM_ENGINE_TYPE_API_OPENAI;
      if (api) {
        return option_rejected(path, parsev1::OPTION_REJECTION_REASON_CONFLICT, raw,
                               surface + ": " + path + " is an inline-engine setting; " +
                                   parsev1::VlmEngineType_Name(engine_type) +
                                   " runs no model-repository code");
      }
      if (engine.trust_remote_code()) {
        return option_rejected(path, parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED, raw,
                               surface + ": " + path +
                                   " = true is not implemented; no gRParse leg runs "
                                   "model-repository code");
      }
    }
    return grpc::Status::OK;
  };
  const auto require_model_spec = [&](const pipestream::parse::v1::VlmModelSpec& spec,
                                      const char* name) -> grpc::Status {
    if (spec.name().empty() || spec.default_repo_id().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": " + std::string(name) +
                              ".model_spec requires name and default_repo_id");
    }
    if (const auto dtype = validate_engine_overrides(spec, std::string(name) + ".model_spec",
                                                    surface);
        !dtype.ok()) {
      return dtype;
    }
    // Only the VLM pipeline's spec format reaches a collector that reads
    // it; the enrich legs' specs are checked for a known, agreeing value.
    return validate_response_format(spec, std::string(name) + ".model_spec", surface,
                                    std::string_view(name) == "vlm_pipeline_custom_config");
  };

  if (options.has_vlm_pipeline_custom_config()) {
    const auto& cfg = options.vlm_pipeline_custom_config();
    if (auto s = require_engine(cfg.engine_options(), "vlm_pipeline_custom_config");
        !s.ok()) {
      return s;
    }
    if (auto s = require_model_spec(cfg.model_spec(), "vlm_pipeline_custom_config"); !s.ok()) {
      return s;
    }
    // The convert peer has no equivalent for these generation, engine,
    // batching, or text-merging controls. Presence matters, including an
    // explicitly supplied zero, false, or empty optional string.
    const auto require_supported_fields = [&](const google::protobuf::Message& message,
                                              const std::string& path,
                                              std::initializer_list<std::string_view> supported) {
      std::vector<const google::protobuf::FieldDescriptor*> fields;
      message.GetReflection()->ListFields(message, &fields);
      for (const auto* field : fields) {
        if (std::find(supported.begin(), supported.end(), field->name()) == supported.end()) {
          return grpc::Status(grpc::StatusCode::UNIMPLEMENTED,
                              surface + ": " + path + "." + std::string(field->name()) +
                                  " is not implemented by the VLM convert path");
        }
      }
      return grpc::Status::OK;
    };
    if (cfg.has_nemotron_parse()) {
      const std::string path = "vlm_pipeline_custom_config.nemotron_parse";
      if (auto s = validate_nemotron_parse(cfg.nemotron_parse(), path, surface); !s.ok()) {
        return s;
      }
    }
    if (cfg.has_doclang()) {
      if (auto s = validate_doclang(cfg.doclang(), "vlm_pipeline_custom_config.doclang",
                                    named_response_format(cfg.model_spec()), surface);
          !s.ok()) {
        return s;
      }
    }
    if (auto s = require_supported_fields(cfg, "vlm_pipeline_custom_config",
                                         {"engine_options", "model_spec", "scale",
                                          "nemotron_parse", "doclang"}); !s.ok()) {
      return s;
    }
    if (auto s = require_supported_fields(cfg.model_spec(), "vlm_pipeline_custom_config.model_spec",
                                         {"name", "default_repo_id", "prompt", "response_format",
                                          "response_format_raw", "trust_remote_code"}); !s.ok()) {
      return s;
    }
    if (cfg.model_spec().trust_remote_code()) {
      return grpc::Status(grpc::StatusCode::UNIMPLEMENTED,
                          surface + ": vlm_pipeline_custom_config.model_spec.trust_remote_code"
                                    " = true is not implemented; no gRParse leg runs"
                                    " model-repository code");
    }
  }
  if (options.has_picture_description_custom_config()) {
    const auto& cfg = options.picture_description_custom_config();
    if (auto s =
            require_engine(cfg.engine_options(), "picture_description_custom_config");
        !s.ok()) {
      return s;
    }
    if (auto s = require_model_spec(cfg.model_spec(), "picture_description_custom_config");
        !s.ok()) {
      return s;
    }
    if (cfg.has_classification_min_confidence() &&
        (cfg.classification_min_confidence() < 0.0 || cfg.classification_min_confidence() > 1.0)) {
      return grpc::Status(
          grpc::StatusCode::INVALID_ARGUMENT,
          surface +
              ": picture_description_custom_config.classification_min_confidence must be in [0, 1]");
    }
  }
  if (options.has_code_formula_custom_config()) {
    const auto& cfg = options.code_formula_custom_config();
    if (auto s = require_engine(cfg.engine_options(), "code_formula_custom_config");
        !s.ok()) {
      return s;
    }
    if (auto s = require_model_spec(cfg.model_spec(), "code_formula_custom_config"); !s.ok()) {
      return s;
    }
    if (cfg.has_expansion_factor() &&
        (!std::isfinite(cfg.expansion_factor()) || cfg.expansion_factor() < 0.0)) {
      return option_rejected("code_formula_custom_config.expansion_factor",
                             pipestream::parse::v1::OPTION_REJECTION_REASON_OUT_OF_RANGE,
                             std::format("{}", cfg.expansion_factor()),
                             surface + ": code_formula_custom_config.expansion_factor must be "
                                       "finite and >= 0");
    }
  }

  // Open ScalarValue maps: soft-validate well-known keys when present
  // (validate_unread_options turns down the ocr_custom_config keys).
  if (auto it = options.picture_classification_custom_config().find("threshold");
      it != options.picture_classification_custom_config().end()) {
    const auto number = scalar_number(it->second);
    if (!number.has_value() || *number < 0.0 || *number > 1.0) {
      return grpc::Status(
          grpc::StatusCode::INVALID_ARGUMENT,
          surface + ": picture_classification_custom_config.threshold must be in [0, 1]");
    }
  }
  (void)options.table_structure_custom_config();
  (void)options.layout_custom_config();

  const bool has_chart_preset =
      options.has_chart_extraction_preset() || options.has_chart_extraction_preset_enum();
  const bool has_chart_config = options.has_chart_extraction_custom_config();
  if (has_chart_preset && has_chart_config) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + ": chart_extraction_preset and "
                                  "chart_extraction_custom_config are mutually exclusive");
  }
  if (options.has_chart_extraction_preset() && options.chart_extraction_preset().empty() &&
      !options.has_chart_extraction_preset_enum()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + ": chart_extraction_preset is empty");
  }
  if (has_chart_config) {
    const auto& cfg = options.chart_extraction_custom_config();
    if (auto s = require_engine(cfg.engine_options(),
                                "chart_extraction_custom_config");
        !s.ok()) {
      return s;
    }
    if (!pipestream::parse::v1::VlmEngineType_IsValid(cfg.engine_options().engine_type())) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": chart_extraction_custom_config.engine_options."
                                    "engine_type is not a known engine");
    }
    if (auto s = require_model_spec(cfg.model_spec(), "chart_extraction_custom_config");
        !s.ok()) {
      return s;
    }
    if (cfg.has_scale() && !(std::isfinite(cfg.scale()) && cfg.scale() > 0.0)) {
      return option_rejected("chart_extraction_custom_config.scale",
                             pipestream::parse::v1::OPTION_REJECTION_REASON_OUT_OF_RANGE,
                             std::format("{}", cfg.scale()),
                             surface + ": chart_extraction_custom_config.scale must be > 0");
    }
    // Docling's ChartExtractionVlmEngineOptions validator: the three
    // outputs are independent, but at least one must be on. All three, and
    // the natural-language prompt switch, travel to grpc-enrich.
    const bool chart2csv = !cfg.has_chart2csv() || cfg.chart2csv();
    const bool chart2summary = cfg.has_chart2summary() && cfg.chart2summary();
    const bool chart2code = cfg.has_chart2code() && cfg.chart2code();
    if (!chart2csv && !chart2summary && !chart2code) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": chart_extraction_custom_config: at least one of "
                                    "chart2csv, chart2summary, or chart2code must be true");
    }
    if (cfg.has_output_format()) {
      const auto format = cfg.output_format();
      if (format == pipestream::parse::v1::CHART_EXTRACTION_OUTPUT_FORMAT_UNSPECIFIED &&
          cfg.output_format_raw().empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            surface + ": chart_extraction_custom_config.output_format "
                                      "is unspecified");
      }
      if (format != pipestream::parse::v1::CHART_EXTRACTION_OUTPUT_FORMAT_UNSPECIFIED &&
          !chart_output_format_name(format).has_value()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            surface + ": chart_extraction_custom_config.output_format "
                                      "is not a known format");
      }
      if (!cfg.output_format_raw().empty() &&
          (format == pipestream::parse::v1::CHART_EXTRACTION_OUTPUT_FORMAT_UNSPECIFIED
               ? !chart_output_format_from_name(cfg.output_format_raw()).has_value()
               : cfg.output_format_raw() != *chart_output_format_name(format))) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            surface + ": chart_extraction_custom_config.output_format and "
                                      "output_format_raw disagree");
      }
    } else if (!cfg.output_format_raw().empty() &&
               !chart_output_format_from_name(cfg.output_format_raw()).has_value()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": chart_extraction_custom_config.output_format_raw "
                                    "is not a known format");
    }
    // Docling's validator: the granite_vision_v3_3 Chart2CSV contract
    // produces CSV only.
    const auto resolved_format =
        cfg.has_output_format() &&
                cfg.output_format() !=
                    pipestream::parse::v1::CHART_EXTRACTION_OUTPUT_FORMAT_UNSPECIFIED
            ? std::optional(cfg.output_format())
            : chart_output_format_from_name(cfg.output_format_raw());
    if (resolved_format ==
            pipestream::parse::v1::CHART_EXTRACTION_OUTPUT_FORMAT_GRANITE_VISION_CHART2CSV &&
        (!chart2csv || chart2summary || chart2code)) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": chart_extraction_custom_config.output_format "
                                    "GRANITE_VISION_CHART2CSV supports CSV output only");
    }
  }
  if (options.has_caption_placement()) {
    switch (options.caption_placement()) {
      case pipestream::parse::v1::CAPTION_PLACEMENT_STANDARD:
      case pipestream::parse::v1::CAPTION_PLACEMENT_LAYOUT:
        break;
      default:
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            surface + ": caption_placement is unspecified or unknown");
    }
  }
  return grpc::Status::OK;
}

}  // namespace grparse
