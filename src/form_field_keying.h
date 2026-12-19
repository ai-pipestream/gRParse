#pragma once

// ConvertDocumentOptions.form_field_keying (field 87) and its raw companion
// form_field_keying_raw (field 88), which pick how a PDF's AcroForm widget
// values get their keys: GEOMETRIC or CLASSIFIER.
//
// Unset, gRParse keys each widget from the widget itself
// (pdf_form_widgets.h: the tooltip /TU, else the field name /T). GEOMETRIC
// chooses each key from the text printed on the page around the widgets
// (pdf_form_geometric.h). CLASSIFIER scores the same candidates with a tree
// model that is not loaded here, so a request that names it is turned down
// by name instead of being answered with another keying under its label.

#include <optional>
#include <string>
#include <string_view>

#include <grpcpp/support/status.h>

#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "grparse/pdf_form_widgets.h"
#include "grparse/warning.h"

namespace grparse {

// The raw name of a member ("geometric", "classifier"); nullopt for
// UNSPECIFIED and values outside the enum.
std::optional<std::string_view> form_field_keying_name(
    ai::pipestream::parse::v1::FormFieldKeying keying);

// The member a raw name maps onto; nullopt for any other text, the empty
// string included. Exact match: the raw names are lower case.
std::optional<ai::pipestream::parse::v1::FormFieldKeying> form_field_keying_named(
    std::string_view name);

// Validates fields 87 and 88, in this order:
// - form_field_keying set to UNSPECIFIED or a value outside the enum:
//   UNKNOWN_VALUE on form_field_keying;
// - form_field_keying_raw naming no member: UNKNOWN_VALUE on
//   form_field_keying_raw;
// - both set and naming different members: CONFLICT on
//   form_field_keying_raw;
// - CLASSIFIER requested, by either field: NOT_IMPLEMENTED on the field
//   that names it (form_field_keying when both do), with "classifier" as
//   the rejected value.
// OK when neither field is set, and when GEOMETRIC is requested. Every
// rejection is an INVALID_ARGUMENT carrying a typed OptionRejection
// (option_rejection.h).
grpc::Status validate_form_field_keying(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);

// The keying a validated request asks for: geometric when either field
// names it, else the widget's own.
PdfFormKeying requested_form_keying(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options);

// The rejection of a request that asks for a keying of a PDF's widgets when
// no PDF backend is configured to read them, their text cells and the
// page's rules: NOT_IMPLEMENTED on the field the request set, the keying's
// name as the rejected value.
grpc::Status form_field_keying_needs_backend(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);

// What to tell a request that names a keying when no widget is keyed for
// it: the input is not a PDF, or its widgets are not folded
// (`widgets_folded` false: extract_form_fields is false, or the pipeline
// reads them only when it is true). A WARNING_CODE_OPTION_NOT_APPLICABLE
// naming the field the request set; nullopt when no keying is requested or
// the widgets are folded.
std::optional<Warning> form_field_keying_unused(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, bool pdf,
    bool widgets_folded);

}  // namespace grparse
