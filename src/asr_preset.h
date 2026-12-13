#pragma once

// ConvertDocumentOptions.asr_preset (field 89) and its raw companion
// asr_preset_raw (field 90): docling slim 2.158.0's
// ConvertDocumentsOptions.asr_preset (#5546). The AsrPreset enum is the
// "default" id plus the 74 registry ids; a preset other than "default"
// selects the AsrModelType member of the same name and reaches grpc-asr as
// TranscribeOptions.model_type. An id the enum lacks travels as the raw name
// and reaches grpc-asr as model_type_raw. Nothing here defaults a model.

#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <grpcpp/support/status.h>

#include "ai/pipestream/parse/v1/parse_types.pb.h"

namespace grparse {

struct AsrPresetEntry {
  ai::pipestream::parse::v1::AsrPreset preset;
  // The docling id: "default" or an AsrModelType value.
  std::string_view id;
  // The AsrModelType the preset selects; empty for "default", which names no
  // model and leaves the deployment's own.
  std::optional<ai::pipestream::parse::v1::AsrModelType> model_type;
};

// Every AsrPreset except UNSPECIFIED, in tag order.
std::span<const AsrPresetEntry> asr_preset_table();

// The docling id of a preset; empty for UNSPECIFIED or a value outside the enum.
std::optional<std::string_view> asr_preset_id(ai::pipestream::parse::v1::AsrPreset preset);

// The preset a docling id names; empty for any other string.
std::optional<ai::pipestream::parse::v1::AsrPreset> asr_preset_named(std::string_view id);

// The option check of asr_preset and asr_preset_raw. INVALID_ARGUMENT with a
// typed OptionRejection for:
// - asr_preset UNSPECIFIED or outside the enum: UNKNOWN_VALUE on asr_preset;
// - asr_preset_raw naming an AsrPreset member, or empty: INVALID on
//   asr_preset_raw (the typed field carries those ids);
// - both set: CONFLICT on asr_preset_raw;
// - either set while asr_options already selects a model or engine (model,
//   model_type, model_type_raw, remote, transformers, mlx_whisper,
//   native_whisper, mlx_audio): CONFLICT on asr_options.
grpc::Status validate_asr_preset(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);

// The AsrPipelineOptions an audio or video request forwards: asr_options as
// sent, with the preset applied. A typed preset other than DEFAULT sets
// model_type; DEFAULT sets nothing; the raw name sets model_type_raw. Runs
// validate_asr_preset first and returns its status. `*out` stays empty when
// the request carries neither asr_options nor a preset that selects a model.
grpc::Status resolve_asr_options(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface,
    std::optional<ai::pipestream::parse::v1::AsrPipelineOptions>* out);

}  // namespace grparse
