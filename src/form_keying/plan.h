#pragma once

// What a page's assignment does to the page: the field items it makes, where
// each goes, and which printed text leaves the body because it became a key.
// Pure like assign(): regions and an Assignment in, a Plan out.

#include <map>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

// A widget box belongs to a form region that covers this much of it, and a
// paragraph hosts a field in place when it covers this much of each widget.
// (kWidgetCoverage, types.h.) A text block is a painted copy of a widget's
// value when more than this much of it lies inside the widget.
inline constexpr double kDuplicateContainment = 0.6;

// One field item: a key with the values it names, or one value without a key.
struct Unit {
  // Index into Assignment::key_texts; -1 for a value without a key.
  int key = -1;
  // Positions in Assignment::values, in the association's order.
  std::vector<int> values;
  // Index into Assignment::key_texts of extra context (a column header of a
  // grid of like values); -1 for none. A field in a table cell has one only
  // when it is named by the label of its row (AssignOptions::row_labels).
  int hint = -1;
  // The key was read from text cells, which leave the body. False for a key
  // that is the text of a table cell: the table keeps its text.
  bool consumes = false;
};

// The field items that sit in one cell of a detected table.
struct CellFields {
  int table = 0;
  std::pair<int, int> rows;
  std::pair<int, int> columns;
  // Indices into Plan::units.
  std::vector<int> units;
};

struct Plan {
  // Ordered by the first value of each.
  std::vector<Unit> units;
  // Units whose values all sit in one table cell, by cell: table by table,
  // tables and their cells in the order they first come up. The table's own
  // headers carry the association.
  std::vector<CellFields> table_cells;
  // (region id, unit): a paragraph that is one field's whole key and holds
  // all its widgets stays where it is and becomes that field item.
  std::vector<std::pair<int, int>> inline_items;
  // (form region id, units): the other units, grouped by the form region
  // their first widget lies in, forms in the order they first come up.
  std::vector<std::pair<int, std::vector<int>>> form_items;
  // Units in no form region.
  std::vector<int> loose_items;

  // The regions of inline_items.
  std::set<int> hosts;
  // Regions whose every printable cell became a key: they leave the body.
  std::set<int> dropped;
  // Regions that gave some of their cells to keys: region id -> those cells
  // (cell indices), which leave the region; the rest stays in the body.
  std::map<int, std::set<int>> trimmed;
  // Text regions that only show a widget's value again, as painted on the
  // page: they leave the body, the value is on the field item.
  std::set<int> duplicates;
};

// `regions` as passed to assign(), with each region's parent set.
Plan plan(const Assignment& assignment, std::span<const Region> regions);

}  // namespace grparse::form_keying
