#include "lol_html_fold.h"

#include <algorithm>
#include <cstdint>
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

LolHtmlFold::LolHtmlFold(docv1::Document& document, const lolv1::ExtractOptions& options,
                         std::vector<Warning>& warnings)
    : document_(document), raw_text_chunks_(options.raw_text_chunks()), warnings_(warnings) {
  document_.mutable_body()->set_self_ref("#/body");
  document_.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  document_.mutable_furniture()->set_self_ref("#/furniture");
  document_.mutable_furniture()->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
  for (const auto& rule : options.rules()) {
    if (lowercase_ascii(rule.selector()).contains("application/ld+json")) {
      json_ld_rules_.emplace(rule.id(), true);
    }
  }
}

void LolHtmlFold::started(const lolv1::ExtractStarted& started) {
  // The encoding the peer decoded the page with is a fact about the
  // source, so it goes to the origin's typed field and the merge accounts
  // for it like every other origin field.
  if (!started.encoding().empty()) {
    document_.mutable_origin()->set_source_encoding(started.encoding());
  }
}

void LolHtmlFold::element(const lolv1::ElementMatched& matched) {
  if (matched.match_ordinal() != 0) {
    instance_element(matched);
    return;
  }
  flush_raw_text(matched.rule_id());
  const bool foreign = is_foreign_namespace(matched.namespace_());
  const std::string lower_tag = !matched.tag_name().empty()
                                    ? matched.tag_name()
                                    : lowercase_ascii(matched.tag_name_raw());
  const std::string display_tag =
      (foreign && !matched.tag_name_raw().empty())
          ? matched.tag_name_raw()
          : (!matched.tag_name().empty() ? matched.tag_name() : matched.tag_name_raw());

  capture_page_identity(lower_tag, matched);

  const bool can_contain =
      !matched.self_closing() && !is_void_html_element(lower_tag) &&
      (matched.can_have_content() || matched.namespace_() == lolv1::NAMESPACE_UNSPECIFIED);
  if (can_contain) {
    bool is_json_ld = json_ld_rules_.contains(matched.rule_id());
    if (lower_tag == "script") {
      if (const auto type = attribute_value(matched, "type")) {
        is_json_ld = is_json_ld_mime(*type);
      }
    }
    element_by_rule_[matched.rule_id()] = ActiveElement{
        .lower_tag = lower_tag,
        .display_tag = display_tag,
        .ns = matched.namespace_(),
        .is_json_ld = is_json_ld,
    };
  } else {
    element_by_rule_.erase(matched.rule_id());
  }

  std::vector<Link> links;
  std::vector<AttrProv> attr_provs;
  uint64_t total_points = 0;
  std::string orig;
  std::string rendered =
      pseudo_tag(display_tag, matched, &orig, &links, &attr_provs, &total_points);
  docv1::TextItemBase* base =
      add_text(matched.rule_id(), std::move(rendered), std::move(orig));
  stamp_element_origin(base, display_tag, matched.namespace_());

  if (matched.has_span()) {
    add_byte_provenance(base, matched.span(), 0, total_points);
  }
  for (const auto& [span, cp_start, cp_end] : attr_provs) {
    add_byte_provenance(base, span, cp_start, cp_end);
  }

  const auto link_title = attribute_value(matched, "title");
  const auto lang = attribute_value(matched, "lang");
  for (const auto& [range, href] : links) {
    docv1::InlineSpan* span = base->add_spans();
    span->mutable_range()->set_start(static_cast<int32_t>(range.first));
    span->mutable_range()->set_end(static_cast<int32_t>(range.second));
    span->set_hyperlink(href);
    if (link_title && !link_title->empty()) span->set_link_title(*link_title);
    if (lang && !lang->empty()) span->set_language(*lang);
  }
  // The house convention keeps the first link in the item's scalar slot as
  // the primary one; the spans carry every link with its position.
  if (!links.empty()) base->set_hyperlink(links.front().second);
}

// A text node names only the rule that produced it, so the enclosing
// element is recognized from the element event that preceded it on the
// same rule. When `raw_text_chunks` is enabled on the request, raw lexer
// fragments accumulate per rule until `last_in_node` closes the node.
void LolHtmlFold::text_node(const lolv1::TextNode& node) {
  if (node.match_ordinal() != 0) {
    instance_text(node);
    return;
  }
  // A document rule can report the same bytes as a selected element rule.
  if (node.also_reported_by_rule()) return;
  if (raw_text_chunks_) {
    RawTextBuffer& buf = raw_text_by_rule_[node.rule_id()];
    if (!buf.active) {
      buf.active = true;
      buf.text_type = node.text_type();
    }
    append_bounded(node.text(), &buf.raw);
    if (node.has_span()) {
      if (!buf.has_span) {
        buf.span = node.span();
        buf.has_span = true;
      } else {
        buf.span.set_end(node.span().end());
      }
    }
    if (node.last_in_node()) {
      flush_raw_text(node.rule_id());
    }
    return;
  }
  if (node.text().empty() && node.last_in_node()) return;
  std::optional<lolv1::SourceSpan> span;
  if (node.has_span()) span = node.span();
  emit_text_node(node.rule_id(), node.text(), node.text(), node.text_type(), span);
}

void LolHtmlFold::comment(const lolv1::CommentFound& found) {
  if (found.match_ordinal() != 0) {
    const auto it = instances_.find({found.rule_id(), found.match_ordinal()});
    if (it != instances_.end()) flush_instance_text(it->second);
    auto* base = add_furniture("<!--" + found.text() + "-->");
    if (found.has_span()) add_byte_provenance(base, found.span(), 0,
                                             utf8_codepoint_count(base->text()));
    return;
  }
  flush_raw_text(found.rule_id());
  std::string rendered = "<!--" + found.text() + "-->";
  const uint64_t points = utf8_codepoint_count(rendered);
  docv1::TextItemBase* base = add_text(found.rule_id(), std::move(rendered));
  if (found.has_span()) {
    add_byte_provenance(base, found.span(), 0, points);
  }
}

void LolHtmlFold::doctype(const lolv1::DoctypeFound& found) {
  flush_raw_text(found.rule_id());
  std::string text = "<!DOCTYPE";
  if (found.has_name() && !found.name().empty()) {
    text += " " + found.name();
  }
  if (found.has_public_id() && !found.public_id().empty()) {
    text += " PUBLIC \"" + found.public_id() + "\"";
    if (found.has_system_id() && !found.system_id().empty()) {
      text += " \"" + found.system_id() + "\"";
    }
  } else if (found.has_system_id() && !found.system_id().empty()) {
    text += " SYSTEM \"" + found.system_id() + "\"";
  }
  text += ">";
  const uint64_t points = utf8_codepoint_count(text);
  docv1::TextItemBase* base = add_text(found.rule_id(), std::move(text));
  if (found.has_span()) {
    add_byte_provenance(base, found.span(), 0, points);
  }
}

void LolHtmlFold::end_tag(const lolv1::EndTagFound& found) {
  if (found.match_ordinal() != 0) {
    const auto it = instances_.find({found.rule_id(), found.match_ordinal()});
    if (it != instances_.end()) close_instance(it->second);
    auto& stack = open_by_rule_[found.rule_id()];
    const auto at = std::find(stack.begin(), stack.end(), found.match_ordinal());
    if (at != stack.end()) {
      for (auto child = at; child != stack.end(); ++child)
        close_instance(instances_.at({found.rule_id(), *child}));
      stack.erase(at, stack.end());
    }
    auto* base = add_furniture("</" + (!found.name_raw().empty() ? found.name_raw() : found.name()) + ">");
    if (found.has_span()) add_byte_provenance(base, found.span(), 0,
                                             utf8_codepoint_count(base->text()));
    return;
  }
  flush_raw_text(found.rule_id());
  lolv1::Namespace ns = lolv1::NAMESPACE_UNSPECIFIED;
  if (const auto active = element_by_rule_.find(found.rule_id());
      active != element_by_rule_.end()) {
    ns = active->second.ns;
    element_by_rule_.erase(active);
  }
  const bool foreign = is_foreign_namespace(ns);
  const std::string tag =
      (foreign && !found.name_raw().empty())
          ? found.name_raw()
          : (!found.name().empty() ? found.name() : found.name_raw());
  const std::string raw_tag = !found.name_raw().empty() ? found.name_raw() : tag;
  std::string rendered = "</" + (tag.empty() ? "match" : tag) + ">";
  std::string orig = "</" + (raw_tag.empty() ? "match" : raw_tag) + ">";
  const uint64_t points = utf8_codepoint_count(rendered);
  docv1::TextItemBase* base =
      add_text(found.rule_id(), std::move(rendered), std::move(orig));
  stamp_element_origin(base, tag, ns);
  if (found.has_span()) {
    add_byte_provenance(base, found.span(), 0, points);
  }
}

void LolHtmlFold::finish() {
  while (!raw_text_by_rule_.empty()) flush_raw_text(raw_text_by_rule_.begin()->first);
  for (auto& [_, instance] : instances_) close_instance(instance);
}

void LolHtmlFold::flush_raw_text(const std::string& rule_id) {
  const auto found = raw_text_by_rule_.find(rule_id);
  if (found == raw_text_by_rule_.end() || !found->second.active) return;
  RawTextBuffer buf = std::move(found->second);
  raw_text_by_rule_.erase(found);
  buffered_text_bytes_ -= buf.raw.size();
  if (buf.raw.empty()) return;
  std::string decoded =
      (buf.text_type == lolv1::TEXT_TYPE_DATA || buf.text_type == lolv1::TEXT_TYPE_RCDATA)
          ? decode_html_entities(buf.raw)
          : buf.raw;
  std::optional<lolv1::SourceSpan> span;
  if (buf.has_span) span = buf.span;
  emit_text_node(rule_id, std::move(decoded), std::move(buf.raw), buf.text_type, span);
}

void LolHtmlFold::emit_text_node(const std::string& rule_id, std::string text, std::string orig,
                                 lolv1::TextType text_type,
                                 const std::optional<lolv1::SourceSpan>& span) {
  const uint64_t points = utf8_codepoint_count(text);
  docv1::TextItemBase* base = add_text(rule_id, text, std::move(orig));
  if (span.has_value()) {
    add_byte_provenance(base, *span, 0, points);
  }
  const auto active = element_by_rule_.find(rule_id);
  if (active != element_by_rule_.end()) {
    stamp_element_origin(base, active->second.display_tag, active->second.ns);
  }

  const bool is_json_ld =
      (active != element_by_rule_.end() && active->second.is_json_ld) ||
      (text_type == lolv1::TEXT_TYPE_SCRIPT_DATA && json_ld_rules_.contains(rule_id));
  if (is_json_ld && !trim_ascii(text).empty()) add_json_ld(text, base->self_ref());

  if (active == element_by_rule_.end() || active->second.lower_tag != "title" ||
      text.empty() || document_.source_meta().has_title()) {
    return;
  }
  // The page's own title: the document's name, its declared title, and a
  // page-level pair beside the <meta> ones.
  document_.set_name(text);
  document_.mutable_source_meta()->set_title(text);
  docv1::MetaTag* tag_pair = document_.add_meta_tags();
  tag_pair->set_name("title");
  tag_pair->set_content(text);
}

int LolHtmlFold::group_ref(const std::string& rule) {
  auto found = groups_by_rule_.find(rule);
  if (found == groups_by_rule_.end()) {
    const int index = document_.groups_size();
    docv1::GroupItem* group = document_.add_groups();
    group->set_self_ref("#/groups/" + std::to_string(index));
    group->mutable_parent()->set_ref("#/body");
    group->set_content_layer(docv1::CONTENT_LAYER_BODY);
    group->set_name(rule);
    group->set_label(docv1::GROUP_LABEL_SECTION);
    document_.mutable_body()->add_children()->set_ref(group->self_ref());
    found = groups_by_rule_.emplace(rule, index).first;
  }
  return found->second;
}

docv1::TextItemBase* LolHtmlFold::add_text(const std::string& rule, std::string text,
                                           std::optional<std::string> orig) {
  const int group = group_ref(rule);
  auto* base = document_.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/" + std::to_string(document_.texts_size() - 1));
  base->mutable_parent()->set_ref("#/groups/" + std::to_string(group));
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_orig(orig.has_value() ? std::move(*orig) : text);
  base->set_text(std::move(text));
  base->add_source()->mutable_collector()->set_collector("lol-html");
  document_.mutable_groups(group)->add_children()->set_ref(base->self_ref());
  return base;
}

void LolHtmlFold::append_bounded(std::string_view text, std::string* output) {
  size_t take = std::min(text.size(), kBufferedTextBytes - buffered_text_bytes_);
  // Keep a truncated UTF-8 item well formed; a split entity remains literal.
  while (take < text.size() && take != 0 &&
         (static_cast<unsigned char>(text[take]) & 0xC0U) == 0x80U) --take;
  output->append(text.data(), take);
  buffered_text_bytes_ += take;
  if (take != text.size()) note_text_limit();
}

void LolHtmlFold::note_text_limit() {
  if (!text_limit_warned_) {
    warnings_.push_back("lol-html text truncated at the collector's 16 MiB text budget");
    text_limit_warned_ = true;
  }
}

docv1::TextItemBase* LolHtmlFold::add_furniture(std::string text) {
  auto* base = document_.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/" + std::to_string(document_.texts_size() - 1));
  base->mutable_parent()->set_ref("#/furniture");
  base->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
  base->set_label(docv1::DOC_ITEM_LABEL_CODE);
  base->set_text(text);
  base->set_orig(std::move(text));
  base->add_source()->mutable_collector()->set_collector("lol-html");
  document_.mutable_furniture()->add_children()->set_ref(base->self_ref());
  return base;
}

}  // namespace grparse::lol_html
