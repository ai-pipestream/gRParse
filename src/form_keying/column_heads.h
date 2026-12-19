#pragma once

// Keys for table values that their own cell does not name, from the head of
// their column (AssignOptions::column_heads).
//
// table_fields() keys a value in a detected table only by lettered text of
// its own cell. A table that prints a header row above rows of empty cells
// to fill in then leaves every field without a key, although the header
// names it. This step is not part of the reference keying, whose tables
// seldom have such cells (its table reader lists cells with text only).

#include <map>
#include <span>
#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

// A printed rule this far inside a detected cell's box runs through the
// cell; nearer its edge it is the cell's own border.
inline constexpr double kRuleInside = 2.0;

// One table-cell candidate for each value that sits in a detected table
// (`slots`) and that no text of its own cell can name: its slot has no key,
// and, when it lies inside one detected cell, that cell has no lettered
// text and `key_texts` holds no text of that cell's scope. Its key is the
// text of the head of its column: among the detected cells with a box and
// lettered text that end at or above the value's first row and span its
// first column, the one that ends lowest (then starts lowest, then comes
// first). A value with no such cell above it stays without a key. The value
// keeps its slot: the field stays in its own cell. Appends the head texts
// it uses to `key_texts`, one per head cell.
//
// With `row_labels` a value whose row begins with a label is named by that
// label and takes the head of its column as its hint, the way a grid of
// like fields outside a table is named: the label is the one cell with
// lettered text that lies within the value's rows and ends at or before the
// value's first column. A cell that reaches into other rows (a word set
// between two groups of columns) is no row's label; a row with two such
// cells is a row of labelled entries and has no label of its own, and
// neither has a row that begins with a number alone.
//
// A table gives no head at all when a printed vertical rule (`rule_boxes`,
// the page's painted shapes) runs through one of its detected cells with
// lettered text, at the height of the cell's middle: the table was not
// detected along its printed columns, so the texts of its cells mix the
// words of neighbouring columns and a head would name the wrong one.
std::vector<Candidate> column_head_fields(const TableCells& table_cells,
                                          std::span<const Box> rule_boxes,
                                          const std::vector<Value>& values,
                                          const std::map<int, TableSlot>& slots,
                                          bool row_labels, std::vector<KeyText>* key_texts);

}  // namespace grparse::form_keying
