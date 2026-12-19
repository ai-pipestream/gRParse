#pragma once

// The cell that printed rules draw around a field and the text over or
// under it (AssignOptions::printed_cells).

#include <optional>
#include <span>
#include <vector>

#include "form_keying/rules.h"
#include "form_keying/types.h"

namespace grparse::form_keying {

// A printed cell and whether upright rules close it on both sides.
struct PrintedCell {
  Box box;
  bool closed = false;
  // A rule divides it into the text's tier and the value's.
  bool divided = false;
};

class PrintedCells {
 public:
  PrintedCells() = default;
  // `rule_boxes` are the thin painted boxes of the page.
  explicit PrintedCells(std::span<const Box> rule_boxes);

  // The printed cell that holds `value` and `key_text`, one over the other:
  // from the nearest rule above the upper of the two to the nearest rule
  // under the lower, each running over at least half of the value's width,
  // and sideways to the nearest upright rules that pass both, or, on a side
  // without one, to where the two rules end. nullopt when there is no rule
  // above or under, when the text does not lie in the cell, or when a rule
  // runs between the two; except one rule that divides a cell closed on
  // both sides into two tiers, the text's and the value's, which is the
  // cell's own division.
  std::optional<PrintedCell> around(const Box& key_text, const Box& value) const;

  // How many rules around() may have to look at.
  size_t size() const { return across_.size() + upright_.size(); }

 private:
  std::vector<Rule> across_;
  std::vector<Rule> upright_;
};

// Whether two cells are one: each edge within kSameLine of the other's, as
// the pieces of one rule are.
bool same_cell(const PrintedCell& a, const PrintedCell& b);

// Whether the fields of `cell` (those of `values` whose middle is in it)
// all stand on the line of `value`: the cell is that line's own.
bool one_line_of_fields(const Box& cell, const Box& value, std::span<const Value> values);

}  // namespace grparse::form_keying
