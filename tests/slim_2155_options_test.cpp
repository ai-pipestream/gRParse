// docling slim 2.154.0 / 2.155.0 options on the gRParse wire (parity cycle
// 2026-11-30, epic #326): TesseractCliOcrOptions.embed_render_dpi (#511),
// DocLangOptions on VlmConvertOptions and the typed VlmPipelinePreset at
// ConvertDocumentOptions field 77 (#512), and what reaches the VLM convert
// collector for the Granite Docling v2 presets and a DocLang task list
// (#513). Every check is on protobuf messages and their wire bytes.

#include <string>
#include <string_view>
#include <vector>

#include <google/protobuf/descriptor.h>

#include "../src/source_parse.h"
#include "../src/vlm_custom_options.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "google/rpc/status.pb.h"
#include "grparse/vlm_convert.h"
#include "support/check.h"

namespace parsev1 = ai::pipestream::parse::v1;
namespace vlmv1 = ai::pipestream::vlm::v1;

namespace {

using grparse_test::require;
using grparse_test::require_equal;

constexpr const char* kSurface = "ConvertSource";

std::string hex(std::string_view bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  for (const unsigned char byte : bytes) {
    out += kDigits[byte >> 4];
    out += kDigits[byte & 0xf];
  }
  return out;
}

template <typename Message>
Message round_trip(const Message& message) {
  std::string bytes;
  require(message.SerializeToString(&bytes), "serializes");
  Message parsed;
  require(parsed.ParseFromString(bytes), "parses back");
  std::string again;
  require(parsed.SerializeToString(&again) && again == bytes, "re-serializes byte-identical");
  return parsed;
}

parsev1::OptionRejection rejection_of(const grpc::Status& status) {
  google::rpc::Status rich;
  require(rich.ParseFromString(status.error_details()), "error_details is a google.rpc.Status");
  require(rich.details_size() == 1, "the rich status carries one detail");
  parsev1::OptionRejection rejection;
  require(rich.details(0).UnpackTo(&rejection), "the detail is an OptionRejection");
  return rejection;
}

void require_rejected(const grpc::Status& status, parsev1::OptionRejectionReason reason,
                      std::string_view path, std::string_view what) {
  require(!status.ok(), std::string(what) + ": rejected");
  require_equal(static_cast<int>(status.error_code()),
                static_cast<int>(grpc::StatusCode::INVALID_ARGUMENT),
                std::string(what) + ": INVALID_ARGUMENT");
  const auto rejection = rejection_of(status);
  require(rejection.reason() == reason,
          std::string(what) + ": reason " + parsev1::OptionRejectionReason_Name(rejection.reason()));
  require_equal(rejection.option_path(), std::string(path), std::string(what) + ": option path");
}

// ---- #511 TesseractCliOcrOptions.embed_render_dpi ----

void verify_embed_render_dpi_tag_and_presence() {
  const auto* field = parsev1::TesseractCliOcrOptions::descriptor()->FindFieldByName(
      "embed_render_dpi");
  require(field != nullptr, "embed_render_dpi exists");
  require_equal(field->number(), 5, "embed_render_dpi is serve's tag 5");
  require(field->type() == google::protobuf::FieldDescriptor::TYPE_BOOL, "embed_render_dpi is bool");
  require(field->has_presence(), "embed_render_dpi keeps presence (optional)");

  parsev1::TesseractCliOcrOptions unset;
  require(!round_trip(unset).has_embed_render_dpi(), "unset stays unset: no implicit true");

  parsev1::TesseractCliOcrOptions off;
  off.set_embed_render_dpi(false);
  std::string bytes;
  require(off.SerializeToString(&bytes), "serializes");
  require_equal(hex(bytes), std::string("2800"), "explicit false is on the wire as tag 5, 0");
  const auto parsed_off = round_trip(off);
  require(parsed_off.has_embed_render_dpi() && !parsed_off.embed_render_dpi(),
          "explicit false round-trips as present false");

  parsev1::TesseractCliOcrOptions on;
  on.set_embed_render_dpi(true);
  require(on.SerializeToString(&bytes), "serializes");
  require_equal(hex(bytes), std::string("2801"), "true is tag 5, 1");
  const auto parsed_on = round_trip(on);
  require(parsed_on.has_embed_render_dpi() && parsed_on.embed_render_dpi(), "true round-trips");

  parsev1::ConvertDocumentOptions convert;
  convert.mutable_tesseract_cli()->set_embed_render_dpi(false);
  const auto parsed = round_trip(convert);
  require(parsed.has_tesseract_cli() && parsed.tesseract_cli().has_embed_render_dpi() &&
              !parsed.tesseract_cli().embed_render_dpi(),
          "the field survives inside ConvertDocumentOptions.tesseract_cli (field 70)");
}

void verify_embed_render_dpi_is_named_by_the_rejection() {
  for (const bool value : {false, true}) {
    parsev1::ConvertDocumentOptions options;
    options.mutable_tesseract_cli()->set_embed_render_dpi(value);
    const auto status = grparse::validate_options(options, kSurface);
    require_equal(static_cast<int>(status.error_code()),
                  static_cast<int>(grpc::StatusCode::UNIMPLEMENTED),
                  "the tesseract_cli arm stays UNIMPLEMENTED");
    require(status.error_message().contains("ocr_options.tesseract_cli.embed_render_dpi") &&
                status.error_message().contains(value ? "(true)" : "(false)"),
            "the rejection names embed_render_dpi and its value: " + status.error_message());
  }
  parsev1::ConvertDocumentOptions plain;
  plain.mutable_tesseract_cli();
  const auto status = grparse::validate_options(plain, kSurface);
  require(status.error_code() == grpc::StatusCode::UNIMPLEMENTED &&
              !status.error_message().contains("embed_render_dpi"),
          "without the field the arm is rejected as before: " + status.error_message());
}

// ---- #512 DocLang types and the typed preset ----

void verify_doclang_task_enum_matches_docling() {
  const std::vector<std::pair<parsev1::DocLangTask, std::string_view>> expected = {
      {parsev1::DOCLANG_TASK_OCR, "ocr"},
      {parsev1::DOCLANG_TASK_LAYOUT, "layout"},
      {parsev1::DOCLANG_TASK_TABLE, "table"},
      {parsev1::DOCLANG_TASK_PICTURE, "picture"},
      {parsev1::DOCLANG_TASK_DETAILED, "detailed"},
      {parsev1::DOCLANG_TASK_FORMULA, "formula"},
      {parsev1::DOCLANG_TASK_CODE, "code"},
      {parsev1::DOCLANG_TASK_CAPTION, "caption"},
      {parsev1::DOCLANG_TASK_SECTION_HEADER, "section_header"},
      {parsev1::DOCLANG_TASK_LIST, "list"},
      {parsev1::DOCLANG_TASK_FOOTNOTE, "footnote"},
      {parsev1::DOCLANG_TASK_PAGE_HEADER, "page_header"},
      {parsev1::DOCLANG_TASK_PAGE_FOOTER, "page_footer"},
      {parsev1::DOCLANG_TASK_SMILES, "smiles"},
      {parsev1::DOCLANG_TASK_CLASSIFICATION, "classification"},
      {parsev1::DOCLANG_TASK_DESCRIPTION, "description"},
  };
  const auto* descriptor = parsev1::DocLangTask_descriptor();
  require_equal(descriptor->value_count(), 17, "DocLangTask has UNSPECIFIED and 16 tasks");
  for (size_t i = 0; i < expected.size(); ++i) {
    require_equal(static_cast<int>(expected[i].first), static_cast<int>(i + 1),
                  "DocLangTask numbers follow docling's declaration order");
    require(grparse::doclang_task_name(expected[i].first) == expected[i].second,
            "docling name for " + parsev1::DocLangTask_Name(expected[i].first));
  }
  require(!grparse::doclang_task_name(parsev1::DOCLANG_TASK_UNSPECIFIED).has_value(),
          "UNSPECIFIED names no task");
}

void verify_doclang_wire_shape() {
  const auto* vlm = parsev1::VlmConvertOptions::descriptor()->FindFieldByName("doclang");
  require(vlm != nullptr && vlm->number() == 8 && vlm->has_presence() &&
              vlm->message_type() == parsev1::DocLangOptions::descriptor(),
          "VlmConvertOptions.doclang is DocLangOptions at tag 8");
  const auto* tasks = parsev1::DocLangOptions::descriptor()->FindFieldByName("doclang_tasks");
  require(tasks != nullptr && tasks->number() == 1 && tasks->has_presence() &&
              tasks->message_type() == parsev1::DocLangTaskSelection::descriptor(),
          "DocLangOptions.doclang_tasks is the selection wrapper at tag 1");
  const auto* values = parsev1::DocLangTaskSelection::descriptor()->FindFieldByName("values");
  const auto* raw = parsev1::DocLangTaskSelection::descriptor()->FindFieldByName("values_raw");
  require(values->number() == 1 && values->is_repeated() &&
              values->enum_type() == parsev1::DocLangTask_descriptor(),
          "values is repeated DocLangTask at 1");
  require(raw->number() == 2 && raw->is_repeated() &&
              raw->type() == google::protobuf::FieldDescriptor::TYPE_STRING,
          "values_raw is repeated string at 2");

  parsev1::VlmConvertOptions none;
  none.mutable_doclang();
  const auto none_parsed = round_trip(none);
  require(none_parsed.has_doclang() && !none_parsed.doclang().has_doclang_tasks(),
          "None (full page) round-trips as an absent wrapper");

  parsev1::VlmConvertOptions empty;
  empty.mutable_doclang()->mutable_doclang_tasks();
  std::string bytes;
  require(empty.SerializeToString(&bytes), "serializes");
  require_equal(hex(bytes), std::string("42020a00"),
                "an empty list is a present, empty wrapper on the wire");
  require(round_trip(empty).doclang().has_doclang_tasks(), "the empty list keeps its presence");

  parsev1::VlmConvertOptions typed;
  typed.mutable_doclang()->mutable_doclang_tasks()->add_values(parsev1::DOCLANG_TASK_TABLE);
  typed.mutable_doclang()->mutable_doclang_tasks()->add_values(parsev1::DOCLANG_TASK_LAYOUT);
  require(typed.SerializeToString(&bytes), "serializes");
  require_equal(hex(bytes), std::string("42060a040a020302"),
                "[TABLE, LAYOUT] packs as values 3, 2");
  const auto typed_parsed = round_trip(typed);
  require(typed_parsed.doclang().doclang_tasks().values_size() == 2 &&
              typed_parsed.doclang().doclang_tasks().values(0) == parsev1::DOCLANG_TASK_TABLE,
          "typed tasks round-trip in order");

  parsev1::VlmConvertOptions raw_tasks;
  raw_tasks.mutable_doclang()->mutable_doclang_tasks()->add_values_raw("future_task");
  const auto raw_parsed = round_trip(raw_tasks);
  require(raw_parsed.doclang().doclang_tasks().values_raw_size() == 1 &&
              raw_parsed.doclang().doclang_tasks().values_raw(0) == "future_task",
          "an unknown name is kept verbatim on the wire");
}

void verify_vlm_pipeline_preset_enum_wire_shape() {
  const auto* field =
      parsev1::ConvertDocumentOptions::descriptor()->FindFieldByName("vlm_pipeline_preset_enum");
  require(field != nullptr && field->number() == 77 && field->has_presence() &&
              field->enum_type() == parsev1::VlmPipelinePreset_descriptor(),
          "vlm_pipeline_preset_enum is optional VlmPipelinePreset at 77");
  const auto* raw =
      parsev1::ConvertDocumentOptions::descriptor()->FindFieldByName("vlm_pipeline_preset");
  require(raw != nullptr && raw->number() == 30 &&
              raw->type() == google::protobuf::FieldDescriptor::TYPE_STRING,
          "field 30 stays the raw preset id");
  require(parsev1::ConvertDocumentOptions::descriptor()->FindFieldByNumber(62)->name() ==
              "structure_repairs",
          "serve's tag 62 is structure_repairs here, which is why the enum is at 77");
  require_equal(static_cast<int>(parsev1::VLM_PIPELINE_PRESET_DOTS_MOCR), 28, "28 is DOTS_MOCR");
  require_equal(static_cast<int>(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_500M), 29,
                "29 is GRANITE_DOCLING_V2_500M");
  require_equal(static_cast<int>(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_2B), 30,
                "30 is GRANITE_DOCLING_V2_2B");

  parsev1::ConvertDocumentOptions options;
  options.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_2B);
  std::string bytes;
  require(options.SerializeToString(&bytes), "serializes");
  require_equal(hex(bytes), std::string("e8041e"), "field 77 varint 30 on the wire");
  require(round_trip(options).vlm_pipeline_preset_enum() ==
              parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_2B,
          "the typed preset round-trips");

  // Every member has a docling id and the id maps back to the member.
  const auto* descriptor = parsev1::VlmPipelinePreset_descriptor();
  require_equal(descriptor->value_count(), 31, "UNSPECIFIED and 30 presets");
  for (int i = 1; i < descriptor->value_count(); ++i) {
    const auto member = static_cast<parsev1::VlmPipelinePreset>(descriptor->value(i)->number());
    const auto id = grparse::vlm_pipeline_preset_id(member);
    require(id.has_value(), "docling id for " + std::string(descriptor->value(i)->name()));
    require(grparse::vlm_pipeline_preset_named(*id) == member,
            "id " + std::string(*id) + " maps back to its member");
  }
  require(grparse::vlm_pipeline_preset_id(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_500M) ==
              std::string_view("granite_docling_v2_500m"),
          "29 is docling's granite_docling_v2_500m");
  require(grparse::vlm_pipeline_preset_id(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_2B) ==
              std::string_view("granite_docling_v2_2b"),
          "30 is docling's granite_docling_v2_2b");
  require(!grparse::vlm_pipeline_preset_named("default").has_value(),
          "serve's alias 'default' is not a registry id; it stays raw");
}

void verify_vlm_pipeline_preset_validation() {
  {
    parsev1::ConvertDocumentOptions options;
    options.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_500M);
    const auto status = grparse::validate_options(options, kSurface);
    require(status.ok(), "the typed preset alone is accepted: " + status.error_message());
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_2B);
    options.set_vlm_pipeline_preset("granite_docling_v2_2b");
    require(grparse::validate_options(options, kSurface).ok(),
            "an agreeing raw id beside the typed preset is accepted");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_vlm_pipeline_preset("granite_docling_v2_500m");
    require(grparse::validate_options(options, kSurface).ok(), "the raw id alone is accepted");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_vlm_pipeline_preset("my-org/my-model");
    require(grparse::validate_options(options, kSurface).ok(),
            "a raw id the enum does not have is accepted (open vocabulary)");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_2B);
    options.set_vlm_pipeline_preset("granite_docling_v2_500m");
    require_rejected(grparse::validate_options(options, kSurface),
                     parsev1::OPTION_REJECTION_REASON_CONFLICT, "vlm_pipeline_preset",
                     "a raw id naming another member");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_2B);
    options.set_vlm_pipeline_preset("my-org/my-model");
    require_rejected(grparse::validate_options(options, kSurface),
                     parsev1::OPTION_REJECTION_REASON_CONFLICT, "vlm_pipeline_preset",
                     "an unknown raw id beside the typed preset");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_UNSPECIFIED);
    require_rejected(grparse::validate_options(options, kSurface),
                     parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE, "vlm_pipeline_preset_enum",
                     "an explicit UNSPECIFIED");
  }
  {
    parsev1::ConvertDocumentOptions options;
    const auto* field = options.GetDescriptor()->FindFieldByName("vlm_pipeline_preset_enum");
    options.GetReflection()->SetEnumValue(&options, field, 99);
    require_rejected(grparse::validate_options(options, kSurface),
                     parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE, "vlm_pipeline_preset_enum",
                     "a number the enum does not have");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_SMOLDOCLING);
    options.set_vlm_pipeline_model(parsev1::VLM_MODEL_TYPE_SMOLDOCLING);
    const auto status = grparse::validate_options(options, kSurface);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("mutually exclusive"),
            "the typed preset is exclusive with vlm_pipeline_model: " + status.error_message());
  }
}

parsev1::ConvertDocumentOptions doclang_custom(parsev1::ResponseFormat format) {
  parsev1::ConvertDocumentOptions options;
  auto* cfg = options.mutable_vlm_pipeline_custom_config();
  cfg->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
  cfg->mutable_model_spec()->set_name("Granite-Docling-v2-2B");
  cfg->mutable_model_spec()->set_default_repo_id("ibm-granite/granite-docling-v2-2b");
  cfg->mutable_model_spec()->set_response_format(format);
  return options;
}

void verify_doclang_validation() {
  const std::string path = "vlm_pipeline_custom_config.doclang.doclang_tasks";
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    options.mutable_vlm_pipeline_custom_config()->mutable_doclang();
    const auto status = grparse::validate_options(options, kSurface);
    require(status.ok(), "None (no wrapper) is the full page: " + status.error_message());
  }
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    auto* tasks = options.mutable_vlm_pipeline_custom_config()->mutable_doclang()
                      ->mutable_doclang_tasks();
    tasks->add_values(parsev1::DOCLANG_TASK_OCR);
    tasks->add_values(parsev1::DOCLANG_TASK_TABLE);
    const auto status = grparse::validate_options(options, kSurface);
    require(status.ok(), "typed tasks on a doclang model: " + status.error_message());
  }
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    auto* tasks = options.mutable_vlm_pipeline_custom_config()->mutable_doclang()
                      ->mutable_doclang_tasks();
    tasks->add_values_raw("section_header");
    tasks->add_values_raw("table");
    require(grparse::validate_options(options, kSurface).ok(),
            "docling task names in values_raw are accepted");
  }
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    options.mutable_vlm_pipeline_custom_config()->mutable_doclang()->mutable_doclang_tasks();
    require_rejected(grparse::validate_options(options, kSurface),
                     parsev1::OPTION_REJECTION_REASON_INVALID, path, "an empty task list");
  }
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    auto* tasks = options.mutable_vlm_pipeline_custom_config()->mutable_doclang()
                      ->mutable_doclang_tasks();
    tasks->add_values(parsev1::DOCLANG_TASK_OCR);
    tasks->add_values_raw("table");
    require_rejected(grparse::validate_options(options, kSurface),
                     parsev1::OPTION_REJECTION_REASON_CONFLICT, path, "values beside values_raw");
  }
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    options.mutable_vlm_pipeline_custom_config()->mutable_doclang()->mutable_doclang_tasks()
        ->add_values_raw("future_task");
    const auto status = grparse::validate_options(options, kSurface);
    require_rejected(status, parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                     path + ".values_raw[0]", "an unknown task name");
    require_equal(rejection_of(status).rejected_value_raw(), std::string("future_task"),
                  "the unknown name is kept on the rejection");
  }
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    options.mutable_vlm_pipeline_custom_config()->mutable_doclang()->mutable_doclang_tasks()
        ->add_values(parsev1::DOCLANG_TASK_UNSPECIFIED);
    require_rejected(grparse::validate_options(options, kSurface),
                     parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE, path + ".values[0]",
                     "DOCLANG_TASK_UNSPECIFIED as a task");
  }
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    auto* tasks = options.mutable_vlm_pipeline_custom_config()->mutable_doclang()
                      ->mutable_doclang_tasks();
    tasks->add_values(parsev1::DOCLANG_TASK_OCR);
    tasks->GetReflection()->AddEnumValue(
        tasks, tasks->GetDescriptor()->FindFieldByName("values"), 42);
    require_rejected(grparse::validate_options(options, kSurface),
                     parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE, path + ".values[1]",
                     "a task number the enum does not have");
  }
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCTAGS);
    options.mutable_vlm_pipeline_custom_config()->mutable_doclang()->mutable_doclang_tasks()
        ->add_values(parsev1::DOCLANG_TASK_TABLE);
    require_rejected(grparse::validate_options(options, kSurface),
                     parsev1::OPTION_REJECTION_REASON_CONFLICT, path,
                     "tasks on a model whose response format is not doclang");
  }
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCTAGS);
    options.mutable_vlm_pipeline_custom_config()->mutable_doclang();
    require(grparse::validate_options(options, kSurface).ok(),
            "an empty DocLangOptions (None) on a non-doclang model is accepted, as in docling");
  }
}

// ---- #513 what reaches the collector ----

void verify_doclang_prompt_matches_docling() {
  require_equal(grparse::doclang_prompt({}), std::string("<doclang>"), "no tasks: full page");
  require_equal(grparse::doclang_prompt({parsev1::DOCLANG_TASK_TABLE, parsev1::DOCLANG_TASK_LAYOUT}),
                std::string("<doclang> [<table>, <layout>]"),
                "docling's doclang_prompt([table, layout])");
  require_equal(grparse::doclang_prompt({parsev1::DOCLANG_TASK_SECTION_HEADER}),
                std::string("<doclang> [<section_header>]"), "names use docling's spelling");

  parsev1::DocLangOptions options;
  require(!grparse::doclang_tasks(options).has_value(), "no wrapper is None");
  auto* tasks = options.mutable_doclang_tasks();
  tasks->add_values(parsev1::DOCLANG_TASK_OCR);
  tasks->add_values(parsev1::DOCLANG_TASK_TABLE);
  tasks->add_values(parsev1::DOCLANG_TASK_OCR);
  const auto collapsed = grparse::doclang_tasks(options);
  require(collapsed.has_value() && collapsed->size() == 2 &&
              (*collapsed)[0] == parsev1::DOCLANG_TASK_OCR &&
              (*collapsed)[1] == parsev1::DOCLANG_TASK_TABLE,
          "duplicates collapse in first-seen order (dict.fromkeys)");
}

grparse::VlmConvertOptions applied(const parsev1::ConvertDocumentOptions& options) {
  const auto status = grparse::validate_options(options, kSurface);
  require(status.ok(), "the request is valid: " + status.error_message());
  grparse::VlmConvertOptions collector;
  grparse::apply_vlm_convert_options(round_trip(options), &collector);
  return collector;
}

void verify_granite_v2_presets_reach_the_collector_by_repo() {
  const struct {
    parsev1::VlmPipelinePreset preset;
    vlmv1::VlmPreset collector_preset;
    const char* id;
    const char* repo;
  } cases[] = {
      {parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_500M,
       vlmv1::VLM_PRESET_GRANITE_DOCLING_V2_500M, "granite_docling_v2_500m",
       "ibm-granite/granite-docling-v2-500m"},
      {parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_2B,
       vlmv1::VLM_PRESET_GRANITE_DOCLING_V2_2B, "granite_docling_v2_2b",
       "ibm-granite/granite-docling-v2-2b"},
  };
  for (const auto& entry : cases) {
    parsev1::ConvertDocumentOptions typed;
    typed.set_vlm_pipeline_preset_enum(entry.preset);
    const auto from_typed = applied(typed);
    require(from_typed.preset == entry.collector_preset && from_typed.preset_raw == entry.repo,
            std::string(entry.id) + ": the typed preset sends the collector preset and repo id");
    require(from_typed.response_format == vlmv1::RESPONSE_FORMAT_DOCLANG &&
                from_typed.response_format_raw == "doclang",
            std::string(entry.id) + ": the doclang response format");
    require_equal(from_typed.prompt, std::string("<doclang>"),
                  std::string(entry.id) + ": the preset's full-page prompt");

    parsev1::ConvertDocumentOptions raw;
    raw.set_vlm_pipeline_preset(entry.id);
    const auto from_raw = applied(raw);
    require(from_raw.preset_raw == entry.repo &&
                from_raw.response_format == vlmv1::RESPONSE_FORMAT_DOCLANG,
            std::string(entry.id) + ": the docling id at field 30 sends the same repo");
  }
}

void verify_other_presets_keep_their_ids() {
  parsev1::ConvertDocumentOptions typed;
  typed.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_DOTS_MOCR);
  const auto from_typed = applied(typed);
  require(from_typed.preset == vlmv1::VLM_PRESET_RAW && from_typed.preset_raw == "dots_mocr" &&
              from_typed.prompt.empty() &&
              from_typed.response_format == vlmv1::RESPONSE_FORMAT_UNSPECIFIED,
          "a preset the collector serves by id is forwarded by its docling id");

  parsev1::ConvertDocumentOptions raw;
  raw.set_vlm_pipeline_preset("my-org/my-model");
  const auto from_raw = applied(raw);
  require(from_raw.preset == vlmv1::VLM_PRESET_RAW && from_raw.preset_raw == "my-org/my-model",
          "an unknown raw id is forwarded verbatim, not guessed into a member");
}

void verify_doclang_tasks_reach_the_collector() {
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    auto* tasks = options.mutable_vlm_pipeline_custom_config()->mutable_doclang()
                      ->mutable_doclang_tasks();
    tasks->add_values(parsev1::DOCLANG_TASK_OCR);
    tasks->add_values(parsev1::DOCLANG_TASK_TABLE);
    tasks->add_values(parsev1::DOCLANG_TASK_OCR);
    const auto collector = applied(options);
    require_equal(collector.prompt, std::string("<doclang> [<ocr>, <table>]"),
                  "the task list is the page prompt, duplicates collapsed");
    require(collector.doclang.has_value() && collector.doclang->has_doclang_tasks() &&
                collector.doclang->doclang_tasks().values_size() == 2 &&
                collector.doclang->doclang_tasks().values(0) == vlmv1::DOC_LANG_TASK_OCR &&
                collector.doclang->doclang_tasks().values(1) == vlmv1::DOC_LANG_TASK_TABLE,
            "typed DocLangOptions carries the collapsed task list");
    require(collector.response_format == vlmv1::RESPONSE_FORMAT_DOCLANG &&
                collector.preset_raw == "ibm-granite/granite-docling-v2-2b",
            "the custom spec's repo and doclang format reach the collector");
  }
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    options.mutable_vlm_pipeline_custom_config()->mutable_doclang()->mutable_doclang_tasks()
        ->add_values_raw("section_header");
    const auto collector = applied(options);
    require_equal(collector.prompt, std::string("<doclang> [<section_header>]"),
                  "raw task names reach the prompt as the members they name");
    require(collector.doclang.has_value() &&
                collector.doclang->doclang_tasks().values_size() == 1 &&
                collector.doclang->doclang_tasks().values(0) ==
                    vlmv1::DOC_LANG_TASK_SECTION_HEADER,
            "validated raw task names map to typed DocLangTask values");
  }
  {
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    options.mutable_vlm_pipeline_custom_config()->mutable_model_spec()->set_prompt("<doclang>");
    options.mutable_vlm_pipeline_custom_config()->mutable_doclang();
    const auto collector = applied(options);
    require_equal(collector.prompt, std::string("<doclang>"),
                  "None keeps the model spec's own prompt (full page)");
    require(collector.doclang.has_value() && !collector.doclang->has_doclang_tasks(),
            "None leaves collector doclang_tasks unset, never an empty list");
  }
  {
    // A typed preset beside a custom config with tasks: the tasks' prompt
    // wins over the preset's full-page prompt, the preset picks the repo.
    auto options = doclang_custom(parsev1::RESPONSE_FORMAT_DOCLANG);
    options.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_500M);
    options.mutable_vlm_pipeline_custom_config()->mutable_doclang()->mutable_doclang_tasks()
        ->add_values(parsev1::DOCLANG_TASK_FORMULA);
    const auto collector = applied(options);
    require(collector.preset_raw == "ibm-granite/granite-docling-v2-500m" &&
                collector.prompt == "<doclang> [<formula>]",
            "preset repo with the task prompt: " + collector.preset_raw + " / " + collector.prompt);
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("slim-2155-options-test", "all checks passed", {
      verify_embed_render_dpi_tag_and_presence,
      verify_embed_render_dpi_is_named_by_the_rejection,
      verify_doclang_task_enum_matches_docling,
      verify_doclang_wire_shape,
      verify_vlm_pipeline_preset_enum_wire_shape,
      verify_vlm_pipeline_preset_validation,
      verify_doclang_validation,
      verify_doclang_prompt_matches_docling,
      verify_granite_v2_presets_reach_the_collector_by_repo,
      verify_other_presets_keep_their_ids,
      verify_doclang_tasks_reach_the_collector,
  });
}
