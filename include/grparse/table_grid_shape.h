#pragma once

// The shape rule for a collector's table grids: TableData.grid, when a
// collector sends one, holds num_rows rows of num_cols cells each, the
// spanning cells repeated at every position they cover. A short row leaves
// positions with no cell, which readers of the grid (the canonical export,
// the eval's table check) index past. Checked on the pdf collector's
// Document, whose tables come from a backend rather than from gRParse.

#include <optional>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse {

// The first table in `document` whose grid breaks the rule, as
// "tables[<i>].data.grid: <what>" (for example "tables[10].data.grid[4] has
// 4 cells, num_cols is 5"). nullopt when every grid fits or is absent.
std::optional<std::string> table_grid_shape_error(
    const ai::pipestream::document::v1::Document& document);

}  // namespace grparse
