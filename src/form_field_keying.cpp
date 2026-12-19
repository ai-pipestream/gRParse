#include "form_field_keying.h"

#include "option_rejection.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace grparse {
namespace {

constexpr std::string_view kEnumPath = "form_field_keying";
constexpr std::string_view kRawPath = "form_field_keying_raw";

// The member a request names, by the enum when it is set, else by the raw
// name; nullopt when neither names one.
std::optional<parsev1::FormFieldKeying> requested(const parsev1::ConvertDocumentOptions& options) {
  if (options.has_form_field_keying() &&
      form_field_keying_name(options.form_field_keying()).has_value()) {
    return options.form_field_keying();
  }
  if (options.has_form_field_keying_raw()) {
    return form_field_keying_named(options.form_field_keying_raw());
  }
  return std::nullopt;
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
                                 "' is not a form_field_keying name (\"geometric\" or "
                                 "\"classifier\")");
    }
  }
  if (from_enum.has_value() && from_raw.has_value() && *from_enum != *from_raw) {
    return option_rejected(std::string(kRawPath), parsev1::OPTION_REJECTION_REASON_CONFLICT,
                           options.form_field_keying_raw(),
                           surface + ": form_field_keying and form_field_keying_raw disagree");
  }
  const std::optional<parsev1::FormFieldKeying> asked = from_enum ? from_enum : from_raw;
  if (asked != parsev1::FORM_FIELD_KEYING_CLASSIFIER) return grpc::Status::OK;
  const std::string path(from_enum ? kEnumPath : kRawPath);
  return option_rejected(path, parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED, "classifier",
                         surface + ": " + path +
                             " 'classifier' is not implemented: no form field classifier "
                             "model is loaded here. Ask for 'geometric' to key each AcroForm "
                             "widget from the text printed around it, or leave "
                             "form_field_keying unset to key it from its tooltip (/TU), else "
                             "its field name (/T)");
}

PdfFormKeying requested_form_keying(const parsev1::ConvertDocumentOptions& options) {
  return requested(options) == parsev1::FORM_FIELD_KEYING_GEOMETRIC ? PdfFormKeying::kGeometric
                                                                     : PdfFormKeying::kWidget;
}

grpc::Status form_field_keying_needs_backend(const parsev1::ConvertDocumentOptions& options,
                                             const std::string& surface) {
  const std::string path(options.has_form_field_keying() ? kEnumPath : kRawPath);
  const std::string name(
      form_field_keying_name(requested(options).value_or(parsev1::FORM_FIELD_KEYING_UNSPECIFIED))
          .value_or(""));
  return option_rejected(path, parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED, name,
                         surface + ": " + path + " '" + name +
                             "' needs a PDF backend that reads AcroForm widgets, text cells "
                             "and painted paths (GRPARSE_PDF_BACKEND names none)");
}

std::optional<Warning> form_field_keying_unused(const parsev1::ConvertDocumentOptions& options,
                                                bool pdf, bool widgets_folded) {
  if (!requested(options).has_value() || (pdf && widgets_folded)) return std::nullopt;
  const std::string path(options.has_form_field_keying() ? kEnumPath : kRawPath);
  return Warning(ai::pipestream::document::v1::WARNING_CODE_OPTION_NOT_APPLICABLE,
                 path + (pdf ? ": the AcroForm widgets of this PDF are not read for this "
                               "request, so there is nothing to key"
                             : ": the input is not a PDF, so it has no AcroForm widgets to key"));
}

}  // namespace grparse
