#include "vlm_custom_options.h"

#include <algorithm>
#include <optional>
#include <span>
#include <string_view>

#include "option_rejection.h"

namespace parsev1 = ai::pipestream::parse::v1;
namespace vlmv1 = ai::pipestream::vlm::v1;

namespace grparse {
namespace {

// A docling string and the enum member it names.
struct NamedMember {
  std::string_view name;
  int member;
};

constexpr NamedMember kTorchDtypes[] = {
    {"float32", parsev1::TORCH_DTYPE_FLOAT32},
    {"float16", parsev1::TORCH_DTYPE_FLOAT16},
    {"bfloat16", parsev1::TORCH_DTYPE_BFLOAT16},
};

constexpr NamedMember kNemotronPasses[] = {
    {"single", parsev1::NEMOTRON_PARSE_PASSES_SINGLE},
    {"double", parsev1::NEMOTRON_PARSE_PASSES_DOUBLE},
    {"triple", parsev1::NEMOTRON_PARSE_PASSES_TRIPLE},
};

constexpr NamedMember kNemotronTripleRegions[] = {
    {"detector", parsev1::NEMOTRON_PARSE_TRIPLE_REGIONS_DETECTOR},
    {"union", parsev1::NEMOTRON_PARSE_TRIPLE_REGIONS_UNION},
};

constexpr NamedMember kVlmPipelinePresets[] = {
    {"smoldocling", parsev1::VLM_PIPELINE_PRESET_SMOLDOCLING},
    {"granite_docling", parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING},
    {"deepseek_ocr", parsev1::VLM_PIPELINE_PRESET_DEEPSEEK_OCR},
    {"granite_vision", parsev1::VLM_PIPELINE_PRESET_GRANITE_VISION},
    {"pixtral", parsev1::VLM_PIPELINE_PRESET_PIXTRAL},
    {"got_ocr", parsev1::VLM_PIPELINE_PRESET_GOT_OCR},
    {"phi4", parsev1::VLM_PIPELINE_PRESET_PHI4},
    {"qwen", parsev1::VLM_PIPELINE_PRESET_QWEN},
    {"nanonets_ocr2", parsev1::VLM_PIPELINE_PRESET_NANONETS_OCR2},
    {"nemotron_parse_v2", parsev1::VLM_PIPELINE_PRESET_NEMOTRON_PARSE_V2},
    {"nemotron_parse_v3_5", parsev1::VLM_PIPELINE_PRESET_NEMOTRON_PARSE_V3_5},
    {"mineru2_pro", parsev1::VLM_PIPELINE_PRESET_MINERU2_PRO},
    {"gemma_12b", parsev1::VLM_PIPELINE_PRESET_GEMMA_12B},
    {"gemma_27b", parsev1::VLM_PIPELINE_PRESET_GEMMA_27B},
    {"dolphin", parsev1::VLM_PIPELINE_PRESET_DOLPHIN},
    {"glm_ocr", parsev1::VLM_PIPELINE_PRESET_GLM_OCR},
    {"minicpm_ocr", parsev1::VLM_PIPELINE_PRESET_MINICPM_OCR},
    {"lightonocr", parsev1::VLM_PIPELINE_PRESET_LIGHTONOCR},
    {"lightonocr3_08b", parsev1::VLM_PIPELINE_PRESET_LIGHTONOCR3_08B},
    {"lightonocr3_4b", parsev1::VLM_PIPELINE_PRESET_LIGHTONOCR3_4B},
    {"falcon_ocr", parsev1::VLM_PIPELINE_PRESET_FALCON_OCR},
    {"chandra_ocr2", parsev1::VLM_PIPELINE_PRESET_CHANDRA_OCR2},
    {"surya_ocr2_5", parsev1::VLM_PIPELINE_PRESET_SURYA_OCR2_5},
    {"unlimited_ocr", parsev1::VLM_PIPELINE_PRESET_UNLIMITED_OCR},
    {"unlimited_ocr2", parsev1::VLM_PIPELINE_PRESET_UNLIMITED_OCR2},
    {"unlimited_ocr2_mlx", parsev1::VLM_PIPELINE_PRESET_UNLIMITED_OCR2_MLX},
    {"dots_ocr", parsev1::VLM_PIPELINE_PRESET_DOTS_OCR},
    {"dots_mocr", parsev1::VLM_PIPELINE_PRESET_DOTS_MOCR},
    {"granite_docling_v2_500m", parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_500M},
    {"granite_docling_v2_2b", parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_2B},
};

constexpr NamedMember kDocLangTasks[] = {
    {"ocr", parsev1::DOCLANG_TASK_OCR},
    {"layout", parsev1::DOCLANG_TASK_LAYOUT},
    {"table", parsev1::DOCLANG_TASK_TABLE},
    {"picture", parsev1::DOCLANG_TASK_PICTURE},
    {"detailed", parsev1::DOCLANG_TASK_DETAILED},
    {"formula", parsev1::DOCLANG_TASK_FORMULA},
    {"code", parsev1::DOCLANG_TASK_CODE},
    {"caption", parsev1::DOCLANG_TASK_CAPTION},
    {"section_header", parsev1::DOCLANG_TASK_SECTION_HEADER},
    {"list", parsev1::DOCLANG_TASK_LIST},
    {"footnote", parsev1::DOCLANG_TASK_FOOTNOTE},
    {"page_header", parsev1::DOCLANG_TASK_PAGE_HEADER},
    {"page_footer", parsev1::DOCLANG_TASK_PAGE_FOOTER},
    {"smiles", parsev1::DOCLANG_TASK_SMILES},
    {"classification", parsev1::DOCLANG_TASK_CLASSIFICATION},
    {"description", parsev1::DOCLANG_TASK_DESCRIPTION},
};

// docling vlm_prompts.DOCLANG_PAGE_PROMPT.
constexpr std::string_view kDocLangPagePrompt = "<doclang>";

std::optional<std::string_view> name_of(int member, std::span<const NamedMember> members) {
  for (const auto& entry : members) {
    if (entry.member == member) return entry.name;
  }
  return std::nullopt;
}

std::optional<int> member_named(std::string_view raw, std::span<const NamedMember> members) {
  for (const auto& entry : members) {
    if (entry.name == raw) return entry.member;
  }
  return std::nullopt;
}

// One field docling sends as a closed enum beside its raw string. `typed` is
// the enum's wire value when the field is present; `typed_known` says it is
// a member other than UNSPECIFIED.
struct TypedAndRaw {
  std::string path;
  std::optional<int> typed;
  bool typed_known = false;
  std::string raw_path;
  std::optional<std::string> raw;
  std::span<const NamedMember> members;
  // docling's field accepts only the members, so a raw string alone must
  // name one.
  bool closed = false;
};

grpc::Status check_typed_and_raw(const TypedAndRaw& field, const std::string& surface) {
  if (field.typed.has_value() && !field.typed_known) {
    return option_rejected(field.path, parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                           std::to_string(*field.typed),
                           surface + ": " + field.path + " is not a known value");
  }
  if (!field.raw.has_value()) return grpc::Status::OK;
  const std::optional<int> named = member_named(*field.raw, field.members);
  if (!field.typed.has_value()) {
    if (named.has_value() || !field.closed) return grpc::Status::OK;
    return option_rejected(field.raw_path, parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                           *field.raw, surface + ": " + field.raw_path + " is not a known value");
  }
  if (!named.has_value()) {
    return option_rejected(field.raw_path, parsev1::OPTION_REJECTION_REASON_CONFLICT, *field.raw,
                           surface + ": " + field.raw_path +
                               " is not a known value for the set " + field.path);
  }
  if (*named != *field.typed) {
    return option_rejected(field.raw_path, parsev1::OPTION_REJECTION_REASON_CONFLICT, *field.raw,
                           surface + ": " + field.path + " and " + field.raw_path + " disagree");
  }
  return grpc::Status::OK;
}

template <typename Enum>
std::optional<int> present(bool has, Enum value) {
  return has ? std::optional<int>(static_cast<int>(value)) : std::nullopt;
}

std::optional<std::string> present(bool has, const std::string& value) {
  return has ? std::optional<std::string>(value) : std::nullopt;
}

grpc::Status validate_torch_dtype(const parsev1::EngineModelConfig& config,
                                  const std::string& path, const std::string& surface) {
  // torch_dtype is the raw string (field 3); torch_dtype_enum is the typed value.
  const auto dtype = config.torch_dtype_enum();
  return check_typed_and_raw(
      {.path = path + ".torch_dtype_enum",
       .typed = present(config.has_torch_dtype_enum(), dtype),
       .typed_known =
           parsev1::TorchDtype_IsValid(dtype) && dtype != parsev1::TORCH_DTYPE_UNSPECIFIED,
       .raw_path = path + ".torch_dtype",
       .raw = present(config.has_torch_dtype(), config.torch_dtype()),
       .members = kTorchDtypes},
      surface);
}

}  // namespace

grpc::Status validate_engine_overrides(const parsev1::VlmModelSpec& spec, const std::string& path,
                                       const std::string& surface) {
  for (int i = 0; i < spec.engine_overrides_size(); ++i) {
    const auto status = validate_torch_dtype(
        spec.engine_overrides(i).config(),
        path + ".engine_overrides[" + std::to_string(i) + "].config", surface);
    if (!status.ok()) return status;
  }
  return grpc::Status::OK;
}

grpc::Status validate_nemotron_parse(const parsev1::NemotronParseOptions& options,
                                     const std::string& path, const std::string& surface) {
  const auto passes = options.passes();
  if (auto status = check_typed_and_raw(
          {.path = path + ".passes",
           .typed = present(options.has_passes(), passes),
           .typed_known = parsev1::NemotronParsePasses_IsValid(passes) &&
                          passes != parsev1::NEMOTRON_PARSE_PASSES_UNSPECIFIED,
           .raw_path = path + ".passes_raw",
           .raw = present(options.has_passes_raw(), options.passes_raw()),
           .members = kNemotronPasses,
           .closed = true},
          surface);
      !status.ok()) {
    return status;
  }
  const auto regions = options.triple_regions();
  if (auto status = check_typed_and_raw(
          {.path = path + ".triple_regions",
           .typed = present(options.has_triple_regions(), regions),
           .typed_known = parsev1::NemotronParseTripleRegions_IsValid(regions) &&
                          regions != parsev1::NEMOTRON_PARSE_TRIPLE_REGIONS_UNSPECIFIED,
           .raw_path = path + ".triple_regions_raw",
           .raw = present(options.has_triple_regions_raw(), options.triple_regions_raw()),
           .members = kNemotronTripleRegions,
           .closed = true},
          surface);
      !status.ok()) {
    return status;
  }
  if (options.has_crop_batch_size() && options.crop_batch_size() < 1) {
    return option_rejected(path + ".crop_batch_size",
                           parsev1::OPTION_REJECTION_REASON_OUT_OF_RANGE,
                           std::to_string(options.crop_batch_size()),
                           surface + ": " + path + ".crop_batch_size must be >= 1");
  }
  return grpc::Status::OK;
}

std::optional<std::string_view> vlm_pipeline_preset_id(parsev1::VlmPipelinePreset preset) {
  return name_of(static_cast<int>(preset), kVlmPipelinePresets);
}

std::optional<parsev1::VlmPipelinePreset> vlm_pipeline_preset_named(std::string_view id) {
  const auto member = member_named(id, kVlmPipelinePresets);
  if (!member) return std::nullopt;
  return static_cast<parsev1::VlmPipelinePreset>(*member);
}

grpc::Status validate_vlm_pipeline_preset(const parsev1::ConvertDocumentOptions& options,
                                          const std::string& surface) {
  const auto preset = options.vlm_pipeline_preset_enum();
  // The raw id is open: a docling id this enum does not have is forwarded
  // as the model name, so it is not closed.
  return check_typed_and_raw(
      {.path = "vlm_pipeline_preset_enum",
       .typed = present(options.has_vlm_pipeline_preset_enum(), preset),
       .typed_known = vlm_pipeline_preset_id(preset).has_value(),
       .raw_path = "vlm_pipeline_preset",
       .raw = options.has_vlm_pipeline_preset() && !options.vlm_pipeline_preset().empty()
                  ? std::optional<std::string>(options.vlm_pipeline_preset())
                  : std::nullopt,
       .members = kVlmPipelinePresets},
      surface);
}

std::optional<parsev1::VlmPipelinePreset> selected_vlm_pipeline_preset(
    const parsev1::ConvertDocumentOptions& options) {
  if (options.has_vlm_pipeline_preset_enum() &&
      vlm_pipeline_preset_id(options.vlm_pipeline_preset_enum()).has_value()) {
    return options.vlm_pipeline_preset_enum();
  }
  if (options.has_vlm_pipeline_preset() && !options.vlm_pipeline_preset().empty()) {
    return vlm_pipeline_preset_named(options.vlm_pipeline_preset());
  }
  return std::nullopt;
}

std::optional<VlmPresetModel> vlm_preset_model(parsev1::VlmPipelinePreset preset) {
  // docling stage_model_specs GRANITE_DOCLING_V2_*_MODEL_SPEC_BASE.
  switch (preset) {
    case parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_500M:
      return VlmPresetModel{vlmv1::VLM_PRESET_GRANITE_DOCLING_V2_500M,
                            "ibm-granite/granite-docling-v2-500m",
                            parsev1::RESPONSE_FORMAT_DOCLANG, kDocLangPagePrompt};
    case parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_2B:
      return VlmPresetModel{vlmv1::VLM_PRESET_GRANITE_DOCLING_V2_2B,
                            "ibm-granite/granite-docling-v2-2b",
                            parsev1::RESPONSE_FORMAT_DOCLANG, kDocLangPagePrompt};
    default:
      return std::nullopt;
  }
}

std::optional<std::string_view> doclang_task_name(parsev1::DocLangTask task) {
  return name_of(static_cast<int>(task), kDocLangTasks);
}

grpc::Status validate_doclang(const parsev1::DocLangOptions& options, const std::string& path,
                              std::optional<parsev1::ResponseFormat> format,
                              const std::string& surface) {
  if (!options.has_doclang_tasks()) return grpc::Status::OK;
  const std::string tasks_path = path + ".doclang_tasks";
  const auto& tasks = options.doclang_tasks();
  if (tasks.values_size() > 0 && tasks.values_raw_size() > 0) {
    return option_rejected(tasks_path, parsev1::OPTION_REJECTION_REASON_CONFLICT,
                           std::string(),
                           surface + ": " + tasks_path +
                               ".values and .values_raw are mutually exclusive");
  }
  if (tasks.values_size() == 0 && tasks.values_raw_size() == 0) {
    return option_rejected(tasks_path, parsev1::OPTION_REJECTION_REASON_INVALID, std::string(),
                           surface + ": " + tasks_path +
                               " must name at least one task; leave it unset to convert "
                               "the full page");
  }
  for (int i = 0; i < tasks.values_size(); ++i) {
    const auto value = tasks.values(i);
    if (!doclang_task_name(value).has_value()) {
      const std::string item = tasks_path + ".values[" + std::to_string(i) + "]";
      return option_rejected(item, parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                             std::to_string(static_cast<int>(value)),
                             surface + ": " + item + " is not a known DocLangTask");
    }
  }
  for (int i = 0; i < tasks.values_raw_size(); ++i) {
    if (!member_named(tasks.values_raw(i), kDocLangTasks).has_value()) {
      const std::string item = tasks_path + ".values_raw[" + std::to_string(i) + "]";
      return option_rejected(item, parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                             tasks.values_raw(i),
                             surface + ": " + item + " '" + tasks.values_raw(i) +
                                 "' is not a docling DocLangTask");
    }
  }
  if (format != parsev1::RESPONSE_FORMAT_DOCLANG) {
    const std::string named =
        format.has_value() ? parsev1::ResponseFormat_Name(*format) : "no response format";
    return option_rejected(tasks_path, parsev1::OPTION_REJECTION_REASON_CONFLICT, named,
                           surface + ": " + tasks_path +
                               " needs a model with the doclang response format; the model "
                               "spec names " + named);
  }
  return grpc::Status::OK;
}

std::optional<std::vector<parsev1::DocLangTask>> doclang_tasks(
    const parsev1::DocLangOptions& options) {
  if (!options.has_doclang_tasks()) return std::nullopt;
  std::vector<parsev1::DocLangTask> out;
  const auto add = [&out](parsev1::DocLangTask task) {
    if (std::find(out.begin(), out.end(), task) == out.end()) out.push_back(task);
  };
  const auto& tasks = options.doclang_tasks();
  for (int i = 0; i < tasks.values_size(); ++i) add(tasks.values(i));
  for (const auto& raw : tasks.values_raw()) {
    if (const auto member = member_named(raw, kDocLangTasks)) {
      add(static_cast<parsev1::DocLangTask>(*member));
    }
  }
  return out;
}

std::string doclang_prompt(const std::vector<parsev1::DocLangTask>& tasks) {
  std::string prompt(kDocLangPagePrompt);
  if (tasks.empty()) return prompt;
  prompt += " [";
  bool first = true;
  for (const auto task : tasks) {
    const auto name = doclang_task_name(task);
    if (!name) continue;
    if (!first) prompt += ", ";
    first = false;
    prompt += "<";
    prompt += *name;
    prompt += ">";
  }
  prompt += "]";
  return prompt;
}

vlmv1::DocLangOptions collector_doclang(const parsev1::DocLangOptions& options) {
  vlmv1::DocLangOptions out;
  const auto tasks = doclang_tasks(options);
  if (!tasks.has_value()) return out;
  auto* selection = out.mutable_doclang_tasks();
  for (const auto task : *tasks) {
    selection->add_values(static_cast<vlmv1::DocLangTask>(static_cast<int>(task)));
  }
  return out;
}

vlmv1::NemotronParseOptions collector_nemotron_parse(
    const parsev1::NemotronParseOptions& options) {
  vlmv1::NemotronParseOptions out;
  std::optional<int> passes = present(options.has_passes(), options.passes());
  if (!passes && options.has_passes_raw()) {
    passes = member_named(options.passes_raw(), kNemotronPasses);
  }
  switch (passes.value_or(parsev1::NEMOTRON_PARSE_PASSES_UNSPECIFIED)) {
    case parsev1::NEMOTRON_PARSE_PASSES_SINGLE:
      out.set_passes(vlmv1::NEMOTRON_PARSE_PASSES_SINGLE);
      break;
    case parsev1::NEMOTRON_PARSE_PASSES_DOUBLE:
      out.set_passes(vlmv1::NEMOTRON_PARSE_PASSES_DOUBLE);
      break;
    case parsev1::NEMOTRON_PARSE_PASSES_TRIPLE:
      out.set_passes(vlmv1::NEMOTRON_PARSE_PASSES_TRIPLE);
      break;
    default:
      break;
  }
  std::optional<int> regions = present(options.has_triple_regions(), options.triple_regions());
  if (!regions && options.has_triple_regions_raw()) {
    regions = member_named(options.triple_regions_raw(), kNemotronTripleRegions);
  }
  switch (regions.value_or(parsev1::NEMOTRON_PARSE_TRIPLE_REGIONS_UNSPECIFIED)) {
    case parsev1::NEMOTRON_PARSE_TRIPLE_REGIONS_DETECTOR:
      out.set_triple_regions(vlmv1::NEMOTRON_PARSE_TRIPLE_REGIONS_DETECTOR);
      break;
    case parsev1::NEMOTRON_PARSE_TRIPLE_REGIONS_UNION:
      out.set_triple_regions(vlmv1::NEMOTRON_PARSE_TRIPLE_REGIONS_UNION);
      break;
    default:
      break;
  }
  if (options.has_crop_batch_size()) {
    out.set_crop_batch_size(static_cast<uint32_t>(options.crop_batch_size()));
  }
  return out;
}

}  // namespace grparse
