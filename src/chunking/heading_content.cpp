#include "heading_content.h"

#include "../render/markdown_text.h"
#include "../render/renderer_base.h"
#include "../render/text_class.h"

namespace docv1 = ai::pipestream::document::v1;

namespace grparse::chunking {
namespace {

using grparse::render::ArenaRef;
using grparse::render::TextClass;
using grparse::render::classify_text;
using grparse::render::inline_code_span;
using grparse::render::parse_ref;
using grparse::render::text_base;
using grparse::render::trimmed;

bool excluded_layer(docv1::ContentLayer layer) {
  return layer != docv1::CONTENT_LAYER_BODY &&
         layer != docv1::CONTENT_LAYER_UNSPECIFIED;
}

const docv1::GroupItem* group_at(const docv1::Document& document, const std::string& ref) {
  if (ref == "#/body") return &document.body();
  if (ref == "#/furniture") return &document.furniture();
  const ArenaRef parsed = parse_ref(ref);
  if (parsed.kind == ArenaRef::kGroup && parsed.index < document.groups_size()) {
    return &document.groups(parsed.index);
  }
  return nullptr;
}

const docv1::BaseTextItem* text_at(const docv1::Document& document, const std::string& ref) {
  const ArenaRef parsed = parse_ref(ref);
  if (parsed.kind == ArenaRef::kText && parsed.index < document.texts_size()) {
    return &document.texts(parsed.index);
  }
  return nullptr;
}

void collect_inline_text(const docv1::Document& document, const docv1::GroupItem& group,
                         std::set<std::string>* visited, std::string* out) {
  for (const auto& child : group.children()) {
    const std::string& ref = child.ref();
    if (visited->contains(ref)) continue;
    if (const auto* nested = group_at(document, ref);
        nested != nullptr && nested->label() == docv1::GROUP_LABEL_INLINE &&
        !excluded_layer(nested->content_layer())) {
      visited->insert(ref);
      collect_inline_text(document, *nested, visited, out);
      continue;
    }
    if (const auto* text = text_at(document, ref)) {
      const docv1::ContentLayer layer =
          text->item_case() == docv1::BaseTextItem::kCode
              ? text->code().content_layer()
              : (text_base(*text) != nullptr ? text_base(*text)->content_layer()
                                             : docv1::CONTENT_LAYER_UNSPECIFIED);
      if (excluded_layer(layer)) continue;
      visited->insert(ref);
      out->append(inline_run_text(*text));
    }
  }
}

void collect_inline_runs_recursive(const docv1::Document& document,
                                   const std::string& group_ref,
                                   const std::set<std::string>& caption_refs,
                                   std::set<std::string>* visited,
                                   std::vector<std::string>* item_refs,
                                   std::vector<std::string>* overflow_refs,
                                   int depth) {
  if (depth > 256) return;
  const auto* group = group_at(document, group_ref);
  if (group == nullptr || excluded_layer(group->content_layer())) return;
  for (const auto& child : group->children()) {
    const std::string& ref = child.ref();
    if (visited->contains(ref)) continue;
    if (const auto* nested = group_at(document, ref)) {
      if (nested->label() == docv1::GROUP_LABEL_INLINE) {
        if (!excluded_layer(nested->content_layer())) {
          visited->insert(ref);
          collect_inline_runs_recursive(document, ref, caption_refs, visited, item_refs,
                                        overflow_refs, depth + 1);
        }
      } else {
        overflow_refs->push_back(ref);
      }
      continue;
    }
    if (const auto* text = text_at(document, ref)) {
      if (caption_refs.contains(ref)) continue;
      const docv1::ContentLayer layer =
          text->item_case() == docv1::BaseTextItem::kCode
              ? text->code().content_layer()
              : (text_base(*text) != nullptr ? text_base(*text)->content_layer()
                                             : docv1::CONTENT_LAYER_UNSPECIFIED);
      if (excluded_layer(layer)) continue;
      item_refs->push_back(ref);
      continue;
    }
    overflow_refs->push_back(ref);
  }
}

}  // namespace

std::string inline_run_text(const docv1::BaseTextItem& item) {
  const TextClass kind = classify_text(item);
  if (kind == TextClass::kCode) {
    const std::string& code =
        item.item_case() == docv1::BaseTextItem::kCode
            ? item.code().text()
            : (text_base(item) != nullptr ? text_base(item)->text() : std::string());
    return inline_code_span(code);
  }
  const auto* base = text_base(item);
  if (base == nullptr) return std::string();
  if (kind == TextClass::kFormula) {
    if (!base->text().empty()) return "$" + base->text() + "$";
    if (!base->orig().empty()) return "<!-- formula-not-decoded -->";
    return std::string();
  }
  return base->text();
}

std::string resolve_rich_heading_text(const docv1::Document& document,
                                      const docv1::TextItemBase& base,
                                      std::set<std::string>* visited) {
  const std::string& own = base.text();
  if (!trimmed(own).empty() || base.children().empty()) return own;
  const std::string& first_ref = base.children(0).ref();
  if (const auto* group = group_at(document, first_ref);
      group != nullptr && group->label() == docv1::GROUP_LABEL_INLINE &&
      !excluded_layer(group->content_layer())) {
    visited->insert(first_ref);
    std::string combined;
    collect_inline_text(document, *group, visited, &combined);
    return combined;
  }
  if (base.children_size() != 1) return own;
  const auto* child = text_at(document, first_ref);
  if (child == nullptr) return own;
  switch (child->item_case()) {
    case docv1::BaseTextItem::kText:
    case docv1::BaseTextItem::kFormula:
    case docv1::BaseTextItem::kCode:
      visited->insert(first_ref);
      return inline_run_text(*child);
    default:
      return own;
  }
}

void collect_inline_group_runs(const docv1::Document& document,
                               const std::string& group_ref,
                               const std::set<std::string>& caption_refs,
                               std::set<std::string>* visited,
                               std::vector<std::string>* item_refs,
                               std::vector<std::string>* overflow_refs) {
  collect_inline_runs_recursive(document, group_ref, caption_refs, visited, item_refs,
                                overflow_refs, 0);
}

}  // namespace grparse::chunking
