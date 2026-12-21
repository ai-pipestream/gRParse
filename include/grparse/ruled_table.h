#pragma once

// A table's grid read from the rules the page prints around its cells.
//
// A PDF that draws a table with rules states the grid itself: where every
// column and row ends, and which cells span several of them. Read from the
// rules, the grid is the printed one; a structure model reading the raster
// can only approximate it.

#include <optional>
#include <vector>

#include "grparse/ocr_types.h"

namespace grparse {

// Joins collinear rule pieces: many producers draw a border cell by cell.
// `rules` are in page pixels; a piece shorter than a tick after joining is
// dropped. Deterministic for any input order.
std::vector<PrintedRule> join_printed_rules(std::vector<PrintedRule> pieces,
                                            double pixels_per_point);

// The cells the page's printed rules draw inside `table`, in the page's
// pixel space and row-major order, or nullopt when the rules do not draw
// the table's grid there:
//   - fewer than two ruled columns or rows, or a ruled area that is not a
//     rectangle;
//   - a ruled column whose cells keep a gutter clear between text on both
//     sides, or a ruled row or column in which the structure model's cells
//     (`table.structured_cells`, when a model ran) show several rows or
//     columns that each hold text in more than one cell. The rules then
//     separate groups of rows or columns, as in a table ruled only around
//     its header and frame, and the model's grid is the finer one.
//
// A cell spans the grid positions between the rules that bound it, so a rule
// that stops short leaves a spanning cell. A side of the table without a
// rule closes at the region's box. The rows above the first row boundary
// that no cell crosses are the header.
std::optional<std::vector<StructuredCell>> ruled_table_cells(const OcrPage& page,
                                                             const LayoutRegion& table);

}  // namespace grparse
