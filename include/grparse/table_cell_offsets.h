#pragma once

// docling-core 7ae50c5 (#887) TableCell offset rules, applied when a
// Document from a collector is accepted. Each of start_row_offset_idx,
// end_row_offset_idx, start_col_offset_idx and end_col_offset_idx must be
// >= 0 (Field(ge=0)), and neither range may be inverted: end < start is
// rejected (check_offset_ranges). An empty range (end == start) and 0 are
// valid. The fields stay int32 on the wire.

#include <optional>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse {

// The first TableCell in `document` that breaks a rule, as
// "<path>: <rule>" (the path names the field from the Document root, for
// example "tables[0].data.table_cells[3].end_row_offset_idx (-1) must be >= 0").
// nullopt when every cell is valid. Every TableCell anywhere in the
// message tree is checked (table_cells, grid, unplaced_cells, chart data).
std::optional<std::string> table_cell_offset_error(
    const ai::pipestream::document::v1::Document& document);

}  // namespace grparse
