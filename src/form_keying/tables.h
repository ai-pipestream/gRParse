#pragma once

// Field keys from detected table cells, and hints for value grids .

#include <map>
#include <span>
#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

struct TableFields {
  std::vector<Candidate> fields;
  std::map<int, TableSlot> slots;
};

// The grid cell of each value inside a detected table, and its key. A value
// is keyed only by lettered text of its own cell; the table's headers
// already carry the row and column association. Appends the cell key texts
// it uses to `key_texts`.
//
// A value inside one detected cell sits in that cell. Otherwise it sits in
// the row and column whose bands it overlaps most; a band is the extent of
// the single-span cells of that row or column. A value between bands takes
// the nearest band only when every row, or every column, of the grid has
// one. Printed rules correct the bands where the detected grid differs from
// the printed table.
TableFields table_fields(std::span<const Region> regions, const TableCells& table_cells,
                         std::span<const Box> rule_boxes, const std::vector<Value>& values,
                         std::vector<KeyText>* key_texts);

// The aligned key on side `first` or `second` of the one value in
// `members`, other than `key`, that a like value along that line sees
// from the same side too: the cheapest, then the first. Null when there is
// none or it costs `null_cost` or more.
const Candidate* line_head(const std::vector<int>& members, int key, Side first, Side second,
                           const std::vector<const Candidate*>& proposed,
                           const std::vector<Value>& values, double null_cost);

// Keeps an aligned header across the other axis as a field hint in value
// grids. A hint is informative only; it never changes the key.
void add_hints(const std::vector<Candidate*>& chosen,
               const std::vector<const Candidate*>& proposed, const std::vector<Value>& values,
               double null_cost);

}  // namespace grparse::form_keying
