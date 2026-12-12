#pragma once

// Geometric association of native AcroForm widget values with printed keys
// (FORM_FIELD_KEYING_GEOMETRIC).

#include <span>
#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

// Page size limits. A page beyond them keeps its table keys and leaves
// free-form values unkeyed, as a solver timeout does.
inline constexpr size_t kMaxKeyValuePairs = 1'000'000;
inline constexpr size_t kMaxActiveCandidates = 1000;
// Seconds the solver may spend on one page. A page that needs longer keeps
// its table keys only, so on a page near the limit the answer depends on how
// fast and how busy the machine is; that is the reference's behaviour too.
inline constexpr double kTimeLimitSeconds = 10.0;

struct AssignOptions {
  // The parity test raises it, so a slow machine still reaches the optimum
  // the fixture recorded.
  double time_limit_seconds = kTimeLimitSeconds;
  // A value in a detected table that its own cell does not name takes the
  // head of its column as its key (column_heads.h). Off, the reference's
  // rule holds alone: such a value has no key.
  bool column_heads = false;
  // Aligned neighbours that read their keys from different sides pay a
  // small cost, so that a field with a choice follows the fields around it.
  // Where neither neighbour has a choice (each has keys on one side only,
  // as a check box inside its own label has) the difference is printed, not
  // chosen, and the cost can only take a key away: a lone check box at the
  // end of a line, between rows of Yes and No boxes, went without the line
  // that names it. On, such a pair pays nothing. Off, the reference's rule
  // holds alone.
  bool printed_sides = false;
  // A text printed inside a field keys that field alone, so of the boxes a
  // text is printed across ("MM / DD / YYYY" over the three boxes of a
  // date) one takes it and the others go without or take a neighbour's
  // label. On, a text with a word inside a field (Widget::printed) is
  // inside that field, and the fields of one kind on one printed line that
  // each hold a word of it share it. Off, the reference's rule holds alone.
  bool printed_across = false;
};

// Chooses the key of every widget value on one page.
//
// `regions` are the page's layout regions, flat and ordered by id, each
// with its text cells; `table_cells` the detected cells of each table
// region; `rules` the boxes of printed rules, read only for values in
// detected tables. Every box is in top-left page coordinates. The result's
// status is "optimal", or the reason free-form keying abstained (page over
// a limit, solver out of time): the page then keeps its table keys only.
Assignment assign(std::span<const Widget> widgets, std::span<const Region> regions,
                  const TableCells& table_cells, std::span<const Box> rules,
                  const AssignOptions& options = {});

}  // namespace grparse::form_keying
