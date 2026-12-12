#pragma once

// The lines of one entry (AssignOptions::entry_lines).
//
// An entry that takes more than one line is printed as a field per line:
// "Name and address" over a line for the name and a taller one under it for
// the address, or a blank after a label that runs on in full lines under
// it. Only the first line stands by the label. The lines under it have no
// text of their own and go without a key, or take whatever is printed near
// them: the sentence under the address, the option beside the blank.
//
// A text field continues the text field right over it when
// - the two touch (no farther apart than kEntryGap line heights), end at
//   the same right edge and the lower starts at the upper's left edge or
//   left of it (kEntryEdge points), and
// - the lower one's line is bare: no lettered text in it or before it on
//   its line. Text after it names another field (the label over the box
//   beside it, the option printed after a blank).
// Lines continue lines, so an entry may have any number of them.

#include "form_keying/types.h"

namespace grparse::form_keying {

inline constexpr double kEntryGap = 0.25;
inline constexpr double kEntryEdge = 2.0;

// Gives every continuation line the key of its entry's first line: the
// line becomes a field of its own under that key, selected right after the
// first line's field, as fields that share one key are (each widget keeps
// its name and state), and whatever the line was keyed by alone is left as
// text. A line keyed together with other fields, a line that already has
// its first line's key, and the lines of an entry whose first line has no
// key stay as they are. Values in detected tables are no entry lines. The
// program and its optimum are the same either way.
void name_entry_lines(Assignment* assignment);

}  // namespace grparse::form_keying
