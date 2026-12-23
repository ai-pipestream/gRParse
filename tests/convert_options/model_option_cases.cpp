// The options that name a model: charts, picture description, the VLM
// pipeline and their custom configurations.

#include "cases.h"
#include "common.h"

#include <optional>
#include <string>
#include <utility>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>
#include <grpcpp/grpcpp.h>

#include "grparse/chart_extraction_policy.h"
#include "grparse/vlm_convert.h"
#include "../../src/source_parse.h"
#include "support/check.h"

namespace convert_options_test {

namespace {

void require_code(const grpc::Status& status, grpc::StatusCode code, const std::string& fragment) {
  require_equal(static_cast<int>(status.error_code()), static_cast<int>(code),
                "unexpected status code: " + status.error_message());
  require(status.error_message().contains(fragment), status.error_message());
}

}  // namespace

// The server-side chart policy as a Convert request meets it: preset names
// resolve through the registry, custom configs need the admin switch, and
// both obey the engine allow list.
void verify_chart_policy_resolution() {
  const grparse::ChartExtractionPolicy shipped = grparse::default_chart_extraction_policy();
  {
    // Nothing named: the default preset, so the env opt-in leg keeps running.
    parsev1::ConvertDocumentOptions options;
    const auto resolved = grparse::resolve_chart_extraction(options, shipped, kSurface);
    require(resolved.has_value() && resolved->has_value(), "unset resolves the default");
    require((*resolved)->id == "granite_vision_v4" &&
                (*resolved)->model == "granite-vision-4.1-4b" && (*resolved)->chart2csv &&
                !(*resolved)->chart2summary && !(*resolved)->chart2code &&
                !(*resolved)->use_natural_language_prompts,
            "the default is Docling's granite_vision_v4: csv only, special tokens");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_do_chart_extraction(false);
    const auto resolved = grparse::resolve_chart_extraction(options, shipped, kSurface);
    require(resolved.has_value() && !resolved->has_value(),
            "an explicit false with no preset turns charts off");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_chart_extraction_preset("default");
    const auto resolved = grparse::resolve_chart_extraction(options, shipped, kSurface);
    require(resolved.has_value() && (*resolved)->id == "granite_vision_v4",
            "\"default\" names the default preset");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_chart_extraction_preset("granite_vision");
    const auto resolved = grparse::resolve_chart_extraction(options, shipped, kSurface);
    require(!resolved.has_value(), "an unknown preset is rejected");
    require_code(resolved.error(), grpc::StatusCode::INVALID_ARGUMENT,
                 "ConvertSource: Chart extraction preset 'granite_vision' is not allowed. "
                 "Allowed presets: default, granite_vision_v4");
  }
  {
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    const auto resolved = grparse::resolve_chart_extraction(options, shipped, kSurface);
    require(!resolved.has_value(), "custom configs are off by default");
    require_code(resolved.error(), grpc::StatusCode::PERMISSION_DENIED,
                 "Custom chart extraction configuration is disabled by server policy.");
  }
  const grparse::ChartExtractionPolicy permissive = policy_with({
      {"GRPARSE_ALLOW_CUSTOM_CHART_EXTRACTION_CONFIG", "true"},
      {"GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES", "api_openai,api"},
      {"GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS",
       R"(presets { key: "local" value { model: "m" url: "http://vlm:1")"
       R"( engine_type: VLM_ENGINE_TYPE_VLLM } })"
       R"(presets { key: "summaries" value { chart2csv: false chart2summary: true } })"},
  });
  {
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(!resolved.has_value(), "a transformers custom config is outside the engine list");
    require_code(resolved.error(), grpc::StatusCode::PERMISSION_DENIED,
                 "Engine 'transformers' is not allowed. Allowed engines: api_openai, api");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* config = options.mutable_chart_extraction_custom_config();
    *config = representable_chart_config();
    config->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
    config->set_chart2summary(true);
    config->set_chart2code(true);
    config->set_use_natural_language_prompts(true);
    auto* override_entry = config->mutable_model_spec()->add_api_overrides();
    override_entry->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
    (*override_entry->mutable_config()->mutable_params())["model"].set_string_value(
        "granite-chart-served");
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(resolved.has_value() && resolved->has_value(), "an allowed custom config resolves");
    const grparse::ChartExtractionPreset& preset = **resolved;
    require(preset.id == "custom" && preset.engine == parsev1::VLM_ENGINE_TYPE_API_OPENAI &&
                preset.model == "granite-chart-served" && preset.chart2csv &&
                preset.chart2summary && preset.chart2code &&
                preset.use_natural_language_prompts && preset.vlm_endpoint.empty(),
            "the custom config's outputs, prompts and API model name carry through");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* config = options.mutable_chart_extraction_custom_config();
    *config = representable_chart_config();
    config->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_API);
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(resolved.has_value() &&
                (*resolved)->model == "ibm-granite/granite-vision-4.0-chart",
            "without an api override the model is default_repo_id, as Docling sends it");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_chart_extraction_preset("local");
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(!resolved.has_value(), "a custom preset on an excluded engine is refused");
    require_code(resolved.error(), grpc::StatusCode::PERMISSION_DENIED, "Engine 'vllm'");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_chart_extraction_preset("summaries");
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(resolved.has_value() && !(*resolved)->chart2csv && (*resolved)->chart2summary,
            "a custom preset resolves to its own outputs");
  }
}

// picture_description_api's prompt, params and headers travel to enrich in
// its typed form: the typed param names pass, any other is refused by name,
// a value of the wrong kind is refused naming the param, and a header the
// HTTP client sets itself or a value holding a control character is refused
// naming the header, never echoing its value.
void verify_picture_description_api_call_is_typed() {
  const auto api_options = [](auto mutate) {
    parsev1::ConvertDocumentOptions options;
    auto* api = options.mutable_picture_description_api();
    api->set_url("http://vlm.test");
    mutate(api);
    return options;
  };
  {
    const auto options = api_options([](parsev1::PictureDescriptionApi* api) {
      api->set_prompt("Name the chart type.");
      (*api->mutable_params())["model"].set_string_value("granite-vision");
      (*api->mutable_params())["max_tokens"].set_int_value(300);
      (*api->mutable_params())["temperature"].set_int_value(0);
      (*api->mutable_params())["top_p"].set_double_value(1.0);
      (*api->mutable_params())["seed"].set_int_value(-3);
      (*api->mutable_headers())["Authorization"] = "Bearer sk-x";
    });
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), "the typed api fields pass: " + status.error_message());
  }
  const auto invalid = [&](const std::string& expected, auto mutate) {
    const grpc::Status status = grparse::validate_options(api_options(mutate), kSurface);
    require_invalid(status, expected);
    require(!status.error_message().contains("sk-never-echoed"),
            "a refusal never echoes a header value: " + status.error_message());
  };
  invalid("'picture_description_api.params.logit_bias'", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["logit_bias"].set_string_value("{}");
  });
  invalid("params.model", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["model"].set_int_value(3);
  });
  invalid("params.max_completion_tokens", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["max_completion_tokens"].set_int_value(0);
  });
  invalid("same generation cap", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["max_tokens"].set_int_value(10);
    (*api->mutable_params())["max_completion_tokens"].set_int_value(10);
  });
  invalid("params.temperature", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["temperature"].set_double_value(-1.0);
  });
  invalid("params.top_p", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["top_p"].set_double_value(1.5);
  });
  invalid("params.seed", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["seed"].set_double_value(1.5);
  });
  invalid("headers 'Host'", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_headers())["Host"] = "sk-never-echoed";
  });
  invalid("headers 'Proxy-Authorization'", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_headers())["Proxy-Authorization"] = "sk-never-echoed";
  });
  invalid("headers name 'Bad Name'", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_headers())["Bad Name"] = "sk-never-echoed";
  });
  invalid("headers 'Authorization' value holds a control character",
          [](parsev1::PictureDescriptionApi* api) {
            (*api->mutable_headers())["Authorization"] = "sk-never-echoed\r\nX-Injected: 1";
          });
  invalid("'Authorization' and 'authorization' name the same header",
          [](parsev1::PictureDescriptionApi* api) {
            (*api->mutable_headers())["Authorization"] = "sk-never-echoed";
            (*api->mutable_headers())["authorization"] = "sk-never-echoed";
          });
}

// The caller's headers are for its own endpoint. grpc-enrich sends them to
// every per-request endpoint of the job, so a chart preset naming another
// endpoint is refused while the chart leg is on, naming the preset and not
// its endpoint; the same endpoint, no headers, or charts off all pass.
void verify_picture_description_headers_stay_on_their_endpoint() {
  parsev1::ConvertDocumentOptions options;
  auto* api = options.mutable_picture_description_api();
  api->set_url("http://vlm.test");
  (*api->mutable_headers())["Authorization"] = "sk-never-echoed";
  grparse::ChartExtractionPreset preset;
  preset.id = "granite";
  preset.vlm_endpoint = "http://charts.internal:8000/v1";
  const auto refused = grparse::request_picture_description_call(options, preset, kSurface);
  require(!refused.has_value(), "headers beside another chart endpoint are refused");
  require_invalid(refused.error(), "chart extraction preset 'granite'");
  require(!refused.error().error_message().contains("charts.internal") &&
              !refused.error().error_message().contains("sk-never-echoed"),
          "the refusal names neither the preset's endpoint nor the header value");

  preset.vlm_endpoint = "http://vlm.test";
  const auto same = grparse::request_picture_description_call(options, preset, kSurface);
  require(same.has_value() && same->headers.size() == 1,
          "a chart preset on the request's own endpoint keeps the headers");
  preset.vlm_endpoint = "http://charts.internal:8000/v1";
  options.set_do_chart_extraction(false);
  require(grparse::request_picture_description_call(options, preset, kSurface).has_value(),
          "with the chart leg off the preset's endpoint gets no call");
  options.clear_do_chart_extraction();
  api->clear_headers();
  require(grparse::request_picture_description_call(options, preset, kSurface).has_value(),
          "without headers nothing travels to the preset's endpoint");
  require(grparse::request_picture_description_call(parsev1::ConvertDocumentOptions(), preset,
                                                    kSurface)
              .has_value(),
          "a request without picture_description_api resolves to an empty call");
}

// The VLM model messages' response formats are typed and checked: unknown
// numbers and names, disagreeing typed and raw values, and a format the VLM
// convert collector cannot map are each refused by field.
void verify_vlm_response_formats_are_typed() {
  {
    parsev1::ConvertDocumentOptions options;
    auto* local = options.mutable_vlm_pipeline_model_local();
    local->set_repo_id("ibm-granite/granite-docling-258M");
    local->set_response_format(parsev1::RESPONSE_FORMAT_DOCTAGS);
    local->set_response_format_raw("doctags");
    require(grparse::validate_options(options, kSurface).ok(),
            "an agreeing typed and raw format is accepted");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* local = options.mutable_vlm_pipeline_model_local();
    local->set_repo_id("nvidia/NVIDIA-Nemotron-Parse-v3.5");
    local->set_response_format(parsev1::RESPONSE_FORMAT_NEMOTRON_PARSE_V3_5);
    require(grparse::validate_options(options, kSurface).ok(),
            "nemotron_parse_v3_5 reaches the collector");
  }
  {
    // Every docling format but mineru2 is one the collector maps, typed or
    // raw, on every VLM pipeline leg.
    for (int value = parsev1::ResponseFormat_MIN + 1; value <= parsev1::ResponseFormat_MAX;
         ++value) {
      const auto format = static_cast<parsev1::ResponseFormat>(value);
      const std::string name(grparse::response_format_name(format).value_or(""));
      parsev1::ConvertDocumentOptions typed;
      typed.mutable_vlm_pipeline_model_api()->set_url("http://vlm.test:8000/v1");
      typed.mutable_vlm_pipeline_model_api()->set_response_format(format);
      parsev1::ConvertDocumentOptions raw;
      raw.mutable_vlm_pipeline_model_local()->set_repo_id("example/model");
      raw.mutable_vlm_pipeline_model_local()->set_response_format_raw(name);
      for (const auto& [options, path] :
           {std::pair{&typed, std::string("vlm_pipeline_model_api.response_format")},
            std::pair{&raw, std::string("vlm_pipeline_model_local.response_format_raw")}}) {
        const grpc::Status status = grparse::validate_options(*options, kSurface);
        if (!grparse::vlm_collector_response_format(format).has_value()) {
          const auto rejection = rejection_of(status);
          require(rejection.option_path() == path &&
                      rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED &&
                      rejection.rejected_value_raw() == name,
                  name + " is a typed NOT_IMPLEMENTED at " + path);
        } else {
          require(status.ok(), "the VLM pipeline accepts " + name + " at " + path + ": " +
                                   status.error_message());
        }
      }
    }
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* api = options.mutable_vlm_pipeline_model_api();
    api->set_url("granite-docling");
    api->set_response_format(parsev1::RESPONSE_FORMAT_MARKDOWN);
    api->set_response_format_raw("html");
    const auto rejection = rejection_of(grparse::validate_options(options, kSurface));
    require(rejection.option_path() == "vlm_pipeline_model_api.response_format_raw" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_CONFLICT,
            "disagreeing typed and raw formats are a typed CONFLICT");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* api = options.mutable_vlm_pipeline_model_api();
    api->set_url("granite-docling");
    api->set_response_format_raw("Markdown");
    const auto rejection = rejection_of(grparse::validate_options(options, kSurface));
    require(rejection.option_path() == "vlm_pipeline_model_api.response_format_raw" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE &&
                rejection.rejected_value_raw() == "Markdown",
            "a name docling does not define is a typed UNKNOWN_VALUE");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* local = options.mutable_vlm_pipeline_model_local();
    local->set_repo_id("ibm-granite/granite-docling-258M");
    local->set_response_format(static_cast<parsev1::ResponseFormat>(99));
    const auto rejection = rejection_of(grparse::validate_options(options, kSurface));
    require(rejection.option_path() == "vlm_pipeline_model_local.response_format" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE &&
                rejection.rejected_value_raw() == "99",
            "a number outside the enum is a typed UNKNOWN_VALUE");
  }
  {
    // The enrich legs' specs take any docling format, checked for being
    // one; only the VLM pipeline's spec is held to what its collector maps.
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    options.mutable_chart_extraction_custom_config()->mutable_model_spec()->set_response_format_raw(
        "dots_json");
    require(grparse::validate_options(options, kSurface).ok(),
            "an enrich spec may name any docling format");
    auto* spec = options.mutable_vlm_pipeline_custom_config()->mutable_model_spec();
    options.mutable_vlm_pipeline_custom_config()->mutable_engine_options()->set_engine_type(
        parsev1::VLM_ENGINE_TYPE_API_OPENAI);
    spec->set_name("dots");
    spec->set_default_repo_id("rednote-hilab/dots.ocr");
    spec->set_response_format_raw("dots_json");
    require(grparse::validate_options(options, kSurface).ok(),
            "the VLM pipeline spec may name dots_json");
    spec->set_response_format_raw("mineru2");
    const auto rejection = rejection_of(grparse::validate_options(options, kSurface));
    require(rejection.option_path() == "vlm_pipeline_custom_config.model_spec.response_format_raw" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
            "the VLM pipeline spec is held to the collector's formats");
  }
  {
    // docling's enrich stages (picture description, chart extraction, code
    // and formula) read the model's answer as text whatever the spec names;
    // only vlm_convert reads response_format. So the enrich specs take every
    // docling format, mineru2 included, checked for being one and agreeing.
    for (int value = parsev1::ResponseFormat_MIN; value <= parsev1::ResponseFormat_MAX; ++value) {
      const auto format = static_cast<parsev1::ResponseFormat>(value);
      parsev1::ConvertDocumentOptions options;
      options.mutable_picture_description_custom_config()->mutable_engine_options()->set_engine_type(
          parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
      auto* picture = options.mutable_picture_description_custom_config()->mutable_model_spec();
      picture->set_name("granite_vision");
      picture->set_default_repo_id("ibm-granite/granite-vision-3.3-2b");
      picture->set_response_format(format);
      if (auto name = grparse::response_format_name(format)) {
        picture->set_response_format_raw(std::string(*name));
      }
      const grpc::Status status = grparse::validate_options(options, kSurface);
      require(status.ok(), "picture_description_custom_config accepts " +
                               parsev1::ResponseFormat_Name(format) + ": " +
                               status.error_message());
    }
    parsev1::ConvertDocumentOptions conflict;
    conflict.mutable_picture_description_custom_config()->mutable_engine_options()->set_engine_type(
        parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
    auto* picture = conflict.mutable_picture_description_custom_config()->mutable_model_spec();
    picture->set_name("granite_vision");
    picture->set_default_repo_id("ibm-granite/granite-vision-3.3-2b");
    picture->set_response_format(parsev1::RESPONSE_FORMAT_PLAINTEXT);
    picture->set_response_format_raw("markdown");
    require(rejection_of(grparse::validate_options(conflict, kSurface)).reason() ==
                parsev1::OPTION_REJECTION_REASON_CONFLICT,
            "an enrich spec's disagreeing typed and raw formats are CONFLICT");
    picture->clear_response_format();
    picture->set_response_format_raw("Plaintext");
    require(rejection_of(grparse::validate_options(conflict, kSurface)).reason() ==
                parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
            "an enrich spec's unknown raw name is UNKNOWN_VALUE");
  }
}

// trust_remote_code is docling's inline-engine setting: false is accepted
// on an inline engine, true is NOT_IMPLEMENTED (nothing here runs repository
// code), and either value with an API engine is CONFLICT.
void verify_trust_remote_code_is_inline_only() {
  const auto with = [](parsev1::VlmEngineType engine, bool trust) {
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    auto* engine_options = options.mutable_chart_extraction_custom_config()->mutable_engine_options();
    engine_options->set_engine_type(engine);
    engine_options->set_trust_remote_code(trust);
    return grparse::validate_options(options, kSurface);
  };
  for (const auto engine : {parsev1::VLM_ENGINE_TYPE_TRANSFORMERS, parsev1::VLM_ENGINE_TYPE_MLX,
                            parsev1::VLM_ENGINE_TYPE_VLLM, parsev1::VLM_ENGINE_TYPE_AUTO_INLINE}) {
    require(with(engine, false).ok(),
            "trust_remote_code = false is accepted on " + parsev1::VlmEngineType_Name(engine));
    const auto rejection = rejection_of(with(engine, true));
    require(rejection.option_path() ==
                    "chart_extraction_custom_config.engine_options.trust_remote_code" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED &&
                rejection.rejected_value_raw() == "true",
            "trust_remote_code = true is NOT_IMPLEMENTED on " +
                parsev1::VlmEngineType_Name(engine));
  }
  for (const auto engine : {parsev1::VLM_ENGINE_TYPE_API, parsev1::VLM_ENGINE_TYPE_API_OLLAMA,
                            parsev1::VLM_ENGINE_TYPE_API_LMSTUDIO,
                            parsev1::VLM_ENGINE_TYPE_API_OPENAI}) {
    for (const bool trust : {false, true}) {
      const auto rejection = rejection_of(with(engine, trust));
      require(rejection.reason() == parsev1::OPTION_REJECTION_REASON_CONFLICT,
              "trust_remote_code is CONFLICT on " + parsev1::VlmEngineType_Name(engine));
    }
  }
  parsev1::ConvertDocumentOptions vlm;
  auto* config = vlm.mutable_vlm_pipeline_custom_config();
  config->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
  config->mutable_engine_options()->set_trust_remote_code(false);
  config->mutable_model_spec()->set_name("granite_docling");
  config->mutable_model_spec()->set_default_repo_id("ibm-granite/granite-docling-258M");
  require(rejection_of(grparse::validate_options(vlm, kSurface)).option_path() ==
              "vlm_pipeline_custom_config.engine_options.trust_remote_code",
          "the VLM pipeline custom config is checked the same way");
}

// picture_description_custom_config is wired the way docling's
// PictureDescriptionVlmEngineModel reads it: the model is
// model_spec.get_repo_id() (default_repo_id), the prompt is the options'
// prompt, and an explicit local engine or preset still wins.
void verify_picture_description_custom_config_is_wired() {
  parsev1::ConvertDocumentOptions options;
  auto* config = options.mutable_picture_description_custom_config();
  config->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
  config->mutable_model_spec()->set_name("granite_vision");
  config->mutable_model_spec()->set_default_repo_id("ibm-granite/granite-vision-3.3-2b");
  config->mutable_model_spec()->set_prompt("spec prompt");
  {
    const grpc::Status accepted = grparse::validate_options(options, kSurface);
    require(accepted.ok(), "a custom config is accepted: " + accepted.error_message());
  }
  require(grparse::picture_description_repo_id(options) == "ibm-granite/granite-vision-3.3-2b",
          "the spec's default_repo_id names the enrich model");
  auto call = grparse::request_picture_description_call(options, std::nullopt, kSurface);
  require(call.has_value() && call->prompt == "spec prompt" && call->headers.empty() &&
              !call->params.has_value(),
          "without an options prompt the spec's prompt is sent");
  config->set_prompt("Describe this image in a few sentences.");
  call = grparse::request_picture_description_call(options, std::nullopt, kSurface);
  require(call.has_value() && call->prompt == "Describe this image in a few sentences.",
          "the options prompt wins over the spec's, as in docling");

  options.set_picture_description_preset("smolvlm");
  require(grparse::picture_description_repo_id(options) == "smolvlm",
          "an explicit preset wins over the custom config's repo");
  options.mutable_picture_description_local()->set_repo_id("HuggingFaceTB/SmolVLM-256M");
  require(grparse::picture_description_repo_id(options) == "HuggingFaceTB/SmolVLM-256M",
          "the local engine's repo_id wins over both");

  parsev1::ConvertDocumentOptions none;
  require(grparse::picture_description_repo_id(none).empty(), "nothing set names no model");
  call = grparse::request_picture_description_call(none, std::nullopt, kSurface);
  require(call.has_value() && call->prompt.empty(), "nothing set sends no prompt");
}

void verify_unsupported_vlm_custom_fields() {
  const auto valid = [] {
    parsev1::ConvertDocumentOptions options;
    auto* cfg = options.mutable_vlm_pipeline_custom_config();
    cfg->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
    cfg->mutable_engine_options()->set_trust_remote_code(false);
    cfg->mutable_model_spec()->set_name("custom");
    cfg->mutable_model_spec()->set_default_repo_id("example/model");
    cfg->mutable_model_spec()->set_trust_remote_code(false);
    cfg->mutable_model_spec()->set_prompt("Convert the page.");
    cfg->mutable_model_spec()->set_response_format(parsev1::RESPONSE_FORMAT_HTML);
    cfg->set_scale(1.25);
    return options;
  };
  require(grparse::validate_options(valid(), kSurface).ok(),
          "existing VLM defaults and explicit safe trust settings remain valid");
  grparse::VlmConvertOptions forwarded;
  grparse::apply_vlm_convert_options(valid(), &forwarded);
  require(forwarded.preset_raw == "example/model" && forwarded.prompt == "Convert the page." &&
              forwarded.scale == 1.25 && forwarded.response_format_raw == "html",
          "supported VLM custom settings retain their forwarding");
  for (const bool nondefault : {false, true}) {
    for (const std::string field_name : {
             "max_size", "batch_size", "force_backend_text", "model_spec.revision",
             "model_spec.supported_engines", "model_spec.engine_overrides",
             "model_spec.api_overrides", "model_spec.stop_strings", "model_spec.temperature",
             "model_spec.max_new_tokens", "model_spec.extra_generation_config"}) {
      auto options = valid();
      auto* cfg = options.mutable_vlm_pipeline_custom_config();
      const bool spec_field = field_name.starts_with("model_spec.");
      google::protobuf::Message* message = spec_field
          ? static_cast<google::protobuf::Message*>(cfg->mutable_model_spec()) : cfg;
      const auto name = spec_field ? field_name.substr(11) : field_name;
      const auto* field = message->GetDescriptor()->FindFieldByName(name);
      require(field != nullptr, "VLM test field exists: " + field_name);
      const auto* reflection = message->GetReflection();
      using Field = google::protobuf::FieldDescriptor;
      if (field->is_repeated()) {
        if (field->cpp_type() == Field::CPPTYPE_MESSAGE) reflection->AddMessage(message, field);
        else if (field->cpp_type() == Field::CPPTYPE_ENUM)
          reflection->AddEnumValue(message, field, parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
        else reflection->AddString(message, field, nondefault ? "stop" : "");
      } else if (field->cpp_type() == Field::CPPTYPE_STRING)
        reflection->SetString(message, field, nondefault ? "revision" : "");
      else if (field->cpp_type() == Field::CPPTYPE_BOOL)
        reflection->SetBool(message, field, nondefault);
      else if (field->cpp_type() == Field::CPPTYPE_DOUBLE)
        reflection->SetDouble(message, field, nondefault ? 0.5 : 0.0);
      else reflection->SetInt32(message, field, nondefault ? 10 : 0);
      const auto status = grparse::validate_options(options, kSurface);
      require(status.error_code() == grpc::StatusCode::UNIMPLEMENTED &&
                  status.error_message().find("vlm_pipeline_custom_config." + field_name) !=
                      std::string::npos,
              "unsupported VLM field must be rejected by path: " + field_name);
    }
  }
  auto trust = valid();
  trust.mutable_vlm_pipeline_custom_config()->mutable_model_spec()->set_trust_remote_code(true);
  require(grparse::validate_options(trust, kSurface).error_code() == grpc::StatusCode::UNIMPLEMENTED,
          "model spec must not silently enable repository code");
}

}  // namespace convert_options_test

