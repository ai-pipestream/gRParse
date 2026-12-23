// Tables, pictures, their captions and their footnotes as chunks.

#include "cases.h"
#include "common.h"

#include <cstdint>
#include <string>

#include "../../src/chunking/chunker.h"
#include "support/check.h"

namespace chunking_test {

void verify_table_serialization_and_its_degradations() {
  const docv1::Document document = field_guide();
  const auto chunks = chunk_hierarchical(document, {}, {}, "guide.pdf");
  const auto* table = find_chunk(chunks, "Sparrow, Weight");
  require(table != nullptr, "the table must chunk");
  require_eq(table->text(),
             "Table 1. Body sizes.\nSparrow, Weight = 30 g. Sparrow, Height = 15 cm. "
             "Crow, Weight = 500 g. Crow, Height = 50 cm",
             "a headed table flattens to labelled triplets under its caption");
  require_eq(static_cast<int>(table->captions().size()), 1, "the caption is reported");
  require_eq(table->captions(0), "Table 1. Body sizes.", "the caption text");
  for (const auto& chunk : chunks) {
    require(chunk.text() != "Table 1. Body sizes.",
            "a claimed caption never chunks on its own");
  }

  docv1::Document single_column = new_document();
  add_table(&single_column, {{{"only", false, false}}, {{"cell", false, false}}});
  require_eq(chunk_hierarchical(single_column, {}, {}, "t.pdf").front().text(),
             "only. cell", "a single-column table degrades to its cell texts");

  docv1::Document header_only = new_document();
  add_table(&header_only, {{{"A", true, false}, {"B", true, false}}});
  require_eq(chunk_hierarchical(header_only, {}, {}, "t.pdf").front().text(), "A. B",
             "a header-only table degrades to its cell texts");

  docv1::Document headerless = new_document();
  add_table(&headerless, {{{"a", false, false}, {"b", false, false}},
                          {{"c", false, false}, {"d", false, false}}});
  require_eq(chunk_hierarchical(headerless, {}, {}, "t.pdf").front().text(), "a. b. c. d",
             "a table with no headers degrades to its cell texts");

  docv1::Document markdown = new_document();
  add_table(&markdown, {{{"Name", true, false}, {"No|te", true, false}},
                        {{"Crow", false, true}, {"loud", false, false}}});
  ChunkOptions pipes;
  pipes.use_markdown_tables = true;
  require_eq(chunk_hierarchical(markdown, {}, pipes, "t.pdf").front().text(),
             "| Name | No\\|te |\n| --- | --- |\n| Crow | loud |",
             "use_markdown_tables serializes pipe tables with escaped pipes");
}

void verify_picture_chunks_carry_captions_only() {
  const docv1::Document document = field_guide();
  const auto chunks = chunk_hierarchical(document, {}, {}, "guide.pdf");
  const auto* picture = find_chunk(chunks, "Figure 1");
  require(picture != nullptr, "a captioned picture chunks");
  require_eq(picture->text(), "Figure 1. A crow.", "a picture serializes its captions only");
  require_eq(static_cast<int>(picture->page_numbers().size()), 1, "picture page count");
  require_eq(picture->page_numbers(0), 3, "picture page number");

  docv1::Document bare = new_document();
  add_picture(&bare, {});
  require(chunk_hierarchical(bare, {}, {}, "p.pdf").empty(),
          "an uncaptioned picture emits no placeholder chunk");
}

// docling-core #675: a table's, picture's or code block's footnotes chunk
// with it, after the body (before the captions for a picture), and never on
// their own. They are not reported as captions.
void verify_footnotes_chunk_with_their_item() {
  docv1::Document document = new_document();
  const std::string table_note = add_paragraph(&document, "Values in grams.");
  add_table(&document, {{{"A", true, false}, {"B", true, false}},
                        {{"x", false, false}, {"1", false, false}}});
  document.mutable_tables(0)->add_footnotes()->set_ref(table_note);
  const std::string picture_caption = add_paragraph(&document, "Figure 1.");
  const std::string picture_note = add_paragraph(&document, "Photo credit.");
  add_picture(&document, {picture_caption});
  document.mutable_pictures(0)->add_footnotes()->set_ref(picture_note);
  const std::string code_ref = next_text_ref(document);
  auto* code = document.add_texts()->mutable_code();
  code->set_self_ref(code_ref);
  code->set_text("x = 1");
  code->set_label(docv1::DOC_ITEM_LABEL_CODE);
  code->mutable_parent()->set_ref("#/body");
  document.mutable_body()->add_children()->set_ref(code_ref);
  const std::string code_note = add_paragraph(&document, "Python 3.");
  document.mutable_texts(static_cast<int>(document.texts_size()) - 2)
      ->mutable_code()
      ->add_footnotes()
      ->set_ref(code_note);

  const auto chunks = chunk_hierarchical(document, {}, {}, "notes.pdf");
  require_eq(static_cast<int>(chunks.size()), 3, "one chunk each for table, picture and code");
  require_eq(chunks[0].text(), "A = x. B = 1\nValues in grams.",
             "a table's footnote follows its body");
  require_eq(static_cast<int>(chunks[0].captions().size()), 0,
             "a footnote is not reported as a caption");
  require_eq(chunks[1].text(), "Photo credit.\nFigure 1.",
             "a picture's footnote sits before its captions");
  require_eq(static_cast<int>(chunks[1].captions().size()), 1, "the picture caption only");
  require_eq(chunks[2].text(), "x = 1\nPython 3.", "a code block's footnote follows it");
}

void verify_picture_chunks_emit_markdown_image_placeholder() {
  docv1::Document bare = new_document();
  add_picture(&bare, {});
  ChunkOptions with_images;
  with_images.use_markdown_images = true;
  const auto chunks = chunk_hierarchical(bare, {}, with_images, "p.pdf");
  require_eq(static_cast<int>(chunks.size()), 1, "uncaptioned picture emits with images on");
  require_eq(chunks.front().text(), "![IMAGE]", "default image placeholder matches jobkit");

  ChunkOptions custom;
  custom.use_markdown_images = true;
  custom.image_placeholder = "[img]";
  custom.image_placeholder_set = true;
  require_eq(chunk_hierarchical(bare, {}, custom, "p.pdf").front().text(), "[img]",
             "explicit image_placeholder is used");

  docv1::Document captioned = new_document();
  const std::string caption = add_paragraph(&captioned, "Figure 1. A crow.", 1);
  add_picture(&captioned, {caption}, 1);
  require_eq(chunk_hierarchical(captioned, {}, with_images, "c.pdf").front().text(),
             "![IMAGE]\nFigure 1. A crow.",
             "placeholder precedes captions when both are present");

  parsev1::HierarchicalChunkerOptions wire;
  wire.set_use_markdown_images(true);
  wire.set_image_placeholder("<!-- image -->");
  const ChunkOptions from_wire = chunk_options_from(wire);
  require(from_wire.use_markdown_images, "wire use_markdown_images maps through");
  require(from_wire.image_placeholder_set, "wire image_placeholder maps through");
  require_eq(from_wire.image_placeholder, "<!-- image -->", "wire placeholder text");
}

// A caption reference two tables both name belongs to the first of them.
// Absorbing it twice would repeat the text and the reference and widen both
// spans into an overlap, which is exactly what the contiguity property
// forbids.
void verify_a_shared_caption_is_claimed_once() {
  docv1::Document document = new_document();
  const std::string caption = add_paragraph(&document, "Table 1. Shared caption.", 1);
  add_table(&document, {{{"Name", true, false}, {"Note", true, false}},
                        {{"Crow", false, true}, {"loud", false, false}}},
            {caption}, 1);
  add_table(&document, {{{"Name", true, false}, {"Note", true, false}},
                        {{"Wren", false, true}, {"small", false, false}}},
            {caption}, 2);
  add_paragraph(&document, "After the tables.", 2);
  const OffsetTable offsets = offsets_for(document);
  const auto chunks = chunk_hierarchical(document, offsets, {}, "shared.pdf");
  require_eq(static_cast<int>(chunks.size()), 3, "two tables and a paragraph chunk");

  const auto& first = chunks[0];
  require(first.text().starts_with("Table 1. Shared caption.\n"),
          "the first table folds the caption into its text");
  require_eq(static_cast<int>(first.captions().size()), 1, "the first table reports it");
  require_eq(static_cast<int>(first.doc_items().size()), 2,
             "the first table consumes the table and the caption");

  const auto& second = chunks[1];
  require(!second.text().contains("Shared caption"),
          "the second table does not repeat a caption it did not claim");
  require(second.captions().empty(), "the second table reports no caption");
  for (const auto& item : second.doc_items()) {
    require(item != caption, "the caption reference belongs to one chunk only");
  }
  require(!second.has_start_offset(),
          "the second table has no text item of its own, so it has no span");

  bool seen = false;
  std::int64_t previous_end = 0;
  for (const auto& chunk : chunks) {
    if (!chunk.has_start_offset()) continue;
    if (seen) {
      require(chunk.start_offset() >= previous_end,
              "a shared caption must not widen two chunks into an overlap");
    }
    previous_end = chunk.end_offset();
    seen = true;
  }
}

// A table over the grid budget chunks its leading rows and columns only,
// and the chunk list says so: which table, the grid it declares and the
// grid its chunk holds. The sheet is the common case, a few hundred rows
// and one stray cell in the last of 16,384 columns.
void verify_a_cut_table_is_reported_with_the_chunks() {
  docv1::Document document = new_document();
  add_paragraph(&document, "before");
  auto* table = document.add_tables();
  table->set_self_ref("#/tables/0");
  table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
  table->mutable_parent()->set_ref("#/body");
  document.mutable_body()->add_children()->set_ref("#/tables/0");
  auto* data = table->mutable_data();
  data->set_num_rows(300);
  data->set_num_cols(16384);
  const auto place = [data](const std::string& text, int row, int column) {
    auto* cell = data->add_table_cells();
    cell->set_text(text);
    cell->set_start_row_offset_idx(row);
    cell->set_end_row_offset_idx(row + 1);
    cell->set_start_col_offset_idx(column);
    cell->set_end_col_offset_idx(column + 1);
  };
  place("first", 0, 0);
  place("kept", 255, 0);
  place("lost", 256, 0);
  place("stray", 299, 16383);

  parsev1::RenderOmissions omissions;
  const auto chunks = chunk_hierarchical(document, {}, {}, "sheet.xlsx", &omissions);
  const auto* chunk = find_chunk(chunks, "first");
  require(chunk != nullptr, "the table chunks");
  require(chunk->text().contains("kept") && !chunk->text().contains("lost") &&
              !chunk->text().contains("stray"),
          "the chunk holds the 256 leading rows: " + chunk->text());
  require_eq(omissions.tables_cut(), 1, "the cut table is counted");
  require(omissions.rows_dropped() == 44 && omissions.columns_dropped() == 0,
          "with the rows it lost: " + omissions.ShortDebugString());
  require_eq(omissions.tables_size(), 1, "the cut table is listed");
  require_eq(omissions.tables(0).item_ref(), "#/tables/0", "by its self_ref");
  require(omissions.tables(0).declared_rows() == 300 &&
              omissions.tables(0).declared_cols() == 16384 &&
              omissions.tables(0).kept_rows() == 256 &&
              omissions.tables(0).kept_cols() == 16384,
          "with the declared and the kept grid: " + omissions.ShortDebugString());
  require(omissions.subtrees_too_deep() == 0 && omissions.items_not_serialized() == 0,
          "nothing else was left out");

  parsev1::RenderOmissions none;
  chunk_hierarchical(field_guide(), {}, {}, "guide.pdf", &none);
  require(none.ByteSizeLong() == 0, "chunks that hold the whole document report nothing: " +
                                        none.ShortDebugString());
}

}  // namespace chunking_test

