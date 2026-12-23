#pragma once

// The documents the chunkers are given, built item by item.

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "../../src/chunking/chunker.h"
#include "../../src/chunking/token_counter.h"
#include "support/check.h"

namespace chunking_test {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using grparse::chunking::ChunkOptions;
using grparse::chunking::chunk_hierarchical;
using grparse::chunking::chunk_hybrid;
using grparse::chunking::chunk_options_from;
using grparse::chunking::count_tokens;
using grparse::chunking::hybrid_rules_digest;
using grparse::chunking::OffsetEntry;
using grparse::chunking::OffsetTable;
using grparse::chunking::derive_offsets;
using grparse::chunking::offset_rows;
using grparse::chunking::overlay_sources;
using grparse::chunking::validate_hybrid_options;
using grparse_test::require;

inline void require_eq(const std::string& actual, const std::string& expected,
                const std::string& message) {
  if (actual != expected) {
    throw std::runtime_error(message + "\nexpected: [" + expected + "]\nactual:   [" +
                             actual + "]");
  }
}

inline void require_eq(int actual, int expected, const std::string& message) {
  if (actual != expected) {
    throw std::runtime_error(message + "\nexpected: " + std::to_string(expected) +
                             "\nactual:   " + std::to_string(actual));
  }
}

inline docv1::Document new_document() {
  docv1::Document document;
  document.set_schema_name("docling_document_v2");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  document.mutable_furniture()->set_self_ref("#/furniture");
  return document;
}

inline std::string next_text_ref(const docv1::Document& document) {
  return "#/texts/" + std::to_string(document.texts_size());
}

inline void fill_base(docv1::TextItemBase* base, const std::string& ref, const std::string& text,
               int page) {
  base->set_self_ref(ref);
  base->set_text(text);
  base->set_orig(text);
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->mutable_parent()->set_ref("#/body");
  if (page > 0) base->add_prov()->set_page_no(page);
}

inline std::string add_paragraph(docv1::Document* document, const std::string& text, int page = 0) {
  const std::string ref = next_text_ref(*document);
  fill_base(document->add_texts()->mutable_text()->mutable_base(), ref, text, page);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

inline void set_confidence(docv1::Document* document, const std::string& ref, double confidence) {
  const int index = std::stoi(ref.substr(std::string("#/texts/").size()));
  auto* item = document->mutable_texts(index);
  docv1::TextItemBase* base = item->has_list_item()
                                  ? item->mutable_list_item()->mutable_base()
                                  : item->mutable_text()->mutable_base();
  auto* collector = base->add_source()->mutable_collector();
  collector->set_collector("grparse");
  collector->set_confidence(confidence);
}

inline std::string add_title(docv1::Document* document, const std::string& text) {
  const std::string ref = next_text_ref(*document);
  fill_base(document->add_texts()->mutable_title()->mutable_base(), ref, text, 0);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

inline std::string add_section(docv1::Document* document, const std::string& text, int level) {
  const std::string ref = next_text_ref(*document);
  auto* header = document->add_texts()->mutable_section_header();
  header->set_level(level);
  fill_base(header->mutable_base(), ref, text, 0);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

// A list group plus its items. The items are the group's children only, never
// the body's, which is the shape a list arrives in.
inline std::string add_list(docv1::Document* document, bool ordered,
                     const std::vector<std::string>& items, int page = 0,
                     std::vector<std::string>* item_refs = nullptr) {
  const std::string group_ref = "#/groups/" + std::to_string(document->groups_size());
  auto* group = document->add_groups();
  group->set_self_ref(group_ref);
  group->set_label(ordered ? docv1::GROUP_LABEL_ORDERED_LIST : docv1::GROUP_LABEL_LIST);
  group->mutable_parent()->set_ref("#/body");
  document->mutable_body()->add_children()->set_ref(group_ref);
  for (const auto& text : items) {
    const std::string ref = next_text_ref(*document);
    auto* item = document->add_texts()->mutable_list_item();
    item->set_enumerated(ordered);
    fill_base(item->mutable_base(), ref, text, page);
    item->mutable_base()->mutable_parent()->set_ref(group_ref);
    item->mutable_base()->set_label(docv1::DOC_ITEM_LABEL_LIST_ITEM);
    group->add_children()->set_ref(ref);
    if (item_refs != nullptr) item_refs->push_back(ref);
  }
  return group_ref;
}

struct Cell {
  std::string text;
  bool column_header = false;
  bool row_header = false;
};

inline std::string add_table(docv1::Document* document, const std::vector<std::vector<Cell>>& rows,
                      const std::vector<std::string>& caption_refs = {}, int page = 0) {
  const std::string ref = "#/tables/" + std::to_string(document->tables_size());
  auto* table = document->add_tables();
  table->set_self_ref(ref);
  table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
  table->mutable_parent()->set_ref("#/body");
  if (page > 0) table->add_prov()->set_page_no(page);
  auto* data = table->mutable_data();
  data->set_num_rows(static_cast<int>(rows.size()));
  data->set_num_cols(rows.empty() ? 0 : static_cast<int>(rows.front().size()));
  for (int row = 0; row < static_cast<int>(rows.size()); ++row) {
    auto* grid_row = data->add_grid();
    for (int column = 0; column < static_cast<int>(rows[row].size()); ++column) {
      auto* cell = grid_row->add_cells();
      cell->set_text(rows[row][column].text);
      cell->set_column_header(rows[row][column].column_header);
      cell->set_row_header(rows[row][column].row_header);
      cell->set_start_row_offset_idx(row);
      cell->set_end_row_offset_idx(row + 1);
      cell->set_start_col_offset_idx(column);
      cell->set_end_col_offset_idx(column + 1);
    }
  }
  for (const auto& caption : caption_refs) table->add_captions()->set_ref(caption);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

inline std::string add_picture(docv1::Document* document,
                        const std::vector<std::string>& caption_refs, int page = 0) {
  const std::string ref = "#/pictures/" + std::to_string(document->pictures_size());
  auto* picture = document->add_pictures();
  picture->set_self_ref(ref);
  picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  picture->mutable_parent()->set_ref("#/body");
  if (page > 0) picture->add_prov()->set_page_no(page);
  for (const auto& caption : caption_refs) picture->add_captions()->set_ref(caption);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

// Offsets for every text item in the document, laid out the way the parse
// lays them out: item texts concatenated with one separator code point
// between them.
inline OffsetTable offsets_for(const docv1::Document& document,
                        parsev1::TextSource source = parsev1::TEXT_SOURCE_DIGITAL_PDF) {
  OffsetTable table;
  std::uint64_t cursor = 0;
  for (const auto& item : document.texts()) {
    const auto* base = item.has_title()          ? &item.title().base()
                       : item.has_section_header() ? &item.section_header().base()
                       : item.has_list_item()      ? &item.list_item().base()
                       : item.has_text()           ? &item.text().base()
                                                   : nullptr;
    if (base == nullptr) continue;
    const std::uint64_t length =
        grparse::chunking::codepoint_length(base->text());
    table[base->self_ref()] = OffsetEntry{cursor, cursor + length, source};
    cursor += length + 1;
  }
  return table;
}

inline const parsev1::Chunk* find_chunk(const std::vector<parsev1::Chunk>& chunks,
                                 const std::string& needle) {
  for (const auto& chunk : chunks) {
    if (chunk.text().contains(needle)) return &chunk;
  }
  return nullptr;
}

inline std::vector<std::string> headings_of(const parsev1::Chunk& chunk) {
  return {chunk.headings().begin(), chunk.headings().end()};
}

// A document with every shape the walk has a rule for: a title, two heading
// levels that shadow one another, paragraphs, a list group, a captioned
// table, and a captioned picture.
inline docv1::Document field_guide() {
  docv1::Document document = new_document();
  add_title(&document, "Field Guide");
  add_section(&document, "Birds", 1);
  const std::string sparrows =
      add_paragraph(&document, "Sparrows are small. They eat seeds.", 1);
  set_confidence(&document, sparrows, 0.94);
  std::vector<std::string> list_items;
  add_list(&document, false, {"nests", "songs"}, 1, &list_items);
  set_confidence(&document, list_items.at(0), 0.81);
  set_confidence(&document, list_items.at(1), 0.62);
  add_section(&document, "Nests", 2);
  add_paragraph(&document, "Twigs and grass.", 2);
  add_section(&document, "Mammals", 1);
  const std::string table_caption = add_paragraph(&document, "Table 1. Body sizes.", 2);
  add_table(&document,
            {{{"", true, false}, {"Weight", true, false}, {"Height", true, false}},
             {{"Sparrow", false, true}, {"30 g", false, false}, {"15 cm", false, false}},
             {{"Crow", false, true}, {"500 g", false, false}, {"50 cm", false, false}}},
            {table_caption}, 2);
  const std::string picture_caption = add_paragraph(&document, "Figure 1. A crow.", 3);
  add_picture(&document, {picture_caption}, 3);
  return document;
}

inline parsev1::HybridChunkerOptions hybrid_options(int max_tokens) {
  parsev1::HybridChunkerOptions options;
  options.set_max_tokens(max_tokens);
  return options;
}

// The status-returning chunk_hybrid, unwrapped the way the wordish-only cases
// use it: a failure is a test failure.
inline std::vector<parsev1::Chunk> run_hybrid(const docv1::Document& document,
                                       const OffsetTable& offsets,
                                       const parsev1::HybridChunkerOptions& options,
                                       const std::string& filename) {
  std::vector<parsev1::Chunk> chunks;
  const grpc::Status status = chunk_hybrid(document, offsets, options, filename, &chunks);
  if (!status.ok()) throw std::runtime_error("chunk_hybrid failed: " + status.error_message());
  return chunks;
}

}  // namespace chunking_test

