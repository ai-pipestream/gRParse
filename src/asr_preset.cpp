#include "asr_preset.h"

#include <algorithm>
#include <array>
#include <string>

#include "option_rejection.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace grparse {
namespace {

constexpr std::string_view kPresetPath = "asr_preset";
constexpr std::string_view kRawPath = "asr_preset_raw";
constexpr std::string_view kOptionsPath = "asr_options";

constexpr std::array<AsrPresetEntry, 75> kTable = {{
    {parsev1::ASR_PRESET_DEFAULT, "default", std::nullopt},
    {parsev1::ASR_PRESET_GRANITE_SPEECH_5_0_2B, "granite_speech_5_0_2b", parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_5_0_2B},
    {parsev1::ASR_PRESET_GRANITE_SPEECH_5_0_470M_TURBOCTC, "granite_speech_5_0_470m_turboctc", parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_5_0_470M_TURBOCTC},
    {parsev1::ASR_PRESET_GRANITE_SPEECH_5_0_470M_TURBOCTC_NC, "granite_speech_5_0_470m_turboctc_nc", parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_5_0_470M_TURBOCTC_NC},
    {parsev1::ASR_PRESET_GRANITE_SPEECH_4_1_2B, "granite_speech_4_1_2b", parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_4_1_2B},
    {parsev1::ASR_PRESET_GRANITE_SPEECH_4_1_2B_PLUS, "granite_speech_4_1_2b_plus", parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_4_1_2B_PLUS},
    {parsev1::ASR_PRESET_NEMOTRON_SPEECH_STREAMING_EN_0_6B, "nemotron_speech_streaming_en_0_6b", parsev1::ASR_MODEL_TYPE_NEMOTRON_SPEECH_STREAMING_EN_0_6B},
    {parsev1::ASR_PRESET_PARAKEET_CTC_1_1B, "parakeet_ctc_1_1b", parsev1::ASR_MODEL_TYPE_PARAKEET_CTC_1_1B},
    {parsev1::ASR_PRESET_GRANITE_4_0_1B_SPEECH, "granite_4_0_1b_speech", parsev1::ASR_MODEL_TYPE_GRANITE_4_0_1B_SPEECH},
    {parsev1::ASR_PRESET_NEMOTRON_3_5_ASR_STREAMING, "nemotron_3_5_asr_streaming", parsev1::ASR_MODEL_TYPE_NEMOTRON_3_5_ASR_STREAMING},
    {parsev1::ASR_PRESET_WHISPER_TINY, "whisper_tiny", parsev1::ASR_MODEL_TYPE_WHISPER_TINY},
    {parsev1::ASR_PRESET_WHISPER_BASE, "whisper_base", parsev1::ASR_MODEL_TYPE_WHISPER_BASE},
    {parsev1::ASR_PRESET_WHISPER_SMALL, "whisper_small", parsev1::ASR_MODEL_TYPE_WHISPER_SMALL},
    {parsev1::ASR_PRESET_WHISPER_MEDIUM, "whisper_medium", parsev1::ASR_MODEL_TYPE_WHISPER_MEDIUM},
    {parsev1::ASR_PRESET_WHISPER_LARGE, "whisper_large", parsev1::ASR_MODEL_TYPE_WHISPER_LARGE},
    {parsev1::ASR_PRESET_WHISPER_TURBO, "whisper_turbo", parsev1::ASR_MODEL_TYPE_WHISPER_TURBO},
    {parsev1::ASR_PRESET_WHISPER_TINY_TRANSFORMERS, "whisper_tiny_transformers", parsev1::ASR_MODEL_TYPE_WHISPER_TINY_TRANSFORMERS},
    {parsev1::ASR_PRESET_WHISPER_BASE_TRANSFORMERS, "whisper_base_transformers", parsev1::ASR_MODEL_TYPE_WHISPER_BASE_TRANSFORMERS},
    {parsev1::ASR_PRESET_WHISPER_SMALL_TRANSFORMERS, "whisper_small_transformers", parsev1::ASR_MODEL_TYPE_WHISPER_SMALL_TRANSFORMERS},
    {parsev1::ASR_PRESET_WHISPER_MEDIUM_TRANSFORMERS, "whisper_medium_transformers", parsev1::ASR_MODEL_TYPE_WHISPER_MEDIUM_TRANSFORMERS},
    {parsev1::ASR_PRESET_WHISPER_LARGE_TRANSFORMERS, "whisper_large_transformers", parsev1::ASR_MODEL_TYPE_WHISPER_LARGE_TRANSFORMERS},
    {parsev1::ASR_PRESET_WHISPER_TURBO_TRANSFORMERS, "whisper_turbo_transformers", parsev1::ASR_MODEL_TYPE_WHISPER_TURBO_TRANSFORMERS},
    {parsev1::ASR_PRESET_WHISPER_TINY_MLX, "whisper_tiny_mlx", parsev1::ASR_MODEL_TYPE_WHISPER_TINY_MLX},
    {parsev1::ASR_PRESET_WHISPER_SMALL_MLX, "whisper_small_mlx", parsev1::ASR_MODEL_TYPE_WHISPER_SMALL_MLX},
    {parsev1::ASR_PRESET_WHISPER_MEDIUM_MLX, "whisper_medium_mlx", parsev1::ASR_MODEL_TYPE_WHISPER_MEDIUM_MLX},
    {parsev1::ASR_PRESET_WHISPER_BASE_MLX, "whisper_base_mlx", parsev1::ASR_MODEL_TYPE_WHISPER_BASE_MLX},
    {parsev1::ASR_PRESET_WHISPER_LARGE_MLX, "whisper_large_mlx", parsev1::ASR_MODEL_TYPE_WHISPER_LARGE_MLX},
    {parsev1::ASR_PRESET_WHISPER_TURBO_MLX, "whisper_turbo_mlx", parsev1::ASR_MODEL_TYPE_WHISPER_TURBO_MLX},
    {parsev1::ASR_PRESET_WHISPER_TINY_MLX_WHISPER, "whisper_tiny_mlx_whisper", parsev1::ASR_MODEL_TYPE_WHISPER_TINY_MLX_WHISPER},
    {parsev1::ASR_PRESET_WHISPER_SMALL_MLX_WHISPER, "whisper_small_mlx_whisper", parsev1::ASR_MODEL_TYPE_WHISPER_SMALL_MLX_WHISPER},
    {parsev1::ASR_PRESET_WHISPER_MEDIUM_MLX_WHISPER, "whisper_medium_mlx_whisper", parsev1::ASR_MODEL_TYPE_WHISPER_MEDIUM_MLX_WHISPER},
    {parsev1::ASR_PRESET_WHISPER_BASE_MLX_WHISPER, "whisper_base_mlx_whisper", parsev1::ASR_MODEL_TYPE_WHISPER_BASE_MLX_WHISPER},
    {parsev1::ASR_PRESET_WHISPER_LARGE_MLX_WHISPER, "whisper_large_mlx_whisper", parsev1::ASR_MODEL_TYPE_WHISPER_LARGE_MLX_WHISPER},
    {parsev1::ASR_PRESET_WHISPER_TURBO_MLX_WHISPER, "whisper_turbo_mlx_whisper", parsev1::ASR_MODEL_TYPE_WHISPER_TURBO_MLX_WHISPER},
    {parsev1::ASR_PRESET_WHISPER_TINY_MLX_AUDIO, "whisper_tiny_mlx_audio", parsev1::ASR_MODEL_TYPE_WHISPER_TINY_MLX_AUDIO},
    {parsev1::ASR_PRESET_GRANITE_SPEECH_4_1_2B_PLUS_MLX_AUDIO, "granite_speech_4_1_2b_plus_mlx_audio", parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_4_1_2B_PLUS_MLX_AUDIO},
    {parsev1::ASR_PRESET_GRANITE_SPEECH_5_0_2B_MLX_AUDIO, "granite_speech_5_0_2b_mlx_audio", parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_5_0_2B_MLX_AUDIO},
    {parsev1::ASR_PRESET_GRANITE_SPEECH_5_0_470M_TURBOCTC_MLX_AUDIO, "granite_speech_5_0_470m_turboctc_mlx_audio", parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_5_0_470M_TURBOCTC_MLX_AUDIO},
    {parsev1::ASR_PRESET_NEMOTRON_3_5_ASR_STREAMING_MLX_AUDIO, "nemotron_3_5_asr_streaming_mlx_audio", parsev1::ASR_MODEL_TYPE_NEMOTRON_3_5_ASR_STREAMING_MLX_AUDIO},
    {parsev1::ASR_PRESET_NEMOTRON_SPEECH_STREAMING_EN_0_6B_MLX_AUDIO, "nemotron_speech_streaming_en_0_6b_mlx_audio", parsev1::ASR_MODEL_TYPE_NEMOTRON_SPEECH_STREAMING_EN_0_6B_MLX_AUDIO},
    {parsev1::ASR_PRESET_PARAKEET_CTC_1_1B_MLX_AUDIO, "parakeet_ctc_1_1b_mlx_audio", parsev1::ASR_MODEL_TYPE_PARAKEET_CTC_1_1B_MLX_AUDIO},
    {parsev1::ASR_PRESET_GRANITE_SPEECH_4_1_2B_PLUS_TRANSFORMERS, "granite_speech_4_1_2b_plus_transformers", parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_4_1_2B_PLUS_TRANSFORMERS},
    {parsev1::ASR_PRESET_GRANITE_SPEECH_5_0_2B_TRANSFORMERS, "granite_speech_5_0_2b_transformers", parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_5_0_2B_TRANSFORMERS},
    {parsev1::ASR_PRESET_GRANITE_SPEECH_5_0_470M_TURBOCTC_TRANSFORMERS, "granite_speech_5_0_470m_turboctc_transformers", parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_5_0_470M_TURBOCTC_TRANSFORMERS},
    {parsev1::ASR_PRESET_NEMOTRON_3_5_ASR_STREAMING_TRANSFORMERS, "nemotron_3_5_asr_streaming_transformers", parsev1::ASR_MODEL_TYPE_NEMOTRON_3_5_ASR_STREAMING_TRANSFORMERS},
    {parsev1::ASR_PRESET_NEMOTRON_SPEECH_STREAMING_EN_0_6B_TRANSFORMERS, "nemotron_speech_streaming_en_0_6b_transformers", parsev1::ASR_MODEL_TYPE_NEMOTRON_SPEECH_STREAMING_EN_0_6B_TRANSFORMERS},
    {parsev1::ASR_PRESET_PARAKEET_CTC_1_1B_TRANSFORMERS, "parakeet_ctc_1_1b_transformers", parsev1::ASR_MODEL_TYPE_PARAKEET_CTC_1_1B_TRANSFORMERS},
    {parsev1::ASR_PRESET_WHISPER_TINY_NATIVE, "whisper_tiny_native", parsev1::ASR_MODEL_TYPE_WHISPER_TINY_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_SMALL_NATIVE, "whisper_small_native", parsev1::ASR_MODEL_TYPE_WHISPER_SMALL_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_MEDIUM_NATIVE, "whisper_medium_native", parsev1::ASR_MODEL_TYPE_WHISPER_MEDIUM_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_BASE_NATIVE, "whisper_base_native", parsev1::ASR_MODEL_TYPE_WHISPER_BASE_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_LARGE_NATIVE, "whisper_large_native", parsev1::ASR_MODEL_TYPE_WHISPER_LARGE_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_TURBO_NATIVE, "whisper_turbo_native", parsev1::ASR_MODEL_TYPE_WHISPER_TURBO_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_TINY_EN_NATIVE, "whisper_tiny_en_native", parsev1::ASR_MODEL_TYPE_WHISPER_TINY_EN_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_BASE_EN_NATIVE, "whisper_base_en_native", parsev1::ASR_MODEL_TYPE_WHISPER_BASE_EN_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_SMALL_EN_NATIVE, "whisper_small_en_native", parsev1::ASR_MODEL_TYPE_WHISPER_SMALL_EN_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_MEDIUM_EN_NATIVE, "whisper_medium_en_native", parsev1::ASR_MODEL_TYPE_WHISPER_MEDIUM_EN_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_DISTIL_SMALL_EN_NATIVE, "whisper_distil_small_en_native", parsev1::ASR_MODEL_TYPE_WHISPER_DISTIL_SMALL_EN_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_DISTIL_MEDIUM_EN_NATIVE, "whisper_distil_medium_en_native", parsev1::ASR_MODEL_TYPE_WHISPER_DISTIL_MEDIUM_EN_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_DISTIL_LARGE_V3_NATIVE, "whisper_distil_large_v3_native", parsev1::ASR_MODEL_TYPE_WHISPER_DISTIL_LARGE_V3_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_DISTIL_LARGE_V3_5_NATIVE, "whisper_distil_large_v3_5_native", parsev1::ASR_MODEL_TYPE_WHISPER_DISTIL_LARGE_V3_5_NATIVE},
    {parsev1::ASR_PRESET_WHISPER_TINY_S2T, "whisper_tiny_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_TINY_S2T},
    {parsev1::ASR_PRESET_WHISPER_TINY_EN_S2T, "whisper_tiny_en_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_TINY_EN_S2T},
    {parsev1::ASR_PRESET_WHISPER_BASE_S2T, "whisper_base_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_BASE_S2T},
    {parsev1::ASR_PRESET_WHISPER_BASE_EN_S2T, "whisper_base_en_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_BASE_EN_S2T},
    {parsev1::ASR_PRESET_WHISPER_SMALL_S2T, "whisper_small_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_SMALL_S2T},
    {parsev1::ASR_PRESET_WHISPER_SMALL_EN_S2T, "whisper_small_en_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_SMALL_EN_S2T},
    {parsev1::ASR_PRESET_WHISPER_DISTIL_SMALL_EN_S2T, "whisper_distil_small_en_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_DISTIL_SMALL_EN_S2T},
    {parsev1::ASR_PRESET_WHISPER_MEDIUM_S2T, "whisper_medium_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_MEDIUM_S2T},
    {parsev1::ASR_PRESET_WHISPER_MEDIUM_EN_S2T, "whisper_medium_en_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_MEDIUM_EN_S2T},
    {parsev1::ASR_PRESET_WHISPER_DISTIL_MEDIUM_EN_S2T, "whisper_distil_medium_en_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_DISTIL_MEDIUM_EN_S2T},
    {parsev1::ASR_PRESET_WHISPER_LARGE_V3_S2T, "whisper_large_v3_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_LARGE_V3_S2T},
    {parsev1::ASR_PRESET_WHISPER_DISTIL_LARGE_V3_S2T, "whisper_distil_large_v3_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_DISTIL_LARGE_V3_S2T},
    {parsev1::ASR_PRESET_WHISPER_DISTIL_LARGE_V3_5_S2T, "whisper_distil_large_v3_5_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_DISTIL_LARGE_V3_5_S2T},
    {parsev1::ASR_PRESET_WHISPER_LARGE_V3_TURBO_S2T, "whisper_large_v3_turbo_s2t", parsev1::ASR_MODEL_TYPE_WHISPER_LARGE_V3_TURBO_S2T},
}};

// The first selector asr_options carries, or empty: a preset names the model
// and engine, so a second selector is a conflict, never a silent winner.
std::optional<std::string_view> asr_options_selector(const parsev1::AsrPipelineOptions& asr) {
  if (asr.has_model()) return "model";
  if (asr.has_model_type()) return "model_type";
  if (asr.has_model_type_raw()) return "model_type_raw";
  if (asr.has_remote()) return "remote";
  if (asr.has_transformers()) return "transformers";
  if (asr.has_mlx_whisper()) return "mlx_whisper";
  if (asr.has_native_whisper()) return "native_whisper";
  if (asr.has_mlx_audio()) return "mlx_audio";
  return std::nullopt;
}

}  // namespace

std::span<const AsrPresetEntry> asr_preset_table() { return kTable; }

std::optional<std::string_view> asr_preset_id(parsev1::AsrPreset preset) {
  const auto it = std::ranges::find(kTable, preset, &AsrPresetEntry::preset);
  if (it == kTable.end()) return std::nullopt;
  return it->id;
}

std::optional<parsev1::AsrPreset> asr_preset_named(std::string_view id) {
  const auto it = std::ranges::find(kTable, id, &AsrPresetEntry::id);
  if (it == kTable.end()) return std::nullopt;
  return it->preset;
}

grpc::Status validate_asr_preset(const parsev1::ConvertDocumentOptions& options,
                                 const std::string& surface) {
  if (options.has_asr_preset()) {
    const parsev1::AsrPreset preset = options.asr_preset();
    if (!asr_preset_id(preset).has_value()) {
      return option_rejected(std::string(kPresetPath),
                             parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                             std::to_string(static_cast<int>(preset)),
                             surface + ": asr_preset is unspecified or not a known AsrPreset");
    }
  }
  if (options.has_asr_preset_raw()) {
    const std::string& raw = options.asr_preset_raw();
    if (raw.empty()) {
      return option_rejected(std::string(kRawPath), parsev1::OPTION_REJECTION_REASON_INVALID, raw,
                             surface + ": asr_preset_raw is empty; name an ASR preset id or "
                                       "leave it unset");
    }
    if (asr_preset_named(raw).has_value()) {
      return option_rejected(std::string(kRawPath), parsev1::OPTION_REJECTION_REASON_INVALID, raw,
                             surface + ": asr_preset_raw '" + raw +
                                 "' is an AsrPreset member; set asr_preset instead (the raw name "
                                 "is only for an id the enum lacks)");
    }
  }
  if (options.has_asr_preset() && options.has_asr_preset_raw()) {
    return option_rejected(std::string(kRawPath), parsev1::OPTION_REJECTION_REASON_CONFLICT,
                           options.asr_preset_raw(),
                           surface + ": asr_preset and asr_preset_raw are mutually exclusive");
  }
  if ((options.has_asr_preset() || options.has_asr_preset_raw()) && options.has_asr_options()) {
    if (const auto selector = asr_options_selector(options.asr_options())) {
      const std::string preset_path(options.has_asr_preset() ? kPresetPath : kRawPath);
      return option_rejected(std::string(kOptionsPath),
                             parsev1::OPTION_REJECTION_REASON_CONFLICT, std::string(*selector),
                             surface + ": " + preset_path + " selects the ASR model, so asr_options." +
                                 std::string(*selector) + " must not select one as well");
    }
  }
  return grpc::Status::OK;
}

grpc::Status resolve_asr_options(const parsev1::ConvertDocumentOptions& options,
                                 const std::string& surface,
                                 std::optional<parsev1::AsrPipelineOptions>* out) {
  out->reset();
  if (grpc::Status status = validate_asr_preset(options, surface); !status.ok()) return status;
  if (options.has_asr_options()) *out = options.asr_options();
  if (options.has_asr_preset()) {
    const auto it = std::ranges::find(kTable, options.asr_preset(), &AsrPresetEntry::preset);
    if (it->model_type.has_value()) {
      if (!out->has_value()) out->emplace();
      (*out)->set_model_type(*it->model_type);
    }
  } else if (options.has_asr_preset_raw()) {
    if (!out->has_value()) out->emplace();
    (*out)->set_model_type_raw(options.asr_preset_raw());
  }
  return grpc::Status::OK;
}

}  // namespace grparse
