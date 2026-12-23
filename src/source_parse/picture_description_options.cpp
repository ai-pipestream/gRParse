// The picture-description options: their checks, and the call and the model
// they resolve to for the enrich service.

#include "../source_parse.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <expected>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "grparse/chart_derender.h"
#include "../preset_options.h"
#include "option_checks.h"

namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

// A ScalarValue as a number, when it holds one.
std::optional<double> scalar_number(const pipestream::parse::v1::ScalarValue& value) {
  if (value.has_double_value()) return value.double_value();
  if (value.has_int_value()) return static_cast<double>(value.int_value());
  if (value.has_uint_value()) return static_cast<double>(value.uint_value());
  return std::nullopt;
}

// The picture_description_api.params names grpc-enrich has a typed field
// for; max_completion_tokens is OpenAI's newer name for max_tokens.
constexpr std::string_view kTypedGenerationParams[] = {
    "max_completion_tokens", "max_tokens", "model", "seed", "temperature", "top_p"};

// Sets the typed generation param `name` from `value`, or returns why the
// value is refused (the text after "picture_description_api.").
std::optional<std::string> set_generation_param(
    const std::string& name, const pipestream::parse::v1::ScalarValue& value,
    ai::pipestream::enrich::v1::VlmGenerationParams* params) {
  const std::optional<double> number = scalar_number(value);
  constexpr auto kMaxTokens = std::numeric_limits<uint32_t>::max();
  if (name == "model") {
    if (!value.has_string_value() || value.string_value().empty()) {
      return "params.model must be a non-empty string";
    }
    params->set_model(value.string_value());
  } else if (name == "max_tokens" || name == "max_completion_tokens") {
    const bool whole =
        (value.has_int_value() && value.int_value() > 0 && value.int_value() <= kMaxTokens) ||
        (value.has_uint_value() && value.uint_value() > 0 && value.uint_value() <= kMaxTokens);
    if (!whole) return "params." + name + " must be a positive integer";
    params->set_max_tokens(static_cast<uint32_t>(*number));
  } else if (name == "temperature") {
    if (!number.has_value() || !std::isfinite(*number) || *number < 0.0) {
      return "params.temperature must be a finite number, not negative";
    }
    params->set_temperature(*number);
  } else if (name == "top_p") {
    if (!number.has_value() || !(*number >= 0.0 && *number <= 1.0)) {
      return "params.top_p must be a number between 0 and 1";
    }
    params->set_top_p(*number);
  } else if (value.has_int_value()) {
    params->set_seed(value.int_value());
  } else if (value.has_uint_value() &&
             value.uint_value() <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    params->set_seed(static_cast<int64_t>(value.uint_value()));
  } else {
    return "params.seed must be an integer";
  }
  return std::nullopt;
}

// The params map is a free-form dict; only the names grpc-enrich has a
// typed field for travel, visited in name order so the refusal of an
// unknown one is deterministic. No params send no message.
std::expected<std::optional<ai::pipestream::enrich::v1::VlmGenerationParams>, grpc::Status>
generation_params(const pipestream::parse::v1::PictureDescriptionApi& api,
                  const std::string& surface) {
  const auto invalid = [&surface](const std::string& what) {
    return std::unexpected(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                        surface + ": picture_description_api." + what));
  };
  std::vector<std::string> names;
  for (const auto& entry : api.params()) names.push_back(entry.first);
  if (names.empty()) return std::nullopt;
  std::ranges::sort(names);
  ai::pipestream::enrich::v1::VlmGenerationParams params;
  std::optional<std::string> token_cap_name;
  for (const std::string& name : names) {
    if (std::ranges::find(kTypedGenerationParams, name) == std::end(kTypedGenerationParams)) {
      return std::unexpected(grpc::Status(
          grpc::StatusCode::INVALID_ARGUMENT,
          surface + " does not implement option 'picture_description_api.params." + name + "'"));
    }
    if (name == "max_tokens" || name == "max_completion_tokens") {
      // The two names are one generation cap; a request naming both is
      // ambiguous.
      if (token_cap_name.has_value()) {
        return invalid("params." + *token_cap_name + " and params." + name +
                       " are the same generation cap; set one");
      }
      token_cap_name = name;
    }
    if (auto refused = set_generation_param(name, api.params().at(name), &params)) {
      return invalid(*refused);
    }
  }
  return params;
}

// Why a header cannot go to the endpoint as it is, naming the header and
// never its value (a header value is a credential); nothing when it can.
std::optional<std::string> header_refusal(const std::string& name, const std::string& lowered,
                                          const std::string& value) {
  const auto token_char = [](unsigned char c) {
    return std::isalnum(c) != 0 || std::string_view("!#$%&'*+-.^_`|~").contains(c);
  };
  if (name.empty() || !std::ranges::all_of(name, token_char)) {
    return "headers name '" + name + "' is not an HTTP header name";
  }
  static constexpr std::string_view kReserved[] = {
      "host",       "content-type", "content-length", "expect",           "connection",
      "keep-alive", "te",           "trailer",        "transfer-encoding", "upgrade"};
  if (std::ranges::find(kReserved, lowered) != std::end(kReserved) ||
      lowered.starts_with("proxy-")) {
    return "headers '" + name + "' is set by the HTTP client, not the request";
  }
  if (std::ranges::any_of(value, [](unsigned char c) {
        return (c < 0x20 && c != '\t') || c == 0x7f;
      })) {
    return "headers '" + name + "' value holds a control character";
  }
  return std::nullopt;
}

// The headers as VlmHeader entries in name order. HTTP names are case
// insensitive, so two map keys differing only in case would send the one
// header twice; that is refused naming both.
std::expected<std::vector<ai::pipestream::enrich::v1::VlmHeader>, grpc::Status> vlm_headers(
    const pipestream::parse::v1::PictureDescriptionApi& api, const std::string& surface) {
  const auto invalid = [&surface](const std::string& what) {
    return std::unexpected(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                        surface + ": picture_description_api." + what));
  };
  std::vector<std::string> names;
  for (const auto& entry : api.headers()) names.push_back(entry.first);
  std::ranges::sort(names);
  std::vector<ai::pipestream::enrich::v1::VlmHeader> headers;
  std::map<std::string, std::string> seen;
  for (const std::string& name : names) {
    std::string lowered = name;
    std::ranges::transform(lowered, lowered.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string& value = api.headers().at(name);
    if (auto refused = header_refusal(name, lowered, value)) return invalid(*refused);
    const auto [earlier, inserted] = seen.try_emplace(lowered, name);
    if (!inserted) {
      return invalid("headers '" + earlier->second + "' and '" + name +
                     "' name the same header; set one");
    }
    ai::pipestream::enrich::v1::VlmHeader& header = headers.emplace_back();
    header.set_name(name);
    header.set_value(value);
  }
  return headers;
}

}  // namespace

grpc::Status validate_picture_description_engines(
    const pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface) {
  if (options.has_picture_description_local() && options.has_picture_description_api()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        surface + ": picture_description_local and "
                                  "picture_description_api are mutually exclusive");
  }
  if (options.has_picture_description_local()) {
    const auto& local = options.picture_description_local();
    if (local.repo_id().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": picture_description_local.repo_id is required");
    }
  }
  if (options.has_picture_description_api()) {
    const auto& api = options.picture_description_api();
    if (api.url().empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": picture_description_api.url is required");
    }
    if (api.has_timeout() && api.timeout() <= 0.0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": picture_description_api.timeout must be positive");
    }
    if (api.has_concurrency() && api.concurrency() < 1) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          surface + ": picture_description_api.concurrency must be >= 1");
    }
    if (auto call = picture_description_call(api, surface); !call.has_value()) {
      return call.error();
    }
  }
  return grpc::Status::OK;
}

std::expected<PictureDescriptionCall, grpc::Status> picture_description_call(
    const pipestream::parse::v1::PictureDescriptionApi& api, const std::string& surface) {
  PictureDescriptionCall call;
  if (api.has_prompt()) call.prompt = api.prompt();
  auto params = generation_params(api, surface);
  if (!params.has_value()) return std::unexpected(params.error());
  call.params = std::move(*params);
  auto headers = vlm_headers(api, surface);
  if (!headers.has_value()) return std::unexpected(headers.error());
  call.headers = std::move(*headers);
  return call;
}

std::string picture_description_repo_id(
    const pipestream::parse::v1::ConvertDocumentOptions& options) {
  if (options.has_picture_description_local()) return options.picture_description_local().repo_id();
  if (const std::string preset = resolved_picture_description_preset(options); !preset.empty()) {
    return preset;
  }
  if (options.has_picture_description_custom_config()) {
    return options.picture_description_custom_config().model_spec().default_repo_id();
  }
  return "";
}

std::expected<PictureDescriptionCall, grpc::Status> request_picture_description_call(
    const pipestream::parse::v1::ConvertDocumentOptions& options,
    const std::optional<ChartExtractionPreset>& chart_extraction, const std::string& surface) {
  if (!options.has_picture_description_api()) {
    PictureDescriptionCall call;
    if (options.has_picture_description_custom_config()) {
      const auto& cfg = options.picture_description_custom_config();
      if (cfg.has_prompt()) {
        call.prompt = cfg.prompt();
      } else if (cfg.model_spec().has_prompt()) {
        call.prompt = cfg.model_spec().prompt();
      }
    }
    return call;
  }
  const auto& api = options.picture_description_api();
  auto call = picture_description_call(api, surface);
  if (!call.has_value() || call->headers.empty()) return call;
  // grpc-enrich sends vlm_headers on every call to a per-request endpoint
  // of the job, chart_extraction.vlm_endpoint included; the caller's
  // headers are for its own endpoint only. The chart leg runs unless the
  // request turned it off (see derender_charts_if_configured).
  const bool charts_run = !options.has_do_chart_extraction() || options.do_chart_extraction();
  if (charts_run && chart_extraction.has_value() && !chart_extraction->vlm_endpoint.empty() &&
      chart_extraction->vlm_endpoint != api.url()) {
    return std::unexpected(grpc::Status(
        grpc::StatusCode::INVALID_ARGUMENT,
        surface + ": picture_description_api.headers would also go to the endpoint of chart "
                  "extraction preset '" + chart_extraction->id +
            "'; drop the headers or set do_chart_extraction to false"));
  }
  return call;
}

}  // namespace grparse
