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

// The detected table, and its cell, that a box belongs to. `regions` is
// the flat list of layout regions.
Scope scope_of(const Box& box, std::span<const Region> regions, const TableCells& table_cells);

// Values, key texts, median text height, atom sources and painted cells.
// `breaks` are printed rules no joined key reaches across (join_stacks).
Inputs read_inputs(std::span<const Widget> widgets, std::span<const Region> regions,
                   const TableCells& table_cells, std::span<const Rule> breaks = {});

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
