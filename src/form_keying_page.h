#pragma once

// One page of a finished Document as the geometric keying reads it: the
// widgets, the page's items as layout regions with the lines printed in
// them, the detected cells of its tables and its printed rules, all on the
// rendered page in top-left points (PdfPageFrame).

#include <map>
#include <set>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "form_keying/types.h"
#include "form_keying_lines.h"
#include "form_page_items.h"
#include "grparse/pdf_form_widgets.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {

struct KeyingPage {
  explicit KeyingPage(const PageSpace& page_space) : space(page_space) {}

  PageSpace space;
  // One per PdfPageWidgets::fields entry, in that order.
  std::vector<form_keying::Widget> widgets;
  // Region ids are positions in this list.
  std::vector<form_keying::Region> regions;
  form_keying::TableCells table_cells;
  std::vector<form_keying::Box> rules;
  // The Document item each region stands for.
  std::vector<std::string> refs;
  // Regions whose item the fold leaves as it is, whatever the plan says of
  // their text: an item that also has text on another page (a paragraph a
  // page break split, merged back into one item), whose lines here are only
  // part of it, and a code block.
  std::set<int> kept_whole;
  // Checkbox regions that took in a check box widget beside their label
  // (form_keying_checkbox_blocks.h): the widget is that box.
  std::set<int> checkbox_blocks;
  // For a table region: the position in the table's data.table_cells of
  // each entry of table_cells[id].
  std::map<int, std::vector<int>> table_cell_positions;
};

// Reads page `page.page_number` of `document`; `items` are that page's.
//
// A text widget lists the lettered words of `page.text_cells` that are
// printed inside its box, its own value aside
// (form_keying::Widget::printed).
// Regions are the text items with a box on the page (document order), then
// its tables, then its pictures; an item listed under a table or a picture
// is that region's child. A text item's cells are its printed lines on the
// page (form_keying_lines.h, with the words of `page.text_cells`), and its
// box closes around them; a checkbox item's box also takes in the checkbox
// beside its label (form_keying_checkbox_blocks.h). An item with text on
// another page too is read without its label (KeyingPage::kept_whole). A
// FORM or KEY_VALUE_REGION text item that split_form_areas() left whole
// reads as a paragraph. `rules` are the page's printed rules
// (printed_rule_boxes).
KeyingPage read_keying_page(const ai::pipestream::document::v1::Document& document,
                            const PageItems& items, const PdfPageWidgets& page);

// The page's widgets alone, for a page the keying does not read: no
// regions, no rules, and no words printed inside a widget.
KeyingPage read_keying_widgets(const ai::pipestream::document::v1::Document& document,
                               const PageItems& items, const PdfPageWidgets& page);

// What `page.shapes` draws that can be a printed rule, on the rendered
// page: every stroked horizontal or vertical path segment, and every
// painted path at most form_keying::kThin thick.
std::vector<form_keying::Box> printed_rule_boxes(const PdfPageWidgets& page,
                                                 const PageSpace& space);

// The boxes of `page.fields` on the rendered page, in their order: the
// boxes of KeyingPage::widgets.
std::vector<form_keying::Box> field_boxes(const PdfPageWidgets& page, const PageSpace& space);

}  // namespace grparse::pdf_form
