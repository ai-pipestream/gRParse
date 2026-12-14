// The typed extraction contract (docling #4218 service models, docling-serve
// #695) on ai.pipestream.parse.v1: nested JSON is a recursive JsonValue that
// keeps integers as integers, nothing is google.protobuf.Struct or a JSON
// string, optional fields keep presence, an unknown preset id rides the raw
// field, and the enums carry docling's vocabularies at docling main 180f9de7.

#include <set>
#include <string>
#include <vector>

#include <google/protobuf/descriptor.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;
using google::protobuf::Descriptor;
using google::protobuf::EnumDescriptor;
using google::protobuf::FieldDescriptor;
using grparse_test::require;

namespace {

template <typename T>
T round_trip(const T& message) {
  T wire;
  require(wire.ParseFromString(message.SerializeAsString()), "parse serialized message");
  return wire;
}

parsev1::JsonValue str(const std::string& text) {
  parsev1::JsonValue value;
  value.set_string_value(text);
  return value;
}

// Every JSON kind survives the wire, nested, and an integer past 2^53 keeps
// every digit (a Struct number is a double and would not).
void verify_json_value_keeps_every_kind_nested() {
  parsev1::JsonObject object;
  auto& fields = *object.mutable_fields();
  fields["null"].set_null_value(parsev1::JSON_NULL_VALUE);
  fields["flag"].set_bool_value(false);
  fields["big"].set_int_value(9007199254740993LL);
  fields["half"].set_double_value(0.5);
  fields["name"] = str("verbatim-string");
  auto* list = fields["list"].mutable_array_value();
  list->add_values()->set_int_value(1);
  *list->add_values() = str("two");
  list->add_values()->mutable_object_value();
  (*fields["nested"].mutable_object_value()->mutable_fields())["total"] = str("number");

  const parsev1::JsonObject wire = round_trip(object);
  const auto& got = wire.fields();
  require(got.at("null").kind_case() == parsev1::JsonValue::kNullValue, "null is its own kind");
  require(got.at("flag").kind_case() == parsev1::JsonValue::kBoolValue &&
              !got.at("flag").bool_value(),
          "false is a set bool, not an absent value");
  require(got.at("big").kind_case() == parsev1::JsonValue::kIntValue &&
              got.at("big").int_value() == 9007199254740993LL,
          "an integer past 2^53 keeps every digit");
  require(got.at("half").kind_case() == parsev1::JsonValue::kDoubleValue &&
              got.at("half").double_value() == 0.5,
          "a fraction is a double");
  require(got.at("name").string_value() == "verbatim-string", "a string is a string");
  const auto& values = got.at("list").array_value().values();
  require(values.size() == 3 && values[0].int_value() == 1 && values[1].string_value() == "two" &&
              values[2].kind_case() == parsev1::JsonValue::kObjectValue,
          "an array keeps order and mixed kinds");
  require(got.at("nested").object_value().fields().at("total").string_value() == "number",
          "objects nest");
  parsev1::JsonValue unset;
  require(unset.kind_case() == parsev1::JsonValue::KIND_NOT_SET,
          "an unset JsonValue is distinguishable from null");
}

// The four nested-JSON fields are JsonObject and the two open dicts are
// map<string, JsonValue>; no extraction field is a google.protobuf type.
void verify_no_struct_and_no_json_string() {
  const std::vector<const Descriptor*> messages{
      parsev1::JsonValue::descriptor(),          parsev1::JsonArray::descriptor(),
      parsev1::JsonObject::descriptor(),         parsev1::ExtractionSpec::descriptor(),
      parsev1::ExtractionVlmModelSpec::descriptor(), parsev1::ExtractionVlmOptions::descriptor(),
      parsev1::ExtractDocumentsOptions::descriptor(), parsev1::ExtractSourcesRequest::descriptor(),
      parsev1::ExtractionScope::descriptor(),    parsev1::ExtractionPageScope::descriptor(),
      parsev1::VlmInferenceMetadata::descriptor(), parsev1::ExtractionItem::descriptor(),
      parsev1::ExtractionDocumentResult::descriptor(), parsev1::ExtractDocumentResponse::descriptor(),
      parsev1::ExtractSourceRequest::descriptor(), parsev1::ExtractSourceResponse::descriptor()};
  for (const Descriptor* message : messages) {
    for (int index = 0; index < message->field_count(); ++index) {
      const FieldDescriptor* field = message->field(index);
      if (field->message_type() != nullptr) {
        const Descriptor* type = field->is_map() ? field->message_type()->map_value()->message_type()
                                                 : field->message_type();
        require(type == nullptr || !type->full_name().starts_with("google.protobuf."),
                std::string(field->full_name()) + " is not a google.protobuf type");
      }
    }
  }
  const auto object_field = [](const Descriptor* message, const char* name) {
    const FieldDescriptor* field = message->FindFieldByName(name);
    require(field != nullptr && field->message_type() == parsev1::JsonObject::descriptor() &&
                field->has_presence(),
            std::string(message->name()) + "." + name + " is an optional JsonObject");
  };
  object_field(parsev1::ExtractionSpec::descriptor(), "json_schema");
  object_field(parsev1::ExtractionSpec::descriptor(), "native_template");
  object_field(parsev1::ExtractionItem::descriptor(), "extracted_data");
  object_field(parsev1::VlmInferenceMetadata::descriptor(), "usage");
  for (const char* name : {"extra_processor_kwargs", "extra_chat_template_kwargs"}) {
    const FieldDescriptor* field = parsev1::ExtractionVlmModelSpec::descriptor()->FindFieldByName(name);
    require(field != nullptr && field->is_map() &&
                field->message_type()->map_value()->message_type() ==
                    parsev1::JsonValue::descriptor(),
            std::string(name) + " is map<string, JsonValue>");
  }
}

std::set<std::string> names_after_unspecified(const EnumDescriptor* type, const std::string& prefix) {
  std::set<std::string> names;
  for (int index = 0; index < type->value_count(); ++index) {
    const auto* value = type->value(index);
    if (value->number() == 0) continue;
    names.insert(std::string(value->name()).substr(prefix.size()));
  }
  return names;
}

// docling's literals and enums, value for value.
void verify_enums_match_docling() {
  require(names_after_unspecified(parsev1::ExtractionPreset_descriptor(), "EXTRACTION_PRESET_") ==
              std::set<std::string>{"DEFAULT", "LIFT", "NUEXTRACT_3", "NUEXTRACT_2B",
                                    "GRANITE_VISION_4_1"},
          "the registered extraction presets plus default");
  require(names_after_unspecified(parsev1::ExtractionOutputMode_descriptor(),
                                  "EXTRACTION_OUTPUT_MODE_") ==
              std::set<std::string>{"PROMPT_ONLY", "SCHEMA_CONSTRAINED"},
          "prompt_only and schema_constrained");
  require(names_after_unspecified(parsev1::ExtractionChannelSelection_descriptor(),
                                  "EXTRACTION_CHANNEL_SELECTION_") ==
              std::set<std::string>{"AUTO", "IMAGE", "TEXT", "IMAGE_AND_TEXT"},
          "ChannelSelection");
  require(names_after_unspecified(parsev1::ExtractionRawText_descriptor(), "EXTRACTION_RAW_TEXT_") ==
              std::set<std::string>{"ON_FAILURE", "ALWAYS"},
          "extraction_raw_text");
  require(names_after_unspecified(parsev1::ExtractionValidationStatus_descriptor(),
                                  "EXTRACTION_VALIDATION_STATUS_") ==
              std::set<std::string>{"NOT_REQUESTED", "NOT_RUN", "PASSED", "FAILED"},
          "ExtractionValidationStatus");
  require(names_after_unspecified(parsev1::ExtractionPromptStyle_descriptor(),
                                  "EXTRACTION_PROMPT_STYLE_") ==
              std::set<std::string>{"NUEXTRACT", "GRANITE_VISION"},
          "ExtractionPromptStyle");
  require(names_after_unspecified(parsev1::ExtractionPreparation_descriptor(),
                                  "EXTRACTION_PREPARATION_") ==
              std::set<std::string>{"NUEXTRACT", "GENERIC_CHAT"},
          "preparation");
  require(names_after_unspecified(parsev1::ExtractionLocalPreprocessing_descriptor(),
                                  "EXTRACTION_LOCAL_PREPROCESSING_") ==
              std::set<std::string>{"PROCESSOR", "TOKENIZER_QWEN"},
          "local_preprocessing");
  require(names_after_unspecified(parsev1::AcceleratorDevice_descriptor(), "ACCELERATOR_DEVICE_") ==
              std::set<std::string>{"AUTO", "CPU", "CUDA", "MPS", "XPU"},
          "AcceleratorDevice");
}

// Unset options mean server defaults and stay unset on the wire; an id the
// preset enum lacks rides extraction_preset_raw with the enum unset.
void verify_options_keep_presence_and_raw_preset() {
  const parsev1::ExtractDocumentsOptions defaults = round_trip(parsev1::ExtractDocumentsOptions{});
  require(!defaults.has_extraction_output_mode() && !defaults.has_extraction_preset() &&
              !defaults.has_extraction_preset_raw() && !defaults.has_extraction_custom_config() &&
              !defaults.has_extraction_input_channels() && !defaults.has_page_range() &&
              !defaults.has_extraction_raw_text() && defaults.ByteSizeLong() == 0,
          "an empty options message is server defaults");

  parsev1::ExtractDocumentsOptions raw;
  raw.set_extraction_preset_raw("nuextract_4_preview");
  raw.set_extraction_raw_text(parsev1::EXTRACTION_RAW_TEXT_ALWAYS);
  raw.mutable_page_range()->set_start(2);
  raw.mutable_page_range()->set_end(4);
  const parsev1::ExtractDocumentsOptions wire = round_trip(raw);
  require(!wire.has_extraction_preset() && wire.extraction_preset_raw() == "nuextract_4_preview",
          "an unknown preset id stays raw");
  require(wire.page_range().start() == 2 && wire.page_range().end() == 4, "page range survives");

  parsev1::ExtractionVlmOptions custom;
  custom.mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
  auto* spec = custom.mutable_model_spec();
  spec->mutable_base()->set_default_repo_id("numind/NuExtract-2.0-2B");
  spec->set_preparation(parsev1::EXTRACTION_PREPARATION_GENERIC_CHAT);
  spec->set_accepts_text(false);
  spec->set_torch_dtype_raw("float8_e4m3fn");
  spec->add_supported_devices(parsev1::ACCELERATOR_DEVICE_CUDA);
  (*spec->mutable_extra_chat_template_kwargs())["enable_thinking"].set_bool_value(false);
  custom.set_scale(1.5);
  const parsev1::ExtractionVlmOptions custom_wire = round_trip(custom);
  require(custom_wire.model_spec().has_accepts_text() && !custom_wire.model_spec().accepts_text() &&
              !custom_wire.model_spec().has_accepts_image(),
          "a false bool is set; an unset one is not");
  require(!custom_wire.model_spec().has_torch_dtype() &&
              custom_wire.model_spec().torch_dtype_raw() == "float8_e4m3fn",
          "an unknown dtype stays raw");
  require(custom_wire.model_spec().extra_chat_template_kwargs().at("enable_thinking").kind_case() ==
              parsev1::JsonValue::kBoolValue,
          "a kwargs value is typed");
  require(custom_wire.has_scale() && !custom_wire.has_max_size() && !custom_wire.has_output_mode(),
          "ExtractionVlmOptions optionals keep presence");
}

// The result envelope: a page scope, typed validation, inference metadata
// with a typed stop reason and nested usage, and the task counts.
void verify_result_envelope_round_trips() {
  parsev1::ExtractDocumentResponse response;
  response.set_version("1.0.0");
  response.set_num_converted(1);
  response.set_num_partially_succeeded(1);
  response.set_processing_time(2.25);
  auto* document = response.add_documents();
  document->set_version("1.0.0");
  document->set_source_index(0);
  document->set_source_uri("s3://bucket/invoice.pdf");
  document->set_filename("invoice.pdf");
  document->set_status(parsev1::CONVERSION_STATUS_PARTIAL_SUCCESS);
  auto* item = document->add_items();
  item->mutable_scope()->mutable_page()->set_page_no(3);
  (*item->mutable_extracted_data()->mutable_fields())["total"].set_double_value(12.5);
  item->set_validation_status(parsev1::EXTRACTION_VALIDATION_STATUS_FAILED);
  auto* metadata = item->mutable_inference_metadata();
  metadata->set_input_tokens(0);
  metadata->set_stop_reason(docv1::VLM_STOP_REASON_REPETITION);
  (*metadata->mutable_usage()->mutable_fields())["prompt_tokens"].set_int_value(1200);
  auto* whole = document->add_items();
  whole->mutable_scope()->mutable_document();

  const parsev1::ExtractDocumentResponse wire = round_trip(response);
  const auto& got = wire.documents(0);
  require(got.items(0).scope().kind_case() == parsev1::ExtractionScope::kPage &&
              got.items(0).scope().page().page_no() == 3,
          "a page scope names its page");
  require(got.items(1).scope().kind_case() == parsev1::ExtractionScope::kDocument,
          "a document scope is its own kind");
  require(got.items(0).validation_status() == parsev1::EXTRACTION_VALIDATION_STATUS_FAILED &&
              got.items(0).extracted_data().fields().at("total").double_value() == 12.5 &&
              !got.items(0).has_raw_text(),
          "item fields survive; an unset raw_text stays unset");
  const auto& meta = got.items(0).inference_metadata();
  require(meta.has_input_tokens() && meta.input_tokens() == 0 && !meta.has_output_tokens() &&
              !meta.has_generation_time(),
          "a zero token count is set; unreported counts and time stay unset");
  require(meta.stop_reason() == docv1::VLM_STOP_REASON_REPETITION &&
              meta.usage().fields().at("prompt_tokens").int_value() == 1200,
          "stop reason and nested usage are typed");
  require(!got.items(1).has_inference_metadata(), "no prediction, no metadata");
  require(wire.num_partially_succeeded() == 1 && wire.processing_time() == 2.25 &&
              got.status() == parsev1::CONVERSION_STATUS_PARTIAL_SUCCESS,
          "counts, timing and status survive");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("extraction-contract-test", "all checks passed", {
      verify_json_value_keeps_every_kind_nested,
      verify_no_struct_and_no_json_string,
      verify_enums_match_docling,
      verify_options_keep_presence_and_raw_preset,
      verify_result_envelope_round_trips,
  });
}
