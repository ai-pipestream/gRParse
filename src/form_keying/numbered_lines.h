#pragma once

// The number of a line, printed again beside the line's box.
//
// A numbered line of a form often ends in its own number, set after a
// leader of dots and right before the box the line asks for:
//
//   1a  Total amount from Form(s) W-2, box 1 . . . . . . . 1a [        ]
//
// The text nearest the box is that number, and the box is keyed "1a". The
// number names the line, and the line names the box.

#include <span>

#include "form_keying/types.h"

namespace grparse::form_keying {

// Gives each field that was keyed by a repeated line number the line it
// repeats. A selected key is such a number when it is a block of one line
// and one word with a digit in it (the dots of a leader aside), and a line
// of another block ends before it on the same printed row, starts with
// that word (set as one word or several: "1 a") and goes on after it. The
// field's key becomes that block and the number together, and the fields
// the block names already take that key too. Each stays a field of its
// own, so every widget keeps its name and state.
//
// Nothing changes where the block's text is part of another field's key
// (one of its lines, a key stacked from several blocks), or where the block
// has text in more than one table scope. A block that is the shared prompt
// of a choice group stays free: a prompt makes no field.
void name_numbered_lines(std::span<const Region> regions, Assignment* assignment);

}  // namespace grparse::form_keying
