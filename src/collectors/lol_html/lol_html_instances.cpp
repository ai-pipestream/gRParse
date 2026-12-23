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

void LolHtmlFold::instance_element(const lolv1::ElementMatched& matched) {
  const InstanceKey key{matched.rule_id(), matched.match_ordinal()};
  if (instances_.contains(key)) return;
  auto& stack = open_by_rule_[matched.rule_id()];
  // EndTag capture is optional. The count closes prior siblings even when
  // the server did not emit their end tags.
  while (stack.size() > matched.open_matches()) {
    close_instance(instances_.at({matched.rule_id(), stack.back()}));
    stack.pop_back();
  }
  const int parent = stack.empty() ? group_ref(matched.rule_id())
                                   : instances_.at({matched.rule_id(), stack.back()}).group;
  const int group_index = document_.groups_size();
  auto* group = document_.add_groups();
  group->set_self_ref("#/groups/" + std::to_string(group_index));
  group->mutable_parent()->set_ref("#/groups/" + std::to_string(parent));
  group->set_content_layer(docv1::CONTENT_LAYER_BODY);
  group->set_label(docv1::GROUP_LABEL_SECTION);
  group->set_name(matched.rule_id() + ":" + std::to_string(matched.match_ordinal()));
  document_.mutable_groups(parent)->add_children()->set_ref(group->self_ref());
  const int item = document_.texts_size();
  auto* base = document_.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/" + std::to_string(item));
  base->mutable_parent()->set_ref(group->self_ref());
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->add_source()->mutable_collector()->set_collector("lol-html");
  group->add_children()->set_ref(base->self_ref());
  const std::string tag = !matched.tag_name().empty() ? lowercase_ascii(matched.tag_name())
                                                    : lowercase_ascii(matched.tag_name_raw());
  const std::string display = is_foreign_namespace(matched.namespace_()) && !matched.tag_name_raw().empty()
                                ? matched.tag_name_raw() : tag;
  stamp_element_origin(base, display, matched.namespace_());
  attributes(matched, base);
  capture_page_identity(tag, matched);
  Instance instance;
  instance.group = group_index;
  instance.item = item;
  instance.tag = tag;
  if (tag == "a" || tag == "area" || tag == "link")
    instance.href = attribute_value(matched, "href").value_or("");
  instance.title = attribute_value(matched, "title").value_or("");
  instance.lang = attribute_value(matched, "lang").value_or("");
  for (const auto name : {"alt", "title", "aria-label"}) {
    if (const auto value = attribute_value(matched, name); value && !value->empty()) {
      instance.fallback = *value;
      break;
    }
  }
  instance.json_ld = tag == "script" &&
      (is_json_ld_mime(attribute_value(matched, "type").value_or("")) ||
       json_ld_rules_.contains(matched.rule_id()));
  instances_.emplace(key, std::move(instance));
  std::vector<Link> links;
  std::vector<AttrProv> provs;
  uint64_t points = 0;
  std::string orig;
  std::string rendered = pseudo_tag(display, matched, &orig, &links, &provs, &points);
  auto* transcript = add_furniture(std::move(rendered));
  transcript->set_orig(std::move(orig));
  stamp_element_origin(transcript, display, matched.namespace_());
  attributes(matched, transcript);
  if (matched.has_span()) add_byte_provenance(transcript, matched.span(), 0, points);
  for (const auto& prov : provs)
    add_byte_provenance(transcript, prov.span, prov.cp_start, prov.cp_end);
  const bool void_element = matched.namespace_() == lolv1::NAMESPACE_HTML && is_void_html_element(tag);
  if (void_element || !matched.can_have_content()) close_instance(instances_.at(key));
  else stack.push_back(matched.match_ordinal());
}

void LolHtmlFold::instance_text(const lolv1::TextNode& node) {
  const auto at = instances_.find({node.rule_id(), node.match_ordinal()});
  if (at == instances_.end()) {
    warnings_.push_back("lol-html text named an unknown match ordinal");
    return;
  }
  auto& instance = at->second;
  if (instance.closed) {
    warnings_.push_back("lol-html text arrived after its match closed");
    return;
  }
  if (raw_text_chunks_) {
    instance.type = node.text_type();
    append_bounded(node.text(), &instance.raw);
    if (node.has_span()) {
      if (!instance.span) instance.span = node.span();
      else instance.span->set_end(node.span().end());
    }
    if (node.last_in_node()) flush_instance_text(instance);
  } else {
    append_instance_node(instance, node.text(), node.text(),
                         node.has_span() ? std::optional(node.span()) : std::nullopt);
  }
}

void LolHtmlFold::append_instance_node(Instance& instance, std::string_view text,
                                       std::string_view orig,
                                       const std::optional<lolv1::SourceSpan>& span) {
  auto* base = item_base(instance);
  const uint64_t start = utf8_codepoint_count(base->text());
  std::string appended;
  append_bounded(text, &appended);
  base->mutable_text()->append(appended);
  const size_t orig_room = kBufferedTextBytes - base->orig().size();
  size_t orig_take = std::min(orig_room, orig.size());
  while (orig_take < orig.size() && orig_take != 0 &&
         (static_cast<unsigned char>(orig[orig_take]) & 0xC0U) == 0x80U) --orig_take;
  base->mutable_orig()->append(orig.data(), orig_take);
  if (orig_take != orig.size()) note_text_limit();
  if (span) add_byte_provenance(base, *span, start, start + utf8_codepoint_count(appended));
}

void LolHtmlFold::flush_instance_text(Instance& instance) {
  if (instance.raw.empty()) return;
  std::string raw = std::move(instance.raw);
  instance.raw.clear();
  buffered_text_bytes_ -= raw.size();
  const std::string decoded = instance.type == lolv1::TEXT_TYPE_DATA || instance.type == lolv1::TEXT_TYPE_RCDATA
                                  ? decode_html_entities(raw) : raw;
  append_instance_node(instance, decoded, raw, instance.span);
  instance.span.reset();
}

void LolHtmlFold::close_instance(Instance& instance) {
  if (instance.closed) return;
  flush_instance_text(instance);
  auto* base = item_base(instance);
  if (base->text().empty() && !instance.fallback.empty()) {
    base->set_text(instance.fallback);
    base->set_orig(instance.fallback);
  }
  if (!instance.href.empty()) {
    base->set_hyperlink(instance.href);
    auto* span = base->add_spans();
    span->mutable_range()->set_start(0);
    span->mutable_range()->set_end(static_cast<int32_t>(utf8_codepoint_count(base->text())));
    span->set_hyperlink(instance.href);
    if (!instance.title.empty()) span->set_link_title(instance.title);
    if (!instance.lang.empty()) span->set_language(instance.lang);
  }
  if (instance.tag == "title" && !base->text().empty() && !document_.source_meta().has_title()) {
    document_.set_name(base->text());
    document_.mutable_source_meta()->set_title(base->text());
    auto* meta = document_.add_meta_tags();
    meta->set_name("title");
    meta->set_content(base->text());
  }
  if (instance.json_ld && !trim_ascii(base->text()).empty()) {
    add_json_ld(base->text(), base->self_ref());
  }
  instance.closed = true;
}

docv1::TextItemBase* LolHtmlFold::item_base(const Instance& instance) {
  return document_.mutable_texts(instance.item)->mutable_text()->mutable_base();
}

}  // namespace grparse::lol_html
