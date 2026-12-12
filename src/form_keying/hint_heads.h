#pragma once

// A hint is the head of its field's row or column
// (AssignOptions::hint_heads).
//
// A field in a grid of like fields carries as its hint the text across the
// other axis that a like field along that line sees too: the head of a
// column for a field named by its row, the head of a row for a field named
// by its column. On a page that is not a grid all over, the nearest such
// text is often something else: the label of the line printed over a
// column of amounts, a text under or after the fields, a line that runs
// across the page over them.

#include "form_keying/types.h"

namespace grparse::form_keying {

// How far past either end of a blank the head of its line may reach, in
// line heights.
inline constexpr double kHeadReach = 3.0;

// Takes the hint from each selected field outside a table whose hint is
// not the head of the field's row or column; no key changes. A head
//  - stands before its line of fields: over a column or left of a row,
//    never under or after the field;
//  - is no other field's label: a text that is the key of a selected
//    field, whole or in part, heads nothing, unless the fields it keys are
//    like fields of the same line that it faces from the same side (the
//    head of a column whose first field has no label of its own), or the
//    boxes of a choice group it is the prompt of, for those boxes;
//  - over or before a blank, stands with the blank's line: it reaches no
//    farther than kHeadReach line heights past either end of the blank,
//    the blanks set side by side with it counted in. The question over a
//    block of check boxes is as wide as the block and is not held to this.
void keep_heads(Assignment* assignment);

}  // namespace grparse::form_keying
