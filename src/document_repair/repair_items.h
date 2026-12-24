#pragma once

// What the repairs of document_repair.h share: ASCII and word scanning, and
// the prose items they read.

#include <cctype>
#include <map>
#include <optional>
#include <string_view>

#include "grparse/arena_ref.h"
#include "grparse/document_geometry.h"

namespace grparse::repair {

namespace docv1 = ai::pipestream::document::v1;

inline constexpr std::string_view kTextsPrefix = "#/texts/";

inline bool is_ascii_alpha(char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; }
inline bool is_ascii_lower(char c) { return c >= 'a' && c <= 'z'; }
inline bool is_ascii_digit(char c) { return c >= '0' && c <= '9'; }
inline bool is_ascii_space(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }
inline char ascii_lower(char c) {
  return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

inline std::string_view trim_left(std::string_view text) {
  while (!text.empty() && is_ascii_space(text.front())) text.remove_prefix(1);
  return text;
}

inline std::string_view trim(std::string_view text) {
  while (!text.empty() && is_ascii_space(text.back())) text.remove_suffix(1);
  return trim_left(text);
}

// The run of ASCII letters that ends `text`.
inline std::string_view trailing_word(std::string_view text) {
  size_t start = text.size();
  while (start > 0 && is_ascii_alpha(text[start - 1])) --start;
  return text.substr(start);
}

// The run of ASCII letters that starts `text`.
inline std::string_view leading_word(std::string_view text) {
  size_t end = 0;
  while (end < text.size() && is_ascii_alpha(text[end])) ++end;
  return text.substr(0, end);
}

// Whether the hyphen before `after_break` is a suspended one, which stays
// (hyphenation.cpp).
bool suspended_hyphen(std::string_view after_break);

// The arena index a "#/texts/N" reference names.
inline std::optional<int> text_index(std::string_view ref) {
  return arena_index(ref, kTextsPrefix);
}

// The base of a text item that has one; CodeItem inlines its fields and
// never takes part in these repairs.
inline const docv1::TextItemBase* base_of(const docv1::BaseTextItem& item) {
  return text_base_of(item);
}

// Plain prose: a TextItem carrying the TEXT or PARAGRAPH label. Captions,
// footnotes, references and the other TextItem labels are not prose, and
// neither are the other variants (headers, list items, formulas, code).
inline bool is_prose(const docv1::BaseTextItem& item) {
  if (item.item_case() != docv1::BaseTextItem::kText) return false;
  const auto label = item.text().base().label();
  return label == docv1::DOC_ITEM_LABEL_TEXT || label == docv1::DOC_ITEM_LABEL_PARAGRAPH;
}

// The prose base a body child names, or nullptr for anything else.
inline docv1::TextItemBase* prose_base(docv1::Document* document, const docv1::RefItem& child) {
  const auto index = text_index(child.ref());
  if (!index.has_value() || *index >= document->texts_size()) return nullptr;
  auto* item = document->mutable_texts(*index);
  if (!is_prose(*item)) return nullptr;
  return item->mutable_text()->mutable_base();
}

inline std::map<int, double> page_heights(const docv1::Document& document) {
  return document_page_heights(document);
}

}  // namespace grparse::repair
