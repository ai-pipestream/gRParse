// Where the canonical JSON says an item is. A provenance entry of the dialect
// is a box on a page, and a strict reader refuses the whole document over one
// entry without its box. The wire document may hold such an entry (a sheet's
// grid, a chart nobody placed, a paragraph whose runs were never found on the
// page it names), so the export leaves it out, and never writes a box of
// zeros for it, whatever else in the document made the export normalize it.

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

#include "../src/render/load_normalization.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/document_render.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace docv1 = ai::pipestream::document::v1;
namespace render = grparse::render;

using grparse_test::add_cell;
using grparse_test::add_group;
using grparse_test::add_page;
using grparse_test::add_paragraph;
using grparse_test::add_prov;
using grparse_test::add_table;
using grparse_test::add_text;
using grparse_test::base_document;
using grparse_test::require;
using grparse_test::require_equal;

namespace {

std::size_t count_of(std::string_view rendered, std::string_view wanted) {
  std::size_t count = 0;
  for (std::size_t at = rendered.find(wanted); at != std::string_view::npos;
       at = rendered.find(wanted, at + wanted.size())) {
    ++count;
  }
  return count;
}

docv1::TextItemBase* paragraph(docv1::Document* document, const std::string& text) {
  add_paragraph(document, "#/body", text);
  return document->mutable_texts(document->texts_size() - 1)->mutable_text()->mutable_base();
}

// Adds a key-value item with one cell that names page_no and no box.
void add_graph_cell_without_a_box(docv1::Document* document, int page_no) {
  const std::string ref = "#/key_value_items/" + std::to_string(document->key_value_items_size());
  auto* item = document->add_key_value_items();
  item->set_self_ref(ref);
  item->mutable_parent()->set_ref("#/body");
  document->mutable_body()->add_children()->set_ref(ref);
  auto* cell = item->mutable_graph()->add_cells();
  cell->set_label(docv1::GRAPH_CELL_LABEL_VALUE);
  cell->set_text("unplaced");
  cell->mutable_prov()->set_page_no(page_no);
}

void verify_an_entry_without_a_box_is_left_out() {
  docv1::Document document = base_document("sheet.xlsx");
  auto* grid = add_table(&document, "#/body")->add_prov();
  grid->set_page_no(7);
  grid->mutable_grid()->set_sheet("Data");
  const std::string only_a_grid = grparse::render_canonical_json(document);
  require_equal(count_of(only_a_grid, "\"prov\": []"), 1U,
                "a table with only a sheet's grid has no provenance to write");
  require(!only_a_grid.contains("\"page_no\": 7"), "nor an entry naming its page alone");

  auto* base = paragraph(&document, "placed once of twice");
  base->add_prov()->set_page_no(8);
  add_prov(base->mutable_prov(), 3, 10, 20, 30, 40);
  const std::string rendered = grparse::render_canonical_json(document);
  require(!rendered.contains("\"page_no\": 8"),
          "the entry without a box leaves the list of an item that has another");
  require(rendered.contains("\"page_no\": 3"), "and the one with a box stays");
  require_equal(count_of(rendered, "\"bbox\": {"), 1U, "one box is known and one is written");
}

void verify_a_box_with_no_origin_claims_none() {
  // Document-absolute numbers its producer never reduced to a page.
  docv1::Document document = base_document("unreduced.docx");
  add_prov(paragraph(&document, "unreduced")->mutable_prov(), 3, 21000, 1000, 21500, 1200)
      ->mutable_bbox()
      ->clear_coord_origin();
  const std::string rendered = grparse::render_canonical_json(document);
  require(rendered.contains("\"l\": 21000.0"), "the box keeps its numbers");
  require(!rendered.contains("coord_origin"), "no page corner is claimed for them");
}

void verify_a_graph_cell_without_a_box_has_no_provenance() {
  docv1::Document document = base_document("form.pdf");
  add_graph_cell_without_a_box(&document, 6);
  auto* placed = document.mutable_key_value_items(0)->mutable_graph()->add_cells();
  placed->set_label(docv1::GRAPH_CELL_LABEL_KEY);
  placed->set_cell_id(1);
  placed->set_text("placed");
  placed->mutable_prov()->set_page_no(5);
  placed->mutable_prov()->mutable_bbox()->set_l(12);

  const std::string rendered = grparse::render_canonical_json(document);
  require(rendered.contains("\"page_no\": 5"), "a placed cell keeps its provenance");
  require(!rendered.contains("\"page_no\": 6"), "a cell with no box writes no member");
}

// Everything that makes the export normalize a document, and so walk every
// provenance in it: the entries without a box come out as they do without it.
void verify_normalizing_a_document_invents_no_box() {
  const struct {
    std::string what;
    std::function<void(docv1::Document*)> add;
    std::size_t boxes;
  } causes[] = {
      {"nothing", [](docv1::Document*) {}, 0},
      {"a box past its page",
       [](docv1::Document* document) {
         add_prov(paragraph(document, "wide")->mutable_prov(), 1, 10, 20, 612.5, 40);
       },
       1},
      {"an ordered list",
       [](docv1::Document* document) {
         add_text(document, add_group(document, "#/body", docv1::GROUP_LABEL_ORDERED_LIST),
                  docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM, "item");
       },
       0},
      {"a list item outside a list",
       [](docv1::Document* document) {
         add_text(document, "#/body", docv1::BaseTextItem::kListItem,
                  docv1::DOC_ITEM_LABEL_LIST_ITEM, "stray");
         document->mutable_texts(document->texts_size() - 1)
             ->mutable_list_item()
             ->mutable_base()
             ->add_prov()
             ->set_page_no(1);
       },
       0},
  };
  for (const auto& cause : causes) {
    docv1::Document document = base_document("page.pdf");
    add_page(&document, 1, 612, 792);
    paragraph(&document, "never found")->add_prov()->set_page_no(1);
    add_graph_cell_without_a_box(&document, 1);
    cause.add(&document);
    const bool normalized = render::needs_clamping(document) ||
                            render::has_misplaced_list_items(document) ||
                            render::has_ordered_list_groups(document);
    require_equal(normalized, cause.what != "nothing", cause.what + ": what this case is for");
    require_equal(count_of(grparse::render_canonical_json(document), "\"bbox\": {"), cause.boxes,
                  cause.what + ": only the boxes somebody measured are written");
  }
}

// A list item outside a list is moved into one, and takes along the first
// place it has.
void verify_a_moved_list_item_keeps_the_box_it_has() {
  docv1::Document document = base_document("list.pdf");
  add_page(&document, 1, 612, 792);
  add_page(&document, 2, 612, 792);
  add_text(&document, "#/body", docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "over the page break");
  auto* provs = document.mutable_texts(0)->mutable_list_item()->mutable_base()->mutable_prov();
  provs->Add()->set_page_no(1);
  add_prov(provs, 2, 72, 80, 300, 95);
  add_prov(provs, 2, 72, 95, 300, 110);

  const std::string rendered = grparse::render_canonical_json(document);
  require(rendered.contains("\"prov\": [\n        {\n          \"page_no\": 2,"),
          "the item is where its first box is");
  require(rendered.contains("\"t\": 80.0"), "in that box");
  require_equal(count_of(rendered, "\"bbox\": {"), 1U, "and in no other");
}

// A table's cells are cut to its page when it has one page, and an entry
// without a box is no second one.
void verify_an_entry_without_a_box_gives_a_table_no_page() {
  docv1::Document document = base_document("table.pdf");
  add_page(&document, 1, 612, 792);
  add_page(&document, 2, 612, 792);
  auto* table = add_table(&document, "#/body");
  add_prov(table->mutable_prov(), 1, 72, 80, 540, 200);
  table->add_prov()->set_page_no(2);
  auto* cell = add_cell(table->mutable_data(), nullptr, "wide", false, 0, 0);
  cell->mutable_bbox()->set_l(72);
  cell->mutable_bbox()->set_t(80);
  cell->mutable_bbox()->set_r(700);
  cell->mutable_bbox()->set_b(100);
  cell->mutable_bbox()->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
  require(render::needs_clamping(document), "the cell reaches past the table's page");

  const std::string rendered = grparse::render_canonical_json(document);
  require(!rendered.contains("\"r\": 700.0"), "no cell box ends past the page");
  require(rendered.contains("\"r\": 612.0"), "it ends where the page does");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("canonical-json-provenance-test", "all cases passed",
                                     {
                                         verify_an_entry_without_a_box_is_left_out,
                                         verify_a_box_with_no_origin_claims_none,
                                         verify_a_graph_cell_without_a_box_has_no_provenance,
                                         verify_normalizing_a_document_invents_no_box,
                                         verify_a_moved_list_item_keeps_the_box_it_has,
                                         verify_an_entry_without_a_box_gives_a_table_no_page,
                                     });
}
