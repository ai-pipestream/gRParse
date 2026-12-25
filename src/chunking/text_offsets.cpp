// The offset table: each text item's place in the document's plain-text export.

#include "chunker.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>

#include "../render/renderer_base.h"
#include "token_counter.h"

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using grparse::render::text_base;

void add_offsets(const google::protobuf::RepeatedPtrField<parsev1::TextOffset>& rows,
                 OffsetTable* table) {
  if (table == nullptr) return;
  for (const auto& row : rows) {
    table->emplace(row.self_ref(), OffsetEntry{row.utf_start(), row.utf_end(), row.source()});
  }
}

OffsetTable derive_offsets(const docv1::Document& document) {
  OffsetTable table;
  std::uint64_t cursor = 0;
  bool has_text = false;
  // Rows are keyed by arena position, the ref the chunker looks items up
  // by, not by each item's own self_ref: an empty or duplicated self_ref
  // would otherwise fold two items into one row.
  for (int index = 0; index < document.texts_size(); ++index) {
    const auto& item = document.texts(index);
    const std::string* text = nullptr;
    const google::protobuf::RepeatedPtrField<docv1::SourceType>* sources = nullptr;
    if (item.item_case() == docv1::BaseTextItem::kCode) {
      text = &item.code().text();
      sources = &item.code().source();
    } else if (const auto* base = text_base(item)) {
      text = &base->text();
      sources = &base->source();
    }
    if (text == nullptr) continue;
    // The plain-text export separates on what it has written so far, so a
    // leading run of empty items adds no separator either.
    if (has_text) ++cursor;
    const std::uint64_t start = cursor;
    cursor += codepoint_length(*text);
    if (!text->empty()) has_text = true;
    // Attribute each final item independently. A second leg or a repair
    // can add items that were never read by Unlimited OCR.
    auto source = parsev1::TEXT_SOURCE_UNSPECIFIED;
    for (const auto& origin : *sources) {
      if (!origin.has_collector()) continue;
      if (origin.collector().collector() != "unlimited-ocr") {
        source = parsev1::TEXT_SOURCE_UNSPECIFIED;
        break;
      }
      source = parsev1::TEXT_SOURCE_OCR;
    }
    table.emplace(std::format("#/texts/{}", index), OffsetEntry{start, cursor, source});
  }
  return table;
}

void overlay_sources(const google::protobuf::RepeatedPtrField<parsev1::TextOffset>& rows,
                     OffsetTable* table) {
  if (table == nullptr) return;
  for (const auto& row : rows) {
    const auto entry = table->find(row.self_ref());
    if (entry == table->end() || entry->second.start != row.utf_start() ||
        entry->second.end != row.utf_end()) {
      continue;
    }
    entry->second.source = row.source();
  }
}

google::protobuf::RepeatedPtrField<parsev1::TextOffset> offset_rows(const OffsetTable& table) {
  std::vector<const OffsetTable::value_type*> ordered;
  ordered.reserve(table.size());
  for (const auto& row : table) ordered.push_back(&row);
  // Stream order is arena order: equal starts (a leading run of empty
  // items) break on the arena position, so "#/texts/9" precedes
  // "#/texts/10". A ref that names no text arena slot sorts after them.
  const auto position = [](const std::string& ref) {
    constexpr std::string_view kPrefix = "#/texts/";
    std::size_t index = std::numeric_limits<std::size_t>::max();
    if (ref.starts_with(kPrefix)) {
      const char* first = ref.data() + kPrefix.size();
      const char* last = ref.data() + ref.size();
      std::size_t parsed = 0;
      const auto [end, error] = std::from_chars(first, last, parsed);
      if (error == std::errc() && end == last && first != last) index = parsed;
    }
    return index;
  };
  std::ranges::sort(ordered, [&position](const auto* left, const auto* right) {
    const std::size_t left_position = position(left->first);
    const std::size_t right_position = position(right->first);
    return std::tie(left->second.start, left_position, left->first) <
           std::tie(right->second.start, right_position, right->first);
  });
  google::protobuf::RepeatedPtrField<parsev1::TextOffset> rows;
  rows.Reserve(static_cast<int>(ordered.size()));
  for (const auto* row : ordered) {
    auto* out = rows.Add();
    out->set_self_ref(row->first);
    out->set_utf_start(row->second.start);
    out->set_utf_end(row->second.end);
    out->set_source(row->second.source);
  }
  return rows;
}

}  // namespace grparse::chunking
