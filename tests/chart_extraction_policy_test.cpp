// Proves the chart-extraction policy settings as the server reads them at
// startup: the five GRPARSE_*CHART_EXTRACTION* variables (lists comma-separated
// or as ServerSettingNameList text format, custom presets as a typed ChartExtractionPresetRegistry in protobuf text format), the registry docling-jobkit
// builds from them (default, allowed built-ins, custom presets), and every
// startup rejection naming its variable.

#include <limits>
#include <map>
#include <stdexcept>
#include <string>

#include <google/protobuf/descriptor.h>

#include "../src/source_parse.h"
#include "google/rpc/status.pb.h"
#include "grparse/chart_extraction_policy.h"
#include "support/check.h"

namespace {

using grparse_test::require;

grparse::ChartExtractionPolicy policy_with(std::map<std::string, std::string> environment) {
  return grparse::chart_extraction_policy_from_env([&](const char* name) -> const char* {
    const auto found = environment.find(name);
    return found == environment.end() ? nullptr : found->second.c_str();
  });
}

void require_startup_failure(std::map<std::string, std::string> environment,
                             const std::string& fragment) {
  try {
    policy_with(std::move(environment));
  } catch (const std::invalid_argument& error) {
    require(std::string(error.what()).contains(fragment), error.what());
    return;
  }
  require(false, "expected a startup failure mentioning: " + fragment);
}

void verify_defaults_match_docling_serve() {
  const grparse::ChartExtractionPolicy policy = policy_with({});
  require(policy.settings().default_preset == "granite_vision_v4",
          "default_chart_extraction_preset is granite_vision_v4");
  require(!policy.settings().allowed_presets.has_value() &&
              !policy.settings().allowed_engines.has_value() &&
              policy.settings().custom_presets.empty() && !policy.settings().allow_custom_config,
          "every built-in and engine allowed, no custom presets, custom config off");
  require(policy.preset_ids() == std::vector<std::string>{"default", "granite_vision_v4"},
          "the registry lists default first");
  const auto empty = policy_with({{"GRPARSE_ALLOWED_CHART_EXTRACTION_PRESETS", "  "},
                                  {"GRPARSE_ALLOW_CUSTOM_CHART_EXTRACTION_CONFIG", ""}});
  require(!empty.settings().allowed_presets.has_value() &&
              !empty.settings().allow_custom_config,
          "an empty variable counts as unset");
}

void verify_lists_parse_as_comma_list_or_text_format() {
  const auto csv =
      policy_with({{"GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES", "api_openai, api_ollama"}});
  require(csv.settings().allowed_engines ==
              std::vector<ai::pipestream::parse::v1::VlmEngineType>{
                  ai::pipestream::parse::v1::VLM_ENGINE_TYPE_API_OPENAI,
                  ai::pipestream::parse::v1::VLM_ENGINE_TYPE_API_OLLAMA},
          "the comma form parses, trimmed");
  const auto text = policy_with({{"GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES",
                                  R"pb(names: "api_openai" names: "api_ollama")pb"}});
  require(text.settings().allowed_engines == csv.settings().allowed_engines,
          "a ServerSettingNameList in protobuf text format gives the same list");
  const auto presets = policy_with({{"GRPARSE_ALLOWED_CHART_EXTRACTION_PRESETS",
                                     "# allowed built-ins\nnames: [\"granite_vision_v4\"]\n"}});
  require(presets.settings().allowed_presets == std::vector<std::string>{"granite_vision_v4"},
          "text format takes comments and the bracketed repeated-field syntax");
  require_startup_failure({{"GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES", "api_openai,,api"}},
                          "GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES has an empty entry");
  require_startup_failure({{"GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES", "openai"}},
                          "names 'openai', which is not a known engine");
  require_startup_failure(
      {{"GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES", R"pb(names: "api_openai" names: "")pb"}},
      "GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES has an empty entry");
  require_startup_failure(
      {{"GRPARSE_ALLOWED_CHART_EXTRACTION_PRESETS", R"pb(names: granite_vision_v4)pb"}},
      "GRPARSE_ALLOWED_CHART_EXTRACTION_PRESETS is not a ServerSettingNameList in protobuf "
      "text format: line 1 column");
  // A bracketed array is refused, and the message shows the comma form.
  require_startup_failure(
      {{"GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES", R"(["api_openai", "api_ollama"])"}},
      "GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES starts with '[', but list settings are not "
      "bracketed arrays: write it comma-separated, such as a,b,c, or as a "
      "ServerSettingNameList in protobuf text format");
  require_startup_failure({{"GRPARSE_ALLOWED_CHART_EXTRACTION_PRESETS", "[1, 2]"}},
                          "GRPARSE_ALLOWED_CHART_EXTRACTION_PRESETS starts with '['");
}

void verify_custom_presets_are_typed() {
  const auto presets = grparse::parse_chart_extraction_presets(
      R"(presets { key: "full" value { model: "granite-vision-4.1-4b" url: "http://vlm:8000")"
      R"( engine_type: VLM_ENGINE_TYPE_API_OLLAMA chart2summary: true chart2code: true)"
      R"( use_natural_language_prompts: true } })");
  require(presets.size() == 1, "one preset");
  const grparse::ChartExtractionPreset& full = presets.at("full");
  require(full.id == "full" && full.model == "granite-vision-4.1-4b" &&
              full.vlm_endpoint == "http://vlm:8000" && full.engine == ai::pipestream::parse::v1::VLM_ENGINE_TYPE_API_OLLAMA &&
              full.chart2csv && full.chart2summary && full.chart2code &&
              full.use_natural_language_prompts,
          "every key lands in its typed field; chart2csv defaults on");
  const auto bare = grparse::parse_chart_extraction_presets(R"(presets { key: "bare" value {} })");
  require(bare.at("bare").engine == ai::pipestream::parse::v1::VLM_ENGINE_TYPE_API_OPENAI && bare.at("bare").model.empty() &&
              bare.at("bare").chart2csv && !bare.at("bare").chart2summary,
          "an empty preset is csv only on the endpoint's default model");

  const auto rejects = [](const std::string& json, const std::string& fragment) {
    try {
      grparse::parse_chart_extraction_presets(json);
    } catch (const std::invalid_argument& error) {
      require(std::string(error.what()).contains(fragment), error.what());
      return;
    }
    require(false, "expected a rejection of " + json + " mentioning: " + fragment);
  };
  const std::string bad = "is not a ChartExtractionPresetRegistry in protobuf text format";
  rejects(R"({"p":{}})", bad);
  rejects(R"(presets { key: "p" value: 3 })", bad);
  rejects(R"(presets { key: "p" value { modle: "x" } })", bad);
  rejects(R"(presets { key: "p" value { chart2csv: "yes" } })", bad);
  rejects(R"(presets { key: "p" value { chart2csv: yes } })", bad);
  rejects(R"(presets { key: "p" value { model: 1 } })", bad);
  rejects(R"(presets { key: "p" value { engine_type: api_ollama } })", bad);
  rejects(R"(presets { key: "p" value { engine_type: VLM_ENGINE_TYPE_UNSPECIFIED } })",
          "engine_type VLM_ENGINE_TYPE_UNSPECIFIED is not a usable engine");
  rejects(R"(presets { key: " p" value {} })", "has an empty or padded preset id");
  rejects(R"(presets { key: "p" value { chart2csv: false } })",
          "at least one of chart2csv, chart2summary");

  // The typed registry builds the same presets without any JSON.
  ai::pipestream::parse::v1::ChartExtractionPresetRegistry registry;
  auto& spec = (*registry.mutable_presets())["typed"];
  spec.set_model("granite-vision-4.1-4b");
  spec.set_engine_type(ai::pipestream::parse::v1::VLM_ENGINE_TYPE_VLLM);
  spec.set_chart2csv(false);
  spec.set_chart2summary(true);
  spec.set_chart2code(true);
  const auto typed = grparse::chart_extraction_presets_from_registry(registry);
  require(typed.at("typed").engine == ai::pipestream::parse::v1::VLM_ENGINE_TYPE_VLLM &&
              !typed.at("typed").chart2csv && typed.at("typed").chart2summary &&
              typed.at("typed").chart2code,
          "the typed registry carries summary and code without csv");
}

void verify_registry_follows_jobkit() {
  // A custom preset named as the default wins, and is reachable by name.
  const auto custom_default = policy_with(
      {{"GRPARSE_DEFAULT_CHART_EXTRACTION_PRESET", "mine"},
       {"GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS", R"(presets { key: "mine" value { chart2summary: true } })"}});
  const auto resolved = custom_default.resolve("");
  require(resolved.has_value() && resolved->id == "mine" && resolved->chart2summary,
          "the default resolves to the custom preset");
  require(custom_default.resolve("mine").has_value() &&
              custom_default.resolve("granite_vision_v4").has_value(),
          "custom and built-in presets are both reachable");

  // An allow list narrows the built-ins; custom presets stay reachable.
  const auto narrowed = policy_with(
      {{"GRPARSE_ALLOWED_CHART_EXTRACTION_PRESETS", "mine"},
       {"GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS", R"(presets { key: "mine" value {} })"}});
  require(!narrowed.resolve("granite_vision_v4").has_value() &&
              narrowed.resolve("default").has_value() && narrowed.resolve("mine").has_value(),
          "an allow list without the built-in hides it but keeps default and custom presets");
  require(narrowed.resolve("granite_vision_v4").error().error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT,
          "a hidden preset is INVALID_ARGUMENT");

  // A custom preset may replace a built-in of the same id.
  const auto replaced = policy_with({{"GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS",
                                      R"(presets { key: "granite_vision_v4" value { url: "http://granite:9" } })"}});
  require(replaced.resolve("granite_vision_v4")->vlm_endpoint == "http://granite:9",
          "the admin's preset wins over the built-in of the same id");
}

void verify_startup_rejections_name_the_setting() {
  require_startup_failure({{"GRPARSE_DEFAULT_CHART_EXTRACTION_PRESET", "missing"}},
                          "default preset 'missing' is neither a built-in nor a custom preset");
  require_startup_failure({{"GRPARSE_ALLOWED_CHART_EXTRACTION_PRESETS", "granite_vision"}},
                          "allowed preset 'granite_vision' is neither");
  require_startup_failure({{"GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES", "api_ollama"}},
                          "uses engine 'api_openai', which the allowed engines exclude");
  require_startup_failure({{"GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS", R"(presets { key: "default" value {} })"}},
                          "custom preset id 'default' is reserved");
  require_startup_failure({{"GRPARSE_ALLOW_CUSTOM_CHART_EXTRACTION_CONFIG", "yes"}},
                          "GRPARSE_ALLOW_CUSTOM_CHART_EXTRACTION_CONFIG must be true or false");
  const auto allowed = policy_with({{"GRPARSE_ALLOW_CUSTOM_CHART_EXTRACTION_CONFIG", "true"}});
  require(allowed.settings().allow_custom_config && allowed.check_custom_config(ai::pipestream::parse::v1::VLM_ENGINE_TYPE_VLLM).ok(),
          "the switch opens custom configs for any engine when engines are unrestricted");
}

void verify_engine_names_match_docling() {
  namespace parsev1 = ai::pipestream::parse::v1;
  require(grparse::vlm_engine_name(parsev1::VLM_ENGINE_TYPE_API_OPENAI) == "api_openai" &&
              grparse::vlm_engine_name(parsev1::VLM_ENGINE_TYPE_TRANSFORMERS) == "transformers" &&
              grparse::vlm_engine_name(parsev1::VLM_ENGINE_TYPE_AUTO_INLINE) == "auto_inline" &&
              grparse::vlm_engine_name(parsev1::VLM_ENGINE_TYPE_UNSPECIFIED).empty() &&
              grparse::vlm_engine_from_name("api_ollama") == parsev1::VLM_ENGINE_TYPE_API_OLLAMA &&
              !grparse::vlm_engine_from_name("openai").has_value(),
          "wire engine types map to Docling's VlmEngineType values");
}

void verify_chart_scale_option() {
  namespace parsev1 = ai::pipestream::parse::v1;

  // Tag assignment and wire round-trip.
  const auto* opts_desc = parsev1::ChartExtractionVlmEngineOptions::descriptor();
  const auto* scale_field = opts_desc->FindFieldByNumber(9);
  require(scale_field != nullptr && scale_field->name() == "scale",
          "ChartExtractionVlmEngineOptions.scale sits at tag 9");

  parsev1::ChartExtractionVlmEngineOptions original;
  original.mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
  original.mutable_model_spec()->set_name("custom");
  original.mutable_model_spec()->set_default_repo_id("example/chart");
  original.set_scale(4.0);

  std::string bytes;
  require(original.SerializeToString(&bytes), "ChartExtractionVlmEngineOptions serializes");
  parsev1::ChartExtractionVlmEngineOptions decoded;
  require(decoded.ParseFromString(bytes), "ChartExtractionVlmEngineOptions parses");
  require(decoded.has_scale() && decoded.scale() == 4.0, "scale 4.0 round-trips on wire");

  // Built-in granite_vision_v4 preset default moved 2.0 -> 4.0; custom config unset stays 2.0.
  const grparse::ChartExtractionPolicy policy = policy_with({});
  require(policy.resolve("default")->scale == 4.0 &&
              policy.resolve("granite_vision_v4")->scale == 4.0,
          "granite_vision_v4 preset uses 4.0 scale");

  parsev1::ChartExtractionVlmEngineOptions non_granite;
  non_granite.mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
  non_granite.mutable_model_spec()->set_name("custom-chart");
  non_granite.mutable_model_spec()->set_default_repo_id("example/chart");
  require(grparse::chart_preset_from_custom_config(non_granite).scale == 2.0,
          "unset scale on non-granite custom config keeps 2.0 default");
  non_granite.set_scale(3.5);
  require(grparse::chart_preset_from_custom_config(non_granite).scale == 3.5,
          "explicit scale on custom config overrides default");

  // Admin preset accepts positive scale and rejects <= 0 at startup.
  const auto scaled_admin = grparse::parse_chart_extraction_presets(
      R"(presets { key: "hi" value { scale: 3.0 } })");
  require(scaled_admin.at("hi").scale == 3.0, "admin preset keeps configured scale");
  require_startup_failure(
      {{"GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS", R"(presets { key: "p" value { scale: 0 } })"}},
      "scale must be > 0");
  require_startup_failure(
      {{"GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS", R"(presets { key: "p" value { scale: -1 } })"}},
      "scale must be > 0");

  // validate_options rejects scale <= 0 / non-finite, leaves table_structure_custom_config intact.
  for (const double bad : {0.0, -1.0, std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::infinity()}) {
    parsev1::ConvertDocumentOptions req;
    auto* cfg = req.mutable_chart_extraction_custom_config();
    cfg->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
    cfg->mutable_model_spec()->set_name("custom");
    cfg->mutable_model_spec()->set_default_repo_id("example/chart");
    cfg->set_scale(bad);
    const grpc::Status status = grparse::validate_options(req, "ConvertSource");
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            "bad chart scale fails INVALID_ARGUMENT");
    google::rpc::Status rich;
    require(rich.ParseFromString(status.error_details()) && rich.details_size() == 1,
            "rich status carries OptionRejection");
    parsev1::OptionRejection rej;
    require(rich.details(0).UnpackTo(&rej) &&
                rej.option_path() == "chart_extraction_custom_config.scale" &&
                rej.reason() == parsev1::OPTION_REJECTION_REASON_OUT_OF_RANGE,
            "bad chart scale is OUT_OF_RANGE on chart_extraction_custom_config.scale");
  }

  parsev1::ConvertDocumentOptions valid;
  auto* cfg = valid.mutable_chart_extraction_custom_config();
  *cfg = decoded;
  require(grparse::validate_options(valid, "ConvertSource").ok(),
          "chart_extraction_custom_config with positive scale passes validation");

  // Table structure scale stays in the existing ScalarValue map (tag 36).
  const auto* ts_field = parsev1::ConvertDocumentOptions::descriptor()->FindFieldByNumber(36);
  require(ts_field != nullptr && ts_field->name() == "table_structure_custom_config" &&
              ts_field->is_map(),
          "table_structure_custom_config stays a map at tag 36");
  (*valid.mutable_table_structure_custom_config())["scale"].set_double_value(3.0);
  require(valid.chart_extraction_custom_config().scale() == 4.0 &&
              valid.table_structure_custom_config().at("scale").double_value() == 3.0,
          "chart scale and table structure ScalarValue scale stay independent");
  const grpc::Status ts_status = grparse::validate_options(valid, "ConvertSource");
  require(ts_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "non-empty table_structure_custom_config still rejects INVALID_ARGUMENT");
  google::rpc::Status ts_rich;
  require(ts_rich.ParseFromString(ts_status.error_details()) && ts_rich.details_size() == 1,
          "table_structure_custom_config rejection carries OptionRejection");
  parsev1::OptionRejection ts_rej;
  require(ts_rich.details(0).UnpackTo(&ts_rej) &&
              ts_rej.option_path() == "table_structure_custom_config" &&
              ts_rej.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
          "non-empty table_structure_custom_config rejects with NOT_IMPLEMENTED");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("chart-extraction-policy-test", "all checks passed", {
      verify_defaults_match_docling_serve,
      verify_lists_parse_as_comma_list_or_text_format,
      verify_custom_presets_are_typed,
      verify_registry_follows_jobkit,
      verify_startup_rejections_name_the_setting,
      verify_engine_names_match_docling,
      verify_chart_scale_option,
  });
}
