#include "lol_html_fold.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "grparse/document_assembly.h"
#include "html_text.h"

namespace grparse::lol_html {

namespace docv1 = ai::pipestream::document::v1;
namespace lolv1 = lolhtml::v1;

namespace {

constexpr auto kSpanLimit = static_cast<uint64_t>(std::numeric_limits<int32_t>::max());

}  // namespace

void add_byte_provenance(docv1::TextItemBase* base, const lolv1::SourceSpan& span,
                         uint64_t cp_start, uint64_t cp_end) {
  docv1::ProvenanceItem* prov = base->add_prov();
  prov->mutable_byte_range()->set_start(span.start());
  prov->mutable_byte_range()->set_end(span.end());
  if (cp_end <= kSpanLimit) {
    prov->mutable_charspan()->set_start(static_cast<int32_t>(cp_start));
    prov->mutable_charspan()->set_end(static_cast<int32_t>(cp_end));
  }
}

void LolHtmlFold::attributes(const lolv1::ElementMatched& matched, docv1::TextItemBase* base) {
  for (const auto& attribute : matched.attributes()) {
    auto* out = base->add_source_attributes();
    out->set_name(attribute.name());
    out->set_name_raw(attribute.name_raw());
    if (attribute.has_value_present()) out->set_value_present(attribute.value_present());
    // A name-only source location identifies a bare attribute even with an
    // older producer; unavailable locations do not prove a missing value.
    const bool bare = attribute.has_value_present() ? !attribute.value_present()
                        : attribute.has_name_span() && !attribute.has_value_span();
    if (!bare) out->set_value(attribute.value());
    if (bare && !out->has_value_present()) out->set_value_present(false);
    if (attribute.has_name_span()) {
      out->mutable_name_span()->set_start(attribute.name_span().start());
      out->mutable_name_span()->set_end(attribute.name_span().end());
    }
    if (attribute.has_value_span()) {
      out->mutable_value_span()->set_start(attribute.value_span().start());
      out->mutable_value_span()->set_end(attribute.value_span().end());
    }
  }
}

void LolHtmlFold::stamp_element_origin(docv1::TextItemBase* base, const std::string& element_name,
                                       lolv1::Namespace ns) {
  if (!element_name.empty()) {
    base->set_source_element_name(element_name);
  }
  if (const std::string_view uri = namespace_uri(ns); !uri.empty()) {
    base->set_source_namespace(std::string(uri));
  }
}

// The verbatim transcript of one element's start tag, plus the hyperlink
// runs and byte spans it carries. href arrives typed, so it stays typed:
// each one becomes an InlineSpan hyperlink run over the characters its
// value occupies in the pseudo-tag. Ranges are code points into the item
// text, as InlineSpan declares, so a non-ASCII attribute earlier in the tag
// does not shift them.
std::string LolHtmlFold::pseudo_tag(const std::string& display_tag,
                                    const lolv1::ElementMatched& matched, std::string* orig_out,
                                    std::vector<Link>* links, std::vector<AttrProv>* attr_provs,
                                    uint64_t* total_points) {
  const bool foreign = is_foreign_namespace(matched.namespace_());
  const std::string tag_for_text = display_tag.empty() ? "match" : display_tag;
  const std::string tag_for_orig =
      !matched.tag_name_raw().empty() ? matched.tag_name_raw() : tag_for_text;
  std::string text = "<" + tag_for_text;
  std::string orig = "<" + tag_for_orig;
  uint64_t points = utf8_codepoint_count(text);
  for (const auto& attribute : matched.attributes()) {
    const std::string& attr_name =
        (foreign && !attribute.name_raw().empty())
            ? attribute.name_raw()
            : (!attribute.name().empty() ? attribute.name() : attribute.name_raw());
    const std::string& raw_attr_name =
        !attribute.name_raw().empty() ? attribute.name_raw() : attr_name;
    text += " ";
    orig += " ";
    points += 1;
    const uint64_t name_start = points;
    text += attr_name;
    orig += raw_attr_name;
    points += utf8_codepoint_count(attr_name);
    const uint64_t name_end = points;
    if (attribute.has_name_span() && name_end <= kSpanLimit) {
      attr_provs->push_back(AttrProv{
          .span = attribute.name_span(),
          .cp_start = name_start,
          .cp_end = name_end,
      });
    }
    const bool bare = attribute.has_value_present() ? !attribute.value_present()
                        : attribute.has_name_span() && !attribute.has_value_span();
    if (bare) continue;
    text += "=\"";
    orig += "=\"";
    points += 2;
    const uint64_t value_start = points;
    text += attribute.value();
    orig += attribute.value();
    points += utf8_codepoint_count(attribute.value());
    const uint64_t value_end = points;
    if (attribute.has_value_span() && value_end <= kSpanLimit) {
      attr_provs->push_back(AttrProv{
          .span = attribute.value_span(),
          .cp_start = value_start,
          .cp_end = value_end,
      });
    }
    text += "\"";
    orig += "\"";
    points += 1;
    // A range wider than the span type can hold is left off rather than
    // truncated into a lie about where the link sits.
    const std::string lower_attr =
        !attribute.name().empty() ? attribute.name() : lowercase_ascii(attribute.name_raw());
    if (lower_attr == "href" && !attribute.value().empty() && value_end <= kSpanLimit) {
      links->emplace_back(std::pair{value_start, value_end}, attribute.value());
    }
  }
  const std::string_view close = matched.self_closing() ? "/>" : ">";
  text += close;
  orig += close;
  points += close.size();
  *orig_out = std::move(orig);
  *total_points = points;
  return text;
}

// Attribute lookup on a match, by the normalized (lower-cased) name the
// wire guarantees; absent means the element did not carry it.
std::optional<std::string> LolHtmlFold::attribute_value(const lolv1::ElementMatched& matched,
                                                        std::string_view name) {
  for (const auto& attribute : matched.attributes()) {
    const std::string candidate =
        !attribute.name().empty() ? attribute.name() : lowercase_ascii(attribute.name_raw());
    if (candidate == name) return attribute.value();
  }
  return std::nullopt;
}

}  // namespace grparse::lol_html
