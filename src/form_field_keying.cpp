#include "form_field_keying.h"

#include "option_rejection.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace grparse {
namespace {

constexpr std::string_view kEnumPath = "form_field_keying";
constexpr std::string_view kRawPath = "form_field_keying_raw";

// docling's pinned classifier model (docling/datamodel/form_field_model_specs.py).
constexpr std::string_view kClassifierModel =
    "docling-project/docling-form-field-classifier revision "
    "4f29a8a99a3fe1a549078e354df2dc5ef3c67466";

// Why a requested keying is not run here, for the people message.
std::string why_not_implemented(parsev1::FormFieldKeying keying) {
  if (keying == parsev1::FORM_FIELD_KEYING_CLASSIFIER) {
    return "the docling form field classifier (" + std::string(kClassifierModel) +
           ") is not loaded here";
  }
  return "gRParse does not run docling's geometric key assignment";
}

}  // namespace

std::optional<std::string_view> form_field_keying_name(parsev1::FormFieldKeying keying) {
  switch (keying) {
    case parsev1::FORM_FIELD_KEYING_GEOMETRIC:
      return "geometric";
    case parsev1::FORM_FIELD_KEYING_CLASSIFIER:
      return "classifier";
    default:
      return std::nullopt;
  }
}

std::optional<parsev1::FormFieldKeying> form_field_keying_named(std::string_view name) {
  if (name == "geometric") return parsev1::FORM_FIELD_KEYING_GEOMETRIC;
  if (name == "classifier") return parsev1::FORM_FIELD_KEYING_CLASSIFIER;
  return std::nullopt;
}

grpc::Status validate_form_field_keying(const parsev1::ConvertDocumentOptions& options,
                                        const std::string& surface) {
  std::optional<parsev1::FormFieldKeying> from_enum;
  if (options.has_form_field_keying()) {
    const parsev1::FormFieldKeying keying = options.form_field_keying();
    if (!form_field_keying_name(keying).has_value()) {
      return option_rejected(std::string(kEnumPath),
                             parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                             std::to_string(static_cast<int>(keying)),
                             surface + ": form_field_keying is unspecified or not a known "
                                       "FormFieldKeying");
    }
    from_enum = keying;
  }
  std::optional<parsev1::FormFieldKeying> from_raw;
  if (options.has_form_field_keying_raw()) {
    const std::string& raw = options.form_field_keying_raw();
    from_raw = form_field_keying_named(raw);
    if (!from_raw.has_value()) {
      return option_rejected(std::string(kRawPath), parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
                             raw,
                             surface + ": form_field_keying_raw '" + raw +
                                 "' is not a docling form_field_keying (\"geometric\" or "
                                 "\"classifier\")");
    }
  }
  if (from_enum.has_value() && from_raw.has_value() && *from_enum != *from_raw) {
    return option_rejected(std::string(kRawPath), parsev1::OPTION_REJECTION_REASON_CONFLICT,
                           options.form_field_keying_raw(),
                           surface + ": form_field_keying and form_field_keying_raw disagree");
  }
  const std::optional<parsev1::FormFieldKeying> requested = from_enum ? from_enum : from_raw;
  if (!requested.has_value()) return grpc::Status::OK;
  const std::string path(from_enum ? kEnumPath : kRawPath);
  const std::string name(*form_field_keying_name(*requested));
  return option_rejected(path, parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED, name,
                         surface + ": " + path + " '" + name + "' is not implemented: " +
                             why_not_implemented(*requested) +
                             ". gRParse keys each AcroForm widget from its tooltip (/TU), "
                             "else its field name (/T); leave form_field_keying unset for "
                             "that keying");
}

}  // namespace grparse
