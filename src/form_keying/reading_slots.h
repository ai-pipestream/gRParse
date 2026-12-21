#pragma once

// Where a page's field items go among its text blocks.
//
// The blocks keep their reading order and the fields the order of their
// widgets; only how the two interleave is chosen, from their boxes.

#include <span>
#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

// -1 when `a` reads before `b`, 1 when after, 0 when geometry cannot tell.
// Boxes on one line (sharing half the smaller height) read left to right;
// boxes in one column (sharing any width) read top to bottom; boxes that
// share neither, as across two columns, set no order.
int reading_order(const Box& a, const Box& b);

// For each text, how many of the fields precede it once both are
// interleaved. The slots never decrease, and they minimize the text-field
// pairs that would read against reading_order(). On a tie a text goes as
// late as it can: a field that geometry leaves free stays with the fields
// before it.
std::vector<int> text_slots(std::span<const Box> texts, std::span<const Box> fields);

}  // namespace grparse::form_keying
