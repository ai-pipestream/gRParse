#pragma once

// Values and candidate keys of one page: widgets, text atoms and joined
// key text.

#include <span>
#include <vector>

#include "form_keying/rules.h"
#include "form_keying/types.h"

namespace grparse::form_keying {

// Pages with more text atoms than this skip key joining and abstain from
// free-form keying.
inline constexpr size_t kMaxKeyTexts = 3000;

// Widgets that carry no field value for the document: a widget of zero
// height or width is an artifact, and push buttons hold no value.
bool is_skipped(const Widget& widget);

// AssignOptions::table_edges: a field that reaches no farther than this
// into a detected table's box, in points, touches the table's edge and is
// not in the table.
inline constexpr double kTableEdge = 1.0;

// The detected table, and its cell, that a box belongs to. `tables` are
// the table and document index regions of the page (table_regions), found
// once: a page has few tables and many cells. A box is in a table it
// overlaps, both ways, by more than `edge` points or with its whole width
// or height; 0 is any overlap at all, the reference's rule.
Scope scope_in(const Box& box, std::span<const Region* const> tables,
               const TableCells& table_cells, double edge = 0.0);

// The table and document index regions of `regions`, for scope_in.
std::vector<const Region*> table_regions(std::span<const Region> regions);

// Values, key texts, median text height, atom sources and painted cells.
// `breaks` are printed rules no joined key reaches across (join_stacks);
// `edge` is scope_in's, for the widgets.
Inputs read_inputs(std::span<const Widget> widgets, std::span<const Region> regions,
                   const TableCells& table_cells, std::span<const Rule> breaks = {},
                   double edge = 0.0);

// Text lines the layout split into side-by-side blocks, joined back.
std::vector<KeyText> join_lines(const std::vector<KeyText>& blocks,
                                const std::vector<Value>& values, double h);

// Keys the layout split into one block per line, joined back. Two lines
// with one of `breaks` printed between them, from the left end of both to
// the right end of both, stay two keys: the form drew them apart.
std::vector<KeyText> join_stacks(const std::vector<KeyText>& blocks,
                                 const std::vector<Value>& values, double h,
                                 std::span<const Rule> breaks = {});

}  // namespace grparse::form_keying
