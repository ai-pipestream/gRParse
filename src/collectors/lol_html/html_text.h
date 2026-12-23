#pragma once

// HTML's own rules the fold needs: names, namespaces, void elements, and the
// character references of a text node.

#include <string>
#include <string_view>

#include "lolhtml/v1/lolhtml_service.pb.h"

namespace grparse::lol_html {

namespace lolv1 = lolhtml::v1;

std::string lowercase_ascii(std::string_view input);

std::string_view trim_ascii(std::string_view input);

// Namespace URI for the three namespaces HTML5 parsing places elements into.
std::string_view namespace_uri(lolv1::Namespace ns);

// Foreign content (SVG and MathML) preserves element and attribute casing
// (viewBox, linearGradient); HTML normalizes names to lower-case.
bool is_foreign_namespace(lolv1::Namespace ns);

// HTML void elements never own text content or emit an end tag, even when a
// synthetic test event omits `can_have_content`.
bool is_void_html_element(std::string_view lower_tag);

bool is_json_ld_mime(std::string_view type_attr);

// Decode after reassembly, matching the producer's HTML text-context decode.
// Longest-prefix matching also handles legacy names without a semicolon.
std::string decode_html_entities(std::string_view input);

}  // namespace grparse::lol_html
