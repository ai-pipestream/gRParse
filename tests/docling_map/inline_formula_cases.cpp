// Formulas that stand in a line of text: in a paragraph, a list item, a
// heading and a table cell.

#include "cases.h"
#include "common.h"

#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docling_map_test {

namespace {

// A text document's formula object, which streams ahead of the body.
officev1::StreamPagesResponse formula_event(const std::string& name, const std::string& command) {
  officev1::StreamPagesResponse event;
  officev1::EmbeddedObject* object = event.mutable_embedded_object();
  object->set_kind(officev1::EMBEDDED_OBJECT_KIND_FORMULA);
  object->set_name(name);
  object->set_formula(command);
  return event;
}

// The run that says the object of this name stands here.
officev1::TextRun mark(const std::string& name) {
  officev1::TextRun run;
  run.set_anchored_object(name);
  run.set_char_offset(-1);
  return run;
}

// "The area is <Object1>." as text, a list item or a heading.
officev1::StreamPagesResponse sentence_event(int outline_level, int list_level) {
  officev1::StreamPagesResponse event = paragraph_event("The area is ", "", outline_level, list_level);
  *event.mutable_paragraph()->add_runs() = mark("Object1");
  *event.mutable_paragraph()->add_runs() = make_run(".", 12);
  return event;
}

void require_sound(const docv1::Document& document) {
  for (const std::string& error : grparse::docling_integrity_errors(document)) {
    require(false, "the folded document is sound: " + error);
  }
}

const docv1::TextItemBase& base_of(const docv1::BaseTextItem& item) {
  switch (item.item_case()) {
    case docv1::BaseTextItem::kFormula: return item.formula().base();
    case docv1::BaseTextItem::kListItem: return item.list_item().base();
    case docv1::BaseTextItem::kSectionHeader: return item.section_header().base();
    default: return item.text().base();
  }
}

}  // namespace

void verify_a_formula_in_a_line_stands_between_its_text() {
  grparse::DoclingMapper mapper;
  mapper.consume(document_info_event());
  mapper.consume(formula_event("Object1", "A = %pi r^2"));
  mapper.consume(sentence_event(0, -1));
  const docv1::Document& document = mapper.document();
  require_sound(document);
  require(document.body().children_size() == 1 && document.body().children(0).ref() == "#/groups/0",
          "the paragraph is one group in the body, and the formula is not beside it");
  const docv1::GroupItem& group = document.groups(0);
  require(group.label() == docv1::GROUP_LABEL_INLINE && group.children_size() == 3, "an inline group of three");
  require(group.children(0).ref() == "#/texts/1" && group.children(1).ref() == "#/texts/0" &&
              group.children(2).ref() == "#/texts/2",
          "text, formula, text in the order they stand");
  require(base_of(document.texts(1)).text() == "The area is " && base_of(document.texts(2)).text() == ".",
          "each piece has its own text");
  require(document.texts(0).has_formula() && base_of(document.texts(0)).parent().ref() == "#/groups/0",
          "the formula is the group's");
}

void verify_a_formula_in_a_list_item_stands_under_it() {
  grparse::DoclingMapper mapper;
  mapper.consume(document_info_event());
  mapper.consume(formula_event("Object1", "A = %pi r^2"));
  mapper.consume(sentence_event(0, 0));
  const docv1::Document& document = mapper.document();
  require_sound(document);
  const docv1::BaseTextItem* item = nullptr;
  for (const docv1::BaseTextItem& text : document.texts()) {
    if (text.has_list_item()) item = &text;
  }
  require(item != nullptr, "the paragraph is a list item");
  const docv1::TextItemBase& base = base_of(*item);
  require(base.text().empty() && base.children_size() == 1 && base.children(0).ref() == "#/groups/0",
          "its text is in the inline group it holds");
  require(document.groups(0).label() == docv1::GROUP_LABEL_INLINE && document.groups(0).children_size() == 3 &&
              document.groups(0).children(1).ref() == "#/texts/0",
          "the formula stands between the two pieces");
  for (const docv1::RefItem& child : document.body().children()) {
    require(child.ref() != "#/texts/0" && child.ref() != "#/groups/0", "neither is in the body by itself");
  }
}

void verify_a_heading_keeps_its_text_whole_beside_its_formula() {
  grparse::DoclingMapper mapper;
  mapper.consume(document_info_event());
  mapper.consume(formula_event("Object1", "A = %pi r^2"));
  mapper.consume(sentence_event(1, -1));
  const docv1::Document& document = mapper.document();
  require_sound(document);
  require(document.groups_size() == 0 && document.texts_size() == 2, "no group, one heading and one formula");
  require(document.texts(1).has_section_header() && base_of(document.texts(1)).text() == "The area is .",
          "the heading has all its text");
  require(base_of(document.texts(0)).parent().ref() == "#/body", "the formula stays in the body");
}

void verify_a_formula_in_a_cell_is_in_the_cells_text() {
  grparse::DoclingMapper mapper;
  mapper.consume(document_info_event());
  mapper.consume(formula_event("Object1", "A = %pi r^2"));
  officev1::StreamPagesResponse event;
  officev1::TableData* table = event.mutable_table();
  table->set_rows(1);
  table->set_columns(2);
  officev1::TableCellData* plain = table->add_cells();
  plain->set_row(0);
  plain->set_column(0);
  plain->set_text("area");
  *plain->add_paragraphs()->add_runs() = make_run("area");
  officev1::TableCellData* cell = table->add_cells();
  cell->set_row(0);
  cell->set_column(1);
  cell->set_text("is ");
  *cell->add_paragraphs()->add_runs() = make_run("is ");
  *cell->mutable_paragraphs(0)->add_runs() = mark("Object1");
  mapper.consume(event);
  const docv1::Document& document = mapper.document();
  require_sound(document);
  const std::string latex = base_of(document.texts(0)).text();
  require(!latex.empty(), "the formula has its text");
  const docv1::TableItem& item = document.tables(0);
  require_equal(item.data().table_cells(1).text(), "is $" + latex + "$", "the formula in the cell's text");
  require_equal(item.data().grid(0).cells(1).text(), "is $" + latex + "$", "and in the grid's copy");
  require_equal(item.data().table_cells(0).text(), "area", "a cell without one is as it was");
  require(document.body().children_size() == 1 && document.body().children(0).ref() == "#/tables/0",
          "the formula is not in the body beside the table");
  require(base_of(document.texts(0)).parent().ref() == "#/tables/0" && item.children_size() == 1 &&
              item.children(0).ref() == "#/texts/0",
          "it is the table's item");
}

void verify_a_mark_for_a_picture_changes_nothing() {
  grparse::DoclingMapper mapper;
  mapper.consume(document_info_event());
  officev1::StreamPagesResponse event = paragraph_event("bold ");
  event.mutable_paragraph()->mutable_runs(0)->set_weight(150.0f);
  *event.mutable_paragraph()->add_runs() = mark("Image1");
  officev1::TextRun tail = make_run("text", 5);
  tail.set_weight(150.0f);
  *event.mutable_paragraph()->add_runs() = tail;
  mapper.consume(event);
  const docv1::Document& document = mapper.document();
  require_sound(document);
  require(document.texts_size() == 1 && document.groups_size() == 0, "one text item");
  const docv1::TextItemBase& base = base_of(document.texts(0));
  require(base.text() == "bold text" && base.formatting().bold(), "the text is whole and all of it bold");
  require(base.spans_size() == 1 && base.spans(0).range().start() == 0 && base.spans(0).range().end() == 9,
          "the mark does not split the bold span");
}

}  // namespace docling_map_test
