#pragma once

// ConvertDocumentOptions.form_field_keying (field 87) and its raw companion
// form_field_keying_raw (field 88): docling's
// PdfPipelineOptions.form_field_keying (#5712, docling v2.157.0), which picks
// how a PDF's AcroForm widget values get their keys.
//
// gRParse keys each widget from the widget itself (pdf_form_widgets.h: the
// tooltip /TU, else the field name /T). That is neither of docling's two
// keyings, so a request that names one is turned down by name instead of
// being answered with the tooltip keying under the other's label. Unset is
// the only accepted state.

#include <optional>
#include <string>
#include <string_view>

#include <grpcpp/support/status.h>

#include "ai/pipestream/parse/v1/parse_types.pb.h"

namespace grparse {

// docling's raw name for a member ("geometric", "classifier"); nullopt for
// UNSPECIFIED and values outside the enum.
std::optional<std::string_view> form_field_keying_name(
    ai::pipestream::parse::v1::FormFieldKeying keying);

// The member docling's raw name maps onto; nullopt for any other text,
// the empty string included. Exact match: docling's Literal is lower case.
std::optional<ai::pipestream::parse::v1::FormFieldKeying> form_field_keying_named(
    std::string_view name);

// Validates fields 87 and 88, in this order:
// - form_field_keying set to UNSPECIFIED or a value outside the enum:
//   UNKNOWN_VALUE on form_field_keying;
// - form_field_keying_raw naming no member: UNKNOWN_VALUE on
//   form_field_keying_raw;
// - both set and naming different members: CONFLICT on
//   form_field_keying_raw;
// - a member requested (GEOMETRIC or CLASSIFIER), by either field:
//   NOT_IMPLEMENTED on the field that names it (form_field_keying when both
//   do), with docling's raw name as the rejected value.
// OK when neither field is set. Every rejection is an INVALID_ARGUMENT
// carrying a typed OptionRejection (option_rejection.h).
grpc::Status validate_form_field_keying(
    const ai::pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface);

}  // namespace grparse
