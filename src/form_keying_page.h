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
  // For a table region: the position in the table's data.table_cells of
  // each entry of table_cells[id].
  std::map<int, std::vector<int>> table_cell_positions;
};

// The layout label an item of the document reads as; kOther for a label
// the keying does not tell apart. Loose text of a form area (FORM,
// KEY_VALUE_REGION) reads as a paragraph.
form_keying::Label keying_label(ai::pipestream::document::v1::DocItemLabel label);

// The page's widgets on the rendered page, one per PdfPageWidgets::fields
// entry, in that order.
std::vector<form_keying::Widget> keying_widgets(const PdfPageWidgets& page,
                                                const PageSpace& space);

// Reads page `page.page_number` of `document`.
//
// Regions are the text items with a box on the page (document order), then
// its tables, then its pictures; an item listed under a table or a picture
// is that region's child. A text item's cells are its printed lines on the
// page (form_keying_lines.h, with the words of `page.text_cells`), and its
// box closes around them; a checkbox item's box also takes in the checkbox
// beside its label (form_keying_checkbox_blocks.h). An item with text on
// another page too is read without its label (KeyingPage::kept_whole). A
// FORM or KEY_VALUE_REGION text item that settle_page_blocks() left whole
// reads as a paragraph. Rules are read only when the page has a table with
// detected cells: every stroked horizontal or vertical path segment, and
// every painted path at most form_keying::kThin thick.
KeyingPage read_keying_page(const ai::pipestream::document::v1::Document& document,
                            const PdfPageWidgets& page);

}  // namespace grparse::pdf_form
