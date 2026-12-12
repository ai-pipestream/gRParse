#pragma once

// The first line of a label set around its blank
// (AssignOptions::first_lines).
//
// A label in the corner of a printed box is set around the blank it names:
// its first line runs across the box, over the blank, and the lines under
// it stop short where the blank begins ("Amount of estimated tax you are
// paying" over "by check or" and "money order.", with the amount to the
// right of those two). The layout takes the long line and the short ones
// for two blocks, and the blank is keyed by the short ones alone.
//
// A line is the first line of the key of a blank when
// - the key stands left of the blank and ends before it, and keys nothing
//   else;
// - the line is one line of text, no heading and no page furniture, set
//   right over the key's first line (no farther than kFirstLead line
//   heights, in like size), and starts where the key starts (kFirstEdge
//   line heights);
// - the line runs on over the blank, which begins no farther than
//   kFirstReach line heights under it;
// - nothing stands between the line and the blank: no text, no other
//   field, and no printed rule but the blank's own frame; and no rule
//   parts the line from the key;
// - no field stands on the line's own row: a line with a field of its own
//   is that field's label;
// - no field is keyed or hinted by the line or a piece of it.

#include <span>

#include "form_keying/rules.h"
#include "form_keying/types.h"

namespace grparse::form_keying {

inline constexpr double kFirstLead = 0.75;
inline constexpr double kFirstEdge = 1.0;
inline constexpr double kFirstReach = 3.0;

// Puts such a line before the key of its blank: the field is keyed by the
// two as one text, and the line leaves the body with the key. `rules` are
// the page's printed rules (separate_rules). The program and its optimum
// are the same either way.
void name_first_lines(std::span<const Rule> rules, Assignment* assignment);

}  // namespace grparse::form_keying
