// Proves ConvertDocumentOptions.asr_preset (field 89) and asr_preset_raw
// (field 90), docling slim 2.158.0 #5546, and the 28 AsrModelType values added
// for the registry ids gRParse lacked (tags 49 to 76). Every check is on
// protobuf messages: the descriptors against docling's registry ids, the
// typed option rejections, the wire bytes, and the TranscribeOptions a fake
// grpc-asr peer receives.

#include <algorithm>
#include <cctype>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <grpcpp/grpcpp.h>

#include "../src/asr_preset.h"
#include "../src/source_parse.h"
#include "ai/pipestream/asr/v1/asr_service.grpc.pb.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "google/rpc/status.pb.h"
#include "grparse/document_collectors.h"
#include "support/check.h"

namespace asrv1 = ai::pipestream::asr::v1;
namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using grparse_test::require;
using grparse_test::require_equal;

constexpr const char* kSurface = "ConvertSource";

// docling slim 2.158.0 AsrModelType values, which are also the keys of its
// _ASR_PRESETS registry, in registry order. Copied from docling v2.158.0
// docling/datamodel/asr_model_specs.py and asr_preset_registry.py.
const std::vector<std::string_view> kRegistryIds = {
    "granite_speech_5_0_2b",
    "granite_speech_5_0_470m_turboctc",
    "granite_speech_5_0_470m_turboctc_nc",
    "granite_speech_4_1_2b",
    "granite_speech_4_1_2b_plus",
    "nemotron_speech_streaming_en_0_6b",
    "parakeet_ctc_1_1b",
    "granite_4_0_1b_speech",
    "nemotron_3_5_asr_streaming",
    "whisper_tiny",
    "whisper_base",
    "whisper_small",
    "whisper_medium",
    "whisper_large",
    "whisper_turbo",
    "whisper_tiny_transformers",
    "whisper_base_transformers",
    "whisper_small_transformers",
    "whisper_medium_transformers",
    "whisper_large_transformers",
    "whisper_turbo_transformers",
    "whisper_tiny_mlx",
    "whisper_small_mlx",
    "whisper_medium_mlx",
    "whisper_base_mlx",
    "whisper_large_mlx",
    "whisper_turbo_mlx",
    "whisper_tiny_mlx_whisper",
    "whisper_small_mlx_whisper",
    "whisper_medium_mlx_whisper",
    "whisper_base_mlx_whisper",
    "whisper_large_mlx_whisper",
    "whisper_turbo_mlx_whisper",
    "whisper_tiny_mlx_audio",
    "granite_speech_4_1_2b_plus_mlx_audio",
    "granite_speech_5_0_2b_mlx_audio",
    "granite_speech_5_0_470m_turboctc_mlx_audio",
    "nemotron_3_5_asr_streaming_mlx_audio",
    "nemotron_speech_streaming_en_0_6b_mlx_audio",
    "parakeet_ctc_1_1b_mlx_audio",
    "granite_speech_4_1_2b_plus_transformers",
    "granite_speech_5_0_2b_transformers",
    "granite_speech_5_0_470m_turboctc_transformers",
    "nemotron_3_5_asr_streaming_transformers",
    "nemotron_speech_streaming_en_0_6b_transformers",
    "parakeet_ctc_1_1b_transformers",
    "whisper_tiny_native",
    "whisper_small_native",
    "whisper_medium_native",
    "whisper_base_native",
    "whisper_large_native",
    "whisper_turbo_native",
    "whisper_tiny_en_native",
    "whisper_base_en_native",
    "whisper_small_en_native",
    "whisper_medium_en_native",
    "whisper_distil_small_en_native",
    "whisper_distil_medium_en_native",
    "whisper_distil_large_v3_native",
    "whisper_distil_large_v3_5_native",
    "whisper_tiny_s2t",
    "whisper_tiny_en_s2t",
    "whisper_base_s2t",
    "whisper_base_en_s2t",
    "whisper_small_s2t",
    "whisper_small_en_s2t",
    "whisper_distil_small_en_s2t",
    "whisper_medium_s2t",
    "whisper_medium_en_s2t",
    "whisper_distil_medium_en_s2t",
    "whisper_large_v3_s2t",
    "whisper_distil_large_v3_s2t",
    "whisper_distil_large_v3_5_s2t",
    "whisper_large_v3_turbo_s2t",
};

// The AsrModelType tags added for the ids gRParse lacked, by docling id.
struct NewModelType {
  int tag;
  std::string_view id;
};
const std::vector<NewModelType> kNewModelTypes = {
    {49, "whisper_tiny_native"},
    {50, "whisper_small_native"},
    {51, "whisper_medium_native"},
    {52, "whisper_base_native"},
    {53, "whisper_large_native"},
    {54, "whisper_turbo_native"},
    {55, "whisper_tiny_en_native"},
    {56, "whisper_base_en_native"},
    {57, "whisper_small_en_native"},
    {58, "whisper_medium_en_native"},
    {59, "whisper_distil_small_en_native"},
    {60, "whisper_distil_medium_en_native"},
    {61, "whisper_distil_large_v3_native"},
    {62, "whisper_distil_large_v3_5_native"},
    {63, "whisper_tiny_s2t"},
    {64, "whisper_tiny_en_s2t"},
    {65, "whisper_base_s2t"},
    {66, "whisper_base_en_s2t"},
    {67, "whisper_small_s2t"},
    {68, "whisper_small_en_s2t"},
    {69, "whisper_distil_small_en_s2t"},
    {70, "whisper_medium_s2t"},
    {71, "whisper_medium_en_s2t"},
    {72, "whisper_distil_medium_en_s2t"},
    {73, "whisper_large_v3_s2t"},
    {74, "whisper_distil_large_v3_s2t"},
    {75, "whisper_distil_large_v3_5_s2t"},
    {76, "whisper_large_v3_turbo_s2t"},
};

std::string upper(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return out;
}

std::string hex(std::string_view bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  for (const unsigned char byte : bytes) {
    out += kDigits[byte >> 4];
    out += kDigits[byte & 0xf];
  }
  return out;
}

parsev1::OptionRejection rejection_of(const grpc::Status& status) {
  google::rpc::Status rich;
  require(rich.ParseFromString(status.error_details()), "error_details is a google.rpc.Status");
  require(rich.details_size() == 1, "the rich status carries one detail");
  parsev1::OptionRejection rejection;
  require(rich.details(0).UnpackTo(&rejection), "the detail is an OptionRejection");
  return rejection;
}

// The full option check rejects `options` as INVALID_ARGUMENT on `path` for
// `reason`, naming `value`.
void require_rejected(const parsev1::ConvertDocumentOptions& options,
                      parsev1::OptionRejectionReason reason, std::string_view path,
                      std::string_view value, std::string_view what) {
  const grpc::Status status = grparse::validate_options(options, kSurface);
  require(!status.ok(), std::string(what) + ": rejected");
  require_equal(static_cast<int>(status.error_code()),
                static_cast<int>(grpc::StatusCode::INVALID_ARGUMENT),
                std::string(what) + ": INVALID_ARGUMENT");
  const auto rejection = rejection_of(status);
  require(rejection.reason() == reason,
          std::string(what) + ": reason " +
              parsev1::OptionRejectionReason_Name(rejection.reason()) + " (" +
              status.error_message() + ")");
  require_equal(rejection.option_path(), std::string(path), std::string(what) + ": option path");
  require_equal(rejection.rejected_value_raw(), std::string(value),
                std::string(what) + ": rejected value");
}

void require_accepted(const parsev1::ConvertDocumentOptions& options, std::string_view what) {
  const grpc::Status status = grparse::validate_options(options, kSurface);
  require(status.ok(), std::string(what) + ": accepted (" + status.error_message() + ")");
}

void verify_registry_is_74_distinct_ids() {
  require_equal(static_cast<int>(kRegistryIds.size()), 74, "docling 2.158.0 has 74 ASR presets");
  std::vector<std::string_view> sorted = kRegistryIds;
  std::sort(sorted.begin(), sorted.end());
  require(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end(),
          "registry ids are distinct");
}

void verify_model_type_enum() {
  const auto* model_types = parsev1::AsrModelType_descriptor();
  // UNSPECIFIED, the 74 docling members and the two engine selectors.
  require_equal(model_types->value_count(), 77, "AsrModelType has 77 values (tags 0 to 76)");
  for (const std::string_view id : kRegistryIds) {
    const auto* value = model_types->FindValueByName("ASR_MODEL_TYPE_" + upper(id));
    require(value != nullptr, "AsrModelType has a member for docling id " + std::string(id));
    require(value->number() != 13 && value->number() != 14,
            "docling id " + std::string(id) + " is not an engine selector tag");
  }
  // Keep the engine selectors where they were.
  require_equal(model_types->FindValueByName("ASR_MODEL_TYPE_WHISPER_NATIVE")->number(), 13,
                "WHISPER_NATIVE stays at 13");
  require_equal(model_types->FindValueByName("ASR_MODEL_TYPE_WHISPER_S2T")->number(), 14,
                "WHISPER_S2T stays at 14");
  require(std::find(kRegistryIds.begin(), kRegistryIds.end(), "whisper_native") ==
              kRegistryIds.end(),
          "whisper_native is not a docling preset id");
  // The 28 added values sit at fresh tags 49 to 76, one per tag.
  require_equal(static_cast<int>(kNewModelTypes.size()), 28, "28 values were added");
  for (std::size_t i = 0; i < kNewModelTypes.size(); ++i) {
    const auto& added = kNewModelTypes[i];
    require_equal(added.tag, 49 + static_cast<int>(i), "added tags run 49 to 76 in order");
    const auto* value = model_types->FindValueByNumber(added.tag);
    require(value != nullptr, "tag " + std::to_string(added.tag) + " exists");
    require_equal(std::string(value->name()), "ASR_MODEL_TYPE_" + upper(added.id),
                  "tag " + std::to_string(added.tag) + " is docling id " + std::string(added.id));
    require(std::find(kRegistryIds.begin(), kRegistryIds.end(), added.id) != kRegistryIds.end(),
            "added id " + std::string(added.id) + " is a registry id");
  }
  require(model_types->FindValueByNumber(77) == nullptr, "there is no tag 77");
  // Every member is valid on the wire, and a tag past the end is not a known value.
  require(parsev1::AsrModelType_IsValid(76) && !parsev1::AsrModelType_IsValid(77),
          "AsrModelType is valid up to 76");
  // The peer contract carries the same tags, which are cast one to one.
  for (int i = 0; i < model_types->value_count(); ++i) {
    const auto* value = model_types->value(i);
    const auto* peer = asrv1::AsrModelType_descriptor()->FindValueByName(value->name());
    require(peer != nullptr && peer->number() == value->number(),
            "grpc-asr has " + std::string(value->name()) + " at the same tag");
  }
  require_equal(asrv1::AsrModelType_descriptor()->value_count(), model_types->value_count(),
                "grpc-asr has no extra AsrModelType value");
}

void verify_preset_enum_and_table() {
  const auto* presets = parsev1::AsrPreset_descriptor();
  require_equal(presets->value_count(), 76, "AsrPreset is UNSPECIFIED, default and 74 ids");
  require_equal(presets->FindValueByNumber(0)->name(), std::string("ASR_PRESET_UNSPECIFIED"),
                "tag 0 is UNSPECIFIED");
  require_equal(presets->FindValueByNumber(1)->name(), std::string("ASR_PRESET_DEFAULT"),
                "tag 1 is DEFAULT");
  const auto table = grparse::asr_preset_table();
  require_equal(static_cast<int>(table.size()), 75, "the table has default and 74 ids");
  require_equal(std::string(table[0].id), std::string("default"), "table starts at default");
  require(!table[0].model_type.has_value(), "default names no AsrModelType");
  for (std::size_t i = 0; i < kRegistryIds.size(); ++i) {
    const std::string id(kRegistryIds[i]);
    const auto& entry = table[i + 1];
    require_equal(std::string(entry.id), id, "table id at registry position " + std::to_string(i));
    require_equal(static_cast<int>(entry.preset), static_cast<int>(i) + 2,
                  "AsrPreset tag of " + id);
    require_equal(parsev1::AsrPreset_Name(entry.preset), "ASR_PRESET_" + upper(id),
                  "AsrPreset name of " + id);
    require(entry.model_type.has_value(), id + " selects an AsrModelType");
    require_equal(parsev1::AsrModelType_Name(*entry.model_type), "ASR_MODEL_TYPE_" + upper(id),
                  "AsrModelType of " + id);
    // Lookups both ways.
    require(grparse::asr_preset_named(id) == entry.preset, "named lookup of " + id);
    require(grparse::asr_preset_id(entry.preset) == std::string_view(id), "id lookup of " + id);
  }
  require(grparse::asr_preset_named("default") == parsev1::ASR_PRESET_DEFAULT,
          "default is named");
  require(grparse::asr_preset_id(parsev1::ASR_PRESET_DEFAULT) == std::string_view("default"),
          "default has an id");
  require(!grparse::asr_preset_id(parsev1::ASR_PRESET_UNSPECIFIED).has_value(),
          "UNSPECIFIED has no id");
  require(!grparse::asr_preset_id(static_cast<parsev1::AsrPreset>(76)).has_value(),
          "a tag past the end has no id");
  for (const char* bad : {"", "DEFAULT", "Whisper_Tiny", "whisper_tiny ", "whisper_huge",
                          "whisper_native", "whisper_s2t", "future_asr"}) {
    require(!grparse::asr_preset_named(bad).has_value(),
            std::string("'") + bad + "' is not a preset id");
  }
}

void verify_fields_and_wire() {
  const auto* options = parsev1::ConvertDocumentOptions::descriptor();
  const auto* preset = options->FindFieldByName("asr_preset");
  require(preset != nullptr, "asr_preset exists");
  require_equal(preset->number(), 89, "asr_preset is field 89");
  require(preset->type() == google::protobuf::FieldDescriptor::TYPE_ENUM &&
              preset->enum_type() == parsev1::AsrPreset_descriptor() && preset->has_presence(),
          "asr_preset is an optional AsrPreset");
  const auto* raw = options->FindFieldByName("asr_preset_raw");
  require(raw != nullptr, "asr_preset_raw exists");
  require_equal(raw->number(), 90, "asr_preset_raw is field 90");
  require(raw->type() == google::protobuf::FieldDescriptor::TYPE_STRING && raw->has_presence(),
          "asr_preset_raw is an optional string");
  const auto* ocr = options->FindFieldByName("unlimited_ocr_options");
  require(ocr != nullptr && ocr->number() == 91 && ocr->has_presence() &&
              ocr->message_type() == parsev1::UnlimitedOcrOptions::descriptor(),
          "unlimited_ocr_options follows the ASR fields at 91");
  require_equal(options->field(options->field_count() - 1)->number(), 91,
                "91 is the highest ConvertDocumentOptions field");

  parsev1::ConvertDocumentOptions unset;
  require(!unset.has_asr_preset() && !unset.has_asr_preset_raw(), "both start unset");
  std::string bytes;
  require(unset.SerializeToString(&bytes) && bytes.empty(), "unset fields add no wire bytes");

  // The default value of the enum still counts as set once it is set.
  parsev1::ConvertDocumentOptions explicit_zero;
  explicit_zero.set_asr_preset(parsev1::ASR_PRESET_UNSPECIFIED);
  require(explicit_zero.has_asr_preset(), "an UNSPECIFIED asr_preset keeps presence");
  require(explicit_zero.SerializeToString(&bytes), "serializes");
  require_equal(hex(bytes), std::string("c80500"), "UNSPECIFIED is on the wire as set");
  parsev1::ConvertDocumentOptions decoded_zero;
  require(decoded_zero.ParseFromString(bytes) && decoded_zero.has_asr_preset() &&
              !decoded_zero.has_asr_preset_raw(),
          "presence survives the wire");

  parsev1::ConvertDocumentOptions both;
  both.set_asr_preset(parsev1::ASR_PRESET_WHISPER_TINY_NATIVE);
  both.set_asr_preset_raw("x");
  require(both.SerializeToString(&bytes), "serializes both");
  // Field 89 varint (tag 0x2c8) = the preset tag, field 90 length-delimited (tag 0x2d2).
  const int tiny_native = static_cast<int>(parsev1::ASR_PRESET_WHISPER_TINY_NATIVE);
  require_equal(hex(bytes),
                std::string("c805") + hex(std::string(1, static_cast<char>(tiny_native))) +
                    "d20501" + hex("x"),
                "wire bytes of asr_preset and asr_preset_raw");
  parsev1::ConvertDocumentOptions decoded;
  require(decoded.ParseFromString(bytes) && decoded.asr_preset() == both.asr_preset() &&
              decoded.asr_preset_raw() == "x",
          "both fields round-trip");

  parsev1::ConvertDocumentOptions empty_raw;
  empty_raw.set_asr_preset_raw("");
  require(empty_raw.has_asr_preset_raw() && !empty_raw.has_asr_preset(),
          "an empty raw name keeps presence");
}

void verify_accepted_presets() {
  require_accepted(parsev1::ConvertDocumentOptions(), "no preset");
  for (const auto& entry : grparse::asr_preset_table()) {
    parsev1::ConvertDocumentOptions options;
    options.set_asr_preset(entry.preset);
    require_accepted(options, "asr_preset " + std::string(entry.id));
  }
  parsev1::ConvertDocumentOptions future;
  future.set_asr_preset_raw("whisper_future_native");
  require_accepted(future, "a raw id the enum lacks");
  // asr_options that pick no model or engine sit beside a preset.
  parsev1::ConvertDocumentOptions with_language;
  with_language.set_asr_preset(parsev1::ASR_PRESET_WHISPER_BASE);
  with_language.mutable_asr_options()->set_language("fr");
  with_language.mutable_asr_options()->set_word_timestamps(true);
  require_accepted(with_language, "asr_options.language beside a preset");
  // Engine alone (no model) is not a model selector.
  parsev1::ConvertDocumentOptions with_engine;
  with_engine.set_asr_preset(parsev1::ASR_PRESET_WHISPER_BASE);
  with_engine.mutable_asr_options()->set_engine(parsev1::ASR_ENGINE_KIND_WHISPER_CPP);
  require_accepted(with_engine, "asr_options.engine beside a preset");
}

void verify_rejections() {
  using parsev1::OPTION_REJECTION_REASON_CONFLICT;
  using parsev1::OPTION_REJECTION_REASON_INVALID;
  using parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE;

  parsev1::ConvertDocumentOptions unspecified;
  unspecified.set_asr_preset(parsev1::ASR_PRESET_UNSPECIFIED);
  require_rejected(unspecified, OPTION_REJECTION_REASON_UNKNOWN_VALUE, "asr_preset", "0",
                   "asr_preset UNSPECIFIED");

  parsev1::ConvertDocumentOptions unknown;
  unknown.set_asr_preset(static_cast<parsev1::AsrPreset>(76));
  require_rejected(unknown, OPTION_REJECTION_REASON_UNKNOWN_VALUE, "asr_preset", "76",
                   "asr_preset past the enum");

  parsev1::ConvertDocumentOptions negative;
  negative.set_asr_preset(static_cast<parsev1::AsrPreset>(-1));
  require_rejected(negative, OPTION_REJECTION_REASON_UNKNOWN_VALUE, "asr_preset", "-1",
                   "negative asr_preset");

  parsev1::ConvertDocumentOptions empty_raw;
  empty_raw.set_asr_preset_raw("");
  require_rejected(empty_raw, OPTION_REJECTION_REASON_INVALID, "asr_preset_raw", "",
                   "empty asr_preset_raw");

  // Raw only carries ids the enum lacks: every enum id, default included, is refused.
  for (const auto& entry : grparse::asr_preset_table()) {
    parsev1::ConvertDocumentOptions raw;
    raw.set_asr_preset_raw(std::string(entry.id));
    require_rejected(raw, OPTION_REJECTION_REASON_INVALID, "asr_preset_raw", entry.id,
                     "asr_preset_raw naming enum member " + std::string(entry.id));
  }

  // Typed and raw are mutually exclusive, whichever values they hold.
  parsev1::ConvertDocumentOptions both;
  both.set_asr_preset(parsev1::ASR_PRESET_WHISPER_TINY);
  both.set_asr_preset_raw("whisper_future_native");
  require_rejected(both, OPTION_REJECTION_REASON_CONFLICT, "asr_preset_raw",
                   "whisper_future_native", "typed and raw together");
  parsev1::ConvertDocumentOptions both_default;
  both_default.set_asr_preset(parsev1::ASR_PRESET_DEFAULT);
  both_default.set_asr_preset_raw("whisper_future_native");
  require_rejected(both_default, OPTION_REJECTION_REASON_CONFLICT, "asr_preset_raw",
                   "whisper_future_native", "default and raw together");

  // A preset beside an asr_options model or engine selector. Each selector
  // alone, for the typed and the raw preset, and for default.
  using Setter = void (*)(parsev1::AsrPipelineOptions*);
  const std::vector<std::pair<std::string_view, Setter>> selectors = {
      {"model", [](parsev1::AsrPipelineOptions* o) { o->set_model("small"); }},
      {"model_type",
       [](parsev1::AsrPipelineOptions* o) { o->set_model_type(parsev1::ASR_MODEL_TYPE_WHISPER_TINY); }},
      {"model_type_raw", [](parsev1::AsrPipelineOptions* o) { o->set_model_type_raw("x"); }},
      {"remote", [](parsev1::AsrPipelineOptions* o) { o->mutable_remote(); }},
      {"transformers", [](parsev1::AsrPipelineOptions* o) { o->mutable_transformers(); }},
      {"mlx_whisper", [](parsev1::AsrPipelineOptions* o) { o->mutable_mlx_whisper(); }},
      {"native_whisper", [](parsev1::AsrPipelineOptions* o) { o->mutable_native_whisper(); }},
      {"mlx_audio", [](parsev1::AsrPipelineOptions* o) { o->mutable_mlx_audio(); }},
  };
  for (const auto& [name, set] : selectors) {
    for (int kind = 0; kind < 3; ++kind) {
      parsev1::ConvertDocumentOptions options;
      if (kind == 0) options.set_asr_preset(parsev1::ASR_PRESET_WHISPER_SMALL);
      if (kind == 1) options.set_asr_preset(parsev1::ASR_PRESET_DEFAULT);
      if (kind == 2) options.set_asr_preset_raw("whisper_future_native");
      set(options.mutable_asr_options());
      const std::string what = "preset kind " + std::to_string(kind) + " beside asr_options." +
                               std::string(name);
      const grpc::Status status = grparse::validate_options(options, kSurface);
      require(!status.ok(), what + ": rejected");
      require_equal(static_cast<int>(status.error_code()),
                    static_cast<int>(grpc::StatusCode::INVALID_ARGUMENT), what + ": code");
      const auto rejection = rejection_of(status);
      require(rejection.reason() == OPTION_REJECTION_REASON_CONFLICT, what + ": CONFLICT");
      require_equal(rejection.option_path(), std::string("asr_options"), what + ": path");
      require_equal(rejection.rejected_value_raw(), std::string(name), what + ": value");
    }
  }
}

void verify_resolved_asr_options() {
  const std::string surface = kSurface;
  std::optional<parsev1::AsrPipelineOptions> out;

  // Nothing set: nothing forwarded.
  require(grparse::resolve_asr_options(parsev1::ConvertDocumentOptions(), surface, &out).ok() &&
              !out.has_value(),
          "no asr_options and no preset resolves to nothing");

  // asr_options alone pass through untouched.
  parsev1::ConvertDocumentOptions plain;
  plain.mutable_asr_options()->set_model("small");
  plain.mutable_asr_options()->set_language("de");
  require(grparse::resolve_asr_options(plain, surface, &out).ok() && out.has_value() &&
              out->model() == "small" && out->language() == "de" && !out->has_model_type() &&
              !out->has_model_type_raw(),
          "asr_options alone are forwarded as sent");

  // default names no model: nothing is forwarded for it, and nothing is invented.
  parsev1::ConvertDocumentOptions def;
  def.set_asr_preset(parsev1::ASR_PRESET_DEFAULT);
  require(grparse::resolve_asr_options(def, surface, &out).ok() && !out.has_value(),
          "default alone forwards no ASR options");
  def.mutable_asr_options()->set_language("it");
  require(grparse::resolve_asr_options(def, surface, &out).ok() && out.has_value() &&
              out->language() == "it" && !out->has_model_type() && !out->has_model_type_raw() &&
              !out->has_model(),
          "default beside asr_options adds no model");

  // Every other preset resolves to exactly its AsrModelType and nothing else.
  for (const auto& entry : grparse::asr_preset_table()) {
    if (!entry.model_type.has_value()) continue;
    parsev1::ConvertDocumentOptions options;
    options.set_asr_preset(entry.preset);
    require(grparse::resolve_asr_options(options, surface, &out).ok() && out.has_value(),
            "resolves " + std::string(entry.id));
    require(out->has_model_type() && out->model_type() == *entry.model_type &&
                !out->has_model_type_raw() && !out->has_model() && !out->has_engine(),
            "typed preset " + std::string(entry.id) + " sets only model_type");
    // Merged with the asr_options that pick no model.
    options.mutable_asr_options()->set_language("es");
    options.mutable_asr_options()->set_diarize(true);
    require(grparse::resolve_asr_options(options, surface, &out).ok() &&
                out->model_type() == *entry.model_type && out->language() == "es" &&
                out->diarize(),
            "typed preset " + std::string(entry.id) + " merges with asr_options");
  }

  // A raw id that the enum lacks is forwarded verbatim as model_type_raw.
  parsev1::ConvertDocumentOptions raw;
  raw.set_asr_preset_raw("whisper_future_native");
  require(grparse::resolve_asr_options(raw, surface, &out).ok() && out.has_value() &&
              out->has_model_type_raw() && out->model_type_raw() == "whisper_future_native" &&
              !out->has_model_type() && !out->has_model(),
          "raw preset becomes model_type_raw and nothing else");

  // A rejected preset leaves nothing forwarded.
  parsev1::ConvertDocumentOptions bad;
  bad.set_asr_preset(parsev1::ASR_PRESET_UNSPECIFIED);
  out.emplace();
  require(!grparse::resolve_asr_options(bad, surface, &out).ok() && !out.has_value(),
          "a rejected preset forwards nothing");
}

docv1::Document canned_document() {
  docv1::Document document;
  document.set_schema_name("docling_document_v2");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  auto* base = document.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_text("spoken transcript");
  base->add_source()->mutable_collector()->set_collector("asr");
  document.mutable_body()->add_children()->set_ref("#/texts/0");
  return document;
}

class RecordingAsrService final : public asrv1::AsrService::Service {
 public:
  asrv1::TranscribeOptions last_options;
  int calls = 0;
  grpc::Status return_status = grpc::Status::OK;

  grpc::Status Transcribe(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<asrv1::TranscribeResponse, asrv1::TranscribeRequest>* stream)
      override {
    asrv1::TranscribeRequest request;
    ++calls;
    last_options.Clear();
    while (stream->Read(&request)) {
      if (request.has_options()) last_options = request.options();
    }
    if (!return_status.ok()) return return_status;
    asrv1::TranscribeResponse event;
    *event.mutable_document() = canned_document();
    stream->Write(event);
    event.Clear();
    event.mutable_complete()->set_language("en");
    stream->Write(event);
    return grpc::Status::OK;
  }
};

class ServerFixture {
 public:
  explicit ServerFixture(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) {
      throw std::runtime_error("fake asr server failed to start");
    }
  }
  ~ServerFixture() {
    if (server_ != nullptr) server_->Shutdown();
  }
  std::shared_ptr<grpc::Channel> channel() const {
    return grpc::CreateChannel("127.0.0.1:" + std::to_string(port_),
                               grpc::InsecureChannelCredentials());
  }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

// The request's options through the preset resolution and the collector to
// the fake peer, as ConvertSource does for an audio or video source.
grparse::CollectorOutcome transcribe_with(ServerFixture* server,
                                          const parsev1::ConvertDocumentOptions& options) {
  std::optional<parsev1::AsrPipelineOptions> resolved;
  require(grparse::resolve_asr_options(options, kSurface, &resolved).ok(), "options resolve");
  return grparse::collect_asr_document(server->channel(), "small", "clip.wav",
                                       std::string(128U, 'x'), resolved);
}

void verify_forwarding_to_grpc_asr() {
  RecordingAsrService service;
  ServerFixture server(&service);

  // Every typed preset reaches grpc-asr as its model_type, with no model
  // name filled in by gRParse and no raw name.
  for (const auto& entry : grparse::asr_preset_table()) {
    if (!entry.model_type.has_value()) continue;
    parsev1::ConvertDocumentOptions options;
    options.set_asr_preset(entry.preset);
    const auto outcome = transcribe_with(&server, options);
    require(outcome.success, "preset " + std::string(entry.id) + " transcribes");
    require(service.last_options.has_model_type() &&
                static_cast<int>(service.last_options.model_type()) ==
                    static_cast<int>(*entry.model_type) &&
                service.last_options.model_type_raw().empty() &&
                service.last_options.model().empty(),
            "preset " + std::string(entry.id) + " reaches grpc-asr as model_type " +
                parsev1::AsrModelType_Name(*entry.model_type));
  }
  require_equal(service.calls, 74, "74 preset calls reached the peer");

  // default: no model_type or raw name; the deployment model applies.
  parsev1::ConvertDocumentOptions def;
  def.set_asr_preset(parsev1::ASR_PRESET_DEFAULT);
  require(transcribe_with(&server, def).success, "default transcribes");
  require(!service.last_options.has_model_type() && service.last_options.model_type_raw().empty() &&
              service.last_options.model() == "small",
          "default forwards no model type and the deployment model applies");

  // A raw id: model_type_raw only.
  parsev1::ConvertDocumentOptions raw;
  raw.set_asr_preset_raw("whisper_future_native");
  require(transcribe_with(&server, raw).success, "raw transcribes");
  require(!service.last_options.has_model_type() &&
              service.last_options.model_type_raw() == "whisper_future_native" &&
              service.last_options.model().empty(),
          "raw preset reaches grpc-asr as model_type_raw verbatim");

  // The peer's UNIMPLEMENTED for a preset it cannot run surfaces as is: no
  // fallback model, no retry with another one.
  service.return_status = grpc::Status(grpc::StatusCode::UNIMPLEMENTED,
                                       "TranscribeOptions.model_type whisper_tiny_native");
  const int calls_before = service.calls;
  parsev1::ConvertDocumentOptions unimplemented;
  unimplemented.set_asr_preset(parsev1::ASR_PRESET_WHISPER_TINY_NATIVE);
  const auto outcome = transcribe_with(&server, unimplemented);
  require(!outcome.success && outcome.code == grpc::StatusCode::UNIMPLEMENTED,
          "peer UNIMPLEMENTED surfaces as UNIMPLEMENTED");
  require_equal(service.calls, calls_before + 1, "one attempt, no retry with another model");
  service.return_status = grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "bad model_type");
  const auto invalid = transcribe_with(&server, unimplemented);
  require(!invalid.success && invalid.code == grpc::StatusCode::INVALID_ARGUMENT,
          "peer INVALID_ARGUMENT surfaces as INVALID_ARGUMENT");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("asr-preset-test", "ok", {
      verify_registry_is_74_distinct_ids,
      verify_model_type_enum,
      verify_preset_enum_and_table,
      verify_fields_and_wire,
      verify_accepted_presets,
      verify_rejections,
      verify_resolved_asr_options,
      verify_forwarding_to_grpc_asr,
  });
}
