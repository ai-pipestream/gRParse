#pragma once

#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/pdf_form_widgets.h"
#include "grparse/warning.h"

namespace grparse {

// PDF AcroForm widgets folded into the Document with each field's key
// chosen from the text printed on the page (FORM_FIELD_KEYING_GEOMETRIC),
// where fold_pdf_form_widgets takes the key from the widget itself.
//
// For every page with widgets the page is read back from the finished
// Document: its text items, tables and pictures as layout regions, each
// text item as the lines printed in it, measured on the words the backend
// sent, with the printed rules the backend sent; a checkbox item's region
// is widened to the checkbox beside its label, which the layout saw in one
// block with it (src/form_keying_checkbox_blocks.h), and the words of
// such a block that stay in the body are text, the widget's field being
// the box. Loose text of a form
// area that the document holds as one item is taken apart into its lines
// first (src/form_area_lines.h), and stays that way: lines that become no
// key are paragraphs of the body. The end of a printed line that the layout
// made a block of its own (the label of the amount box after a numbered
// line) joins the block the line starts in, unless the two name different
// fields (src/form_line_ends.h). The keying picks for each widget value the
// printed text that names it (src/form_keying: geometric candidates, one
// small integer program per page). A field in a table cell that prints no
// text of its own takes the head of its column as its key, unless the table
// was detected across its printed column rules
// (src/form_keying/column_heads.h). A field with keys on one side only is
// not left without a key because the fields around it read theirs from
// another side (form_keying::AssignOptions::printed_sides). A text whose
// words are printed inside several boxes of one line (the pattern of a date
// across its three boxes) names each of those boxes
// (form_keying::AssignOptions::printed_across). A line of running text
// that passes over a blank is not the label of the blank's cell, the nearer
// of two far labels on one side is preferred, and the boxes of one value
// set side by side (dollars and cents) share the label that names it
// (AssignOptions::passing_lines, nearer_keys, parts). A label ends where
// its dot leader reaches a field, whatever the layout put in its block
// under it (src/form_leader_ends.h), and the blank right after a check box
// label is that option's entry (AssignOptions::option_entries). A label
// printed in a ruled cell of its own over one cell of the same width is
// the first line of that cell's label (src/form_cell_heads.h), and the
// lines set beside a tall brace are one text with what leads into the
// brace (src/form_braced_lines.h). A box keyed by the number of its line,
// printed again right before it after a leader, takes the line that number
// repeats (src/form_keying/numbered_lines.h). A text over or under a field
// in one printed cell with it is that field's label however far the form
// sets them apart, and the head of a cell divided into a head and a row of
// boxes names each box (AssignOptions::printed_cells). A field set right
// under another as the next line of one entry, with no text on its own
// line, is named with the entry's first line
// (src/form_keying/entry_lines.h). Two lines set under one another with a
// printed rule between them that runs past both are two labels, never one
// (AssignOptions::printed_breaks). A text set over a field in the field's
// own cell names it also where the layout took the text for a page header
// or footer (AssignOptions::furniture_labels). The first row of a grid of
// like fields is named by its row's label like the rows under it, with
// the head over its column as hint (src/form_keying/grid_lines.h). A
// blank that starts right after a whole label on the label's line is in
// that label's cell, as a text touching a field from above is
// (AssignOptions::label_blanks). A field in an empty table cell whose row
// begins with a label is named by that label, with the head of its column
// as hint (AssignOptions::row_labels). A field that only touches the edge
// of a table is a field of the page, not of the table
// (AssignOptions::table_edges). The blanks of one line that follow one
// label with nothing lettered between them share it
// (AssignOptions::label_runs). A page header or footer that a leader of
// dots ties to a field on its line is that field's label
// (AssignOptions::leader_labels). A hint stays only where it is the head
// of the field's row or column (AssignOptions::hint_heads). The text
// right after a check box is that box's label and no prompt of other
// boxes (AssignOptions::option_labels). The line of a label set around
// its blank that runs on over the blank is the label's first line
// (AssignOptions::first_lines). A blank with a line's number printed
// right before it is named by the block that begins with that number
// (AssignOptions::numbered_boxes), and the lone check box that ends a
// numbered line by that line (AssignOptions::line_end_boxes). The
// program keeps the candidates of one line of text apart with one row and
// is solved without presolve probing (AssignOptions::compact_program).
// The result is written into the document:
// - one FieldItem per key, holding the key (a field_key text at the printed
//   key's box), a value item per widget it names (as fold_pdf_form_widgets
//   builds them) and, for a grid of like values, a field_hint text with the
//   header along the other axis; a value no printed text names keeps a
//   FieldItem without a key;
// - the typed widget state rides on the FieldItem as there. A key that
//   names several widgets (a radio group, a date in three boxes) carries
//   each property all its widgets share, so widgets of one field keep
//   everything and widgets of different fields keep no field_name;
// - printed text that became a key leaves the body: a block that is all
//   key is removed, a block that gave some of its lines keeps the rest, and
//   a block that only shows a filled value again is removed. A group that
//   is left without children goes too (remove_empty_groups, which takes
//   every empty group of the document);
// - a paragraph that is one field's whole key and contains its widgets
//   becomes that field item where it stands; fields in a table cell go
//   into a field region the cell points to; every other field is placed in
//   the body among the page's blocks by geometry, each run in a field
//   region of its own.
//
// The returned warnings name each page where the keying had less to go on
// than it asks for (WARNING_CODE_PAGE_PASS_INCOMPLETE): the backend did not
// send the page's words, so printed lines were formed from the document's
// own word boxes; it did not send the painted paths of a page with tables,
// so values in tables were placed by the detected cells alone; or the
// keying abstained (a page past its size limits, a search for candidates
// past its step limit, the solver out of time: `time_limit_seconds` per
// page), so values outside tables are kept without keys. A page past the
// deployment's page limits (by default 10,000 widgets, 100,000 words,
// 100,000,000 widget and word pairs or 2,000,000 painted segments, each a
// GRPARSE_FORM_KEYING_MAX_PAGE_* setting, src/form_keying_limits.h) is not
// read at all, and all its values are kept without keys. The number of
// pages has no such limit: the cost is what the pages hold. Deterministic apart from the
// solver's time limit.
std::vector<Warning> fold_pdf_form_widgets_geometric(
    const std::vector<PdfPageWidgets>& pages, const std::string& engine,
    ai::pipestream::document::v1::Document* document, double time_limit_seconds = 10.0);

}  // namespace grparse
