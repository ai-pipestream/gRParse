#include "covered_items.h"

#include <google/protobuf/repeated_ptr_field.h>

#include "../render/renderer_base.h"
#include "heading_content.h"

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;

using grparse::render::text_base;
using grparse::render::trimmed;

const std::string* CoveredItems::text(const std::string& ref) const {
  const docv1::BaseTextItem* item = walk_.text_at(ref);
  if (item == nullptr) return nullptr;
  if (item->item_case() == docv1::BaseTextItem::kCode) return &item->code().text();
  const docv1::TextItemBase* base = text_base(*item);
  return base == nullptr ? nullptr : &base->text();
}

const OffsetEntry* CoveredItems::offsets(const std::string& ref) const {
  const auto entry = offsets_.find(ref);
  return entry == offsets_.end() ? nullptr : &entry->second;
}

bool CoveredItems::in_body(const std::string& ref) const {
  return !Chunker::excluded(walk_.layer_of(ref));
}

std::optional<int> CoveredItems::heading(const std::string& ref) {
  const docv1::BaseTextItem* item = walk_.text_at(ref);
  if (item == nullptr) return std::nullopt;
  if (item->item_case() == docv1::BaseTextItem::kTitle) {
    walk_.record_heading(
        0, resolve_rich_heading_text(walk_.document_, item->title().base(), &walk_.visited_));
    return 0;
  }
  if (item->item_case() == docv1::BaseTextItem::kSectionHeader) {
    const docv1::SectionHeaderItem& header = item->section_header();
    walk_.record_heading(header.level(), resolve_rich_heading_text(walk_.document_, header.base(),
                                                                   &walk_.visited_));
    return header.level();
  }
  return std::nullopt;
}

std::vector<std::string> CoveredItems::trail_above(int level) const {
  std::vector<std::string> headings;
  for (const auto& [own_level, text] : walk_.trail_) {
    if (own_level < level) headings.push_back(text);
  }
  return headings;
}

std::string CoveredItems::document_language() const {
  // An item with no language of its own reads the document's.
  return walk_.language_of(docv1::BaseTextItem::default_instance());
}

std::vector<std::string> CoveredItems::captions(const std::string& ref) const {
  const google::protobuf::RepeatedPtrField<docv1::RefItem>* named = nullptr;
  if (const docv1::TableItem* table = walk_.table_at(ref)) named = &table->captions();
  if (const docv1::PictureItem* picture = walk_.picture_at(ref)) named = &picture->captions();
  std::vector<std::string> texts;
  if (named == nullptr) return texts;
  for (const docv1::RefItem& caption : *named) {
    const std::string* body = text(caption.ref());
    if (body != nullptr && !trimmed(*body).empty()) texts.push_back(*body);
  }
  return texts;
}

}  // namespace grparse::chunking
