// docling's PdfPipelineOptions.form_field_keying (#5712, docling v2.157.0) on
// the gRParse wire (#549): the FormFieldKeying enum at
// ConvertDocumentOptions field 87 and its raw name at field 88. gRParse keys
// AcroForm widgets from the widget's own tooltip, else its field name, so
// unset is the only accepted state and both docling keyings are turned down
// by name. Every check is on protobuf messages, their wire bytes and the
// typed OptionRejection a rejection carries.

#include <string>
#include <string_view>

#include <google/protobuf/descriptor.h>

#include "../src/form_field_keying.h"
#include "../src/source_parse.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "google/rpc/status.pb.h"
#include "support/check.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using grparse_test::require;
using grparse_test::require_equal;

constexpr const char* kSurface = "ConvertSource";
constexpr std::string_view kClassifierRevision = "4f29a8a99a3fe1a549078e354df2dc5ef3c67466";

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

// The full option check rejects `options` on `path` for `reason`, naming
// `value` as the rejected value; returns the people message.
std::string require_rejected(const parsev1::ConvertDocumentOptions& options,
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
  return status.error_message();
}

void verify_descriptor() {
  const auto* options = parsev1::ConvertDocumentOptions::descriptor();
  const auto* keying = options->FindFieldByName("form_field_keying");
  require(keying != nullptr, "form_field_keying exists");
  require_equal(keying->number(), 87, "form_field_keying is field 87");
  require(keying->type() == google::protobuf::FieldDescriptor::TYPE_ENUM &&
              keying->enum_type() == parsev1::FormFieldKeying_descriptor(),
          "form_field_keying is the FormFieldKeying enum");
  require(keying->has_presence(), "form_field_keying tells unset from set");
  const auto* raw = options->FindFieldByName("form_field_keying_raw");
  require(raw != nullptr, "form_field_keying_raw exists");
  require_equal(raw->number(), 88, "form_field_keying_raw is field 88");
  require(raw->type() == google::protobuf::FieldDescriptor::TYPE_STRING && raw->has_presence(),
          "form_field_keying_raw is an optional string");

  const auto* members = parsev1::FormFieldKeying_descriptor();
  require_equal(members->value_count(), 3, "FormFieldKeying has three values");
  require_equal(members->FindValueByNumber(0)->name(), std::string("FORM_FIELD_KEYING_UNSPECIFIED"),
                "value 0");
  require_equal(members->FindValueByNumber(1)->name(), std::string("FORM_FIELD_KEYING_GEOMETRIC"),
                "value 1");
  require_equal(members->FindValueByNumber(2)->name(),
                std::string("FORM_FIELD_KEYING_CLASSIFIER"), "value 2");
}

void verify_wire_bytes() {
  parsev1::ConvertDocumentOptions options;
  options.set_form_field_keying(parsev1::FORM_FIELD_KEYING_CLASSIFIER);
  options.set_form_field_keying_raw("classifier");
  std::string bytes;
  require(options.SerializeToString(&bytes), "serializes");
  // Field 87 varint (tag 0x2b8) = 2, field 88 length-delimited (tag 0x2c2).
  require_equal(hex(bytes), std::string("b80502") + "c2050a" + hex("classifier"),
                "fields 87 and 88 on the wire");
  parsev1::ConvertDocumentOptions parsed;
  require(parsed.ParseFromString(bytes), "parses back");
  require(parsed.has_form_field_keying() &&
              parsed.form_field_keying() == parsev1::FORM_FIELD_KEYING_CLASSIFIER &&
              parsed.form_field_keying_raw() == "classifier",
          "round trip keeps both fields");
}

void verify_names_map_like_docling() {
  require(grparse::form_field_keying_name(parsev1::FORM_FIELD_KEYING_GEOMETRIC) == "geometric",
          "GEOMETRIC is docling's \"geometric\"");
  require(grparse::form_field_keying_name(parsev1::FORM_FIELD_KEYING_CLASSIFIER) == "classifier",
          "CLASSIFIER is docling's \"classifier\"");
  require(!grparse::form_field_keying_name(parsev1::FORM_FIELD_KEYING_UNSPECIFIED).has_value(),
          "UNSPECIFIED has no docling name");
  require(!grparse::form_field_keying_name(static_cast<parsev1::FormFieldKeying>(9)).has_value(),
          "a value outside the enum has no docling name");
  require(grparse::form_field_keying_named("geometric") == parsev1::FORM_FIELD_KEYING_GEOMETRIC,
          "\"geometric\" maps to GEOMETRIC");
  require(grparse::form_field_keying_named("classifier") == parsev1::FORM_FIELD_KEYING_CLASSIFIER,
          "\"classifier\" maps to CLASSIFIER");
  for (const std::string_view other : {"", "Geometric", "CLASSIFIER", "geometric ", "auto"}) {
    require(!grparse::form_field_keying_named(other).has_value(),
            "'" + std::string(other) + "' names no member");
  }
}

void verify_unset_is_accepted() {
  const parsev1::ConvertDocumentOptions options;
  const grpc::Status direct = grparse::validate_form_field_keying(options, kSurface);
  require(direct.ok(), "unset keying passes its own check: " + direct.error_message());
  const grpc::Status full = grparse::validate_options(options, kSurface);
  require(full.ok(), "unset keying passes the option check: " + full.error_message());
}

void verify_geometric_is_refused_by_name() {
  parsev1::ConvertDocumentOptions options;
  options.set_form_field_keying(parsev1::FORM_FIELD_KEYING_GEOMETRIC);
  const std::string message =
      require_rejected(options, parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
                       "form_field_keying", "geometric", "GEOMETRIC");
  require(message.contains("geometric key assignment") && message.contains("tooltip (/TU)"),
          "the message says what gRParse keys from instead: " + message);
}

void verify_classifier_is_refused_by_name() {
  parsev1::ConvertDocumentOptions options;
  options.set_form_field_keying(parsev1::FORM_FIELD_KEYING_CLASSIFIER);
  const std::string message =
      require_rejected(options, parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
                       "form_field_keying", "classifier", "CLASSIFIER");
  require(message.contains("docling-form-field-classifier") &&
              message.contains(kClassifierRevision),
          "the message names the pinned classifier model: " + message);
}

void verify_raw_names_are_refused_on_the_raw_path() {
  for (const std::string_view name : {"geometric", "classifier"}) {
    parsev1::ConvertDocumentOptions options;
    options.set_form_field_keying_raw(std::string(name));
    require_rejected(options, parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
                     "form_field_keying_raw", name, "raw " + std::string(name));
  }
  // Both set and agreeing: the typed field is the one named.
  parsev1::ConvertDocumentOptions both;
  both.set_form_field_keying(parsev1::FORM_FIELD_KEYING_CLASSIFIER);
  both.set_form_field_keying_raw("classifier");
  require_rejected(both, parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED, "form_field_keying",
                   "classifier", "enum and raw agreeing");
}

void verify_unknown_and_conflicting_values() {
  {
    parsev1::ConvertDocumentOptions options;
    options.set_form_field_keying(parsev1::FORM_FIELD_KEYING_UNSPECIFIED);
    require_rejected(options, parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE, "form_field_keying",
                     "0", "explicit UNSPECIFIED");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_form_field_keying(static_cast<parsev1::FormFieldKeying>(7));
    require_rejected(options, parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE, "form_field_keying",
                     "7", "value outside the enum");
  }
  for (const std::string_view raw : {"", "Geometric", "auto"}) {
    parsev1::ConvertDocumentOptions options;
    options.set_form_field_keying_raw(std::string(raw));
    require_rejected(options, parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                     "form_field_keying_raw", raw, "raw '" + std::string(raw) + "'");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_form_field_keying(parsev1::FORM_FIELD_KEYING_CLASSIFIER);
    options.set_form_field_keying_raw("geometric");
    require_rejected(options, parsev1::OPTION_REJECTION_REASON_CONFLICT, "form_field_keying_raw",
                     "geometric", "enum and raw disagreeing");
  }
  {
    // An unknown raw name beside a valid enum is an unknown value, not a
    // disagreement: there is no member to disagree with.
    parsev1::ConvertDocumentOptions options;
    options.set_form_field_keying(parsev1::FORM_FIELD_KEYING_GEOMETRIC);
    options.set_form_field_keying_raw("heuristic");
    require_rejected(options, parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                     "form_field_keying_raw", "heuristic", "unknown raw beside an enum");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("form-field-keying-test", "all checks passed", {
      verify_descriptor,
      verify_wire_bytes,
      verify_names_map_like_docling,
      verify_unset_is_accepted,
      verify_geometric_is_refused_by_name,
      verify_classifier_is_refused_by_name,
      verify_raw_names_are_refused_on_the_raw_path,
      verify_unknown_and_conflicting_values,
  });
}
