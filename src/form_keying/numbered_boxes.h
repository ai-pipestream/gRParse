#pragma once

// The box of a numbered line that stands under the line
// (AssignOptions::numbered_boxes).
//
// A numbered line may run on for a paragraph, or end in a list of cases,
// before its box:
//
//   30  Expenses for business use of your home. Do not report ...
//       ... to figure the amount to enter on line 30 . . . . . 30 [      ]
//   31  Net profit or (loss). Subtract line 30 from line 29.
//       - If a profit, enter on both ...                    }
//       - If a loss, you must go to line 32.                  31 [      ]
//
// The box stands on the last printed line and is keyed by that line: the
// end of a paragraph, the last case of the list. The number printed right
// before the box says whose box it is: the line that begins with it.

#include <span>

#include "form_keying/types.h"

namespace grparse::form_keying {

// How far before a blank its line's number may end, in line heights.
inline constexpr double kBoxReach = 2.0;

// Gives each blank that carries a line's number the block that begins with
// that number. The number is the text nearest before the blank on its row,
// no farther than kBoxReach line heights: one line of one word with a
// digit in it, the dots of a leader and a brace before it aside. The block
// is the one block of the page whose first line starts with that word and
// goes on, begins left of the number and over the blank's lower edge, and
// is no part of another field's key or hint. The text the blank was keyed
// by is left as text. Nothing changes for a blank whose key starts with
// the number already, for check boxes and for values in detected tables.
// The program and its optimum are the same either way.
void name_numbered_boxes(std::span<const Region> regions, Assignment* assignment);

}  // namespace grparse::form_keying
