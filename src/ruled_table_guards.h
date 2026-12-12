#pragma once

// Signs that a table's rules separate groups of rows or columns, not the
// rows and columns themselves.

#include <span>
#include <vector>

#include "grparse/ocr_types.h"

namespace grparse::ruled_table {

// Whether some ruled column of `cells` (`cols` columns) keeps a gutter clear
// in its own body cells with text on both sides of it: the column holds
// columns the rules do not separate.
bool text_keeps_own_columns(const std::vector<StructuredCell>& cells, int cols,
                            std::span<const OcrLine> lines);

// Whether the structure model's cells of `table` show, inside one ruled row
// or column of `cells`, two or more of their own rows or columns that each
// hold text in more than one cell. One model row with text in a single
// cell is a wrapped line the model split off, and proves nothing.
bool model_sees_finer_grid(const std::vector<StructuredCell>& cells, const OcrPage& page,
                           const LayoutRegion& table);

}  // namespace grparse::ruled_table
