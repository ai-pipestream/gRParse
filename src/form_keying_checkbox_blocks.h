#pragma once

// The checkbox of a checkbox block.
//
// The layout sees a checkbox and its label as one block, and the keying
// names a checkbox by the text of the block that holds it. A checkbox item
// of the Document keeps the label's words only, so the region read from it
// closes around the text and the checkbox drawn beside it lies outside:
// the keying would then look for the checkbox's name among every text near
// it, and the label would be free to name a neighbour.

#include <set>
#include <span>
#include <vector>

#include "form_keying/types.h"

namespace grparse::pdf_form {

// How far from the end of a label's line its checkbox may stand, in heights
// of that line. Labels are set about half a line from their checkbox; the
// widest spacing on the forms this was measured on is three lines.
inline constexpr double kCheckboxReach = 3.0;

// Widens each checkbox region of `regions` to take in its checkbox: the
// check box or radio button of `widgets` that stands on one of the
// region's lines (sharing at least half the height of the lower of the
// two) before the line's start or after its end, no further than
// kCheckboxReach line heights, or on the line itself. A region takes one
// widget and a widget joins one region, the closest pairs first (then the
// earlier region, then the earlier widget). Regions with no line, and
// widgets no label is close to, are left as they are. Returns the regions
// that took in a widget.
std::set<int> take_in_checkboxes(std::span<const form_keying::Widget> widgets,
                        std::vector<form_keying::Region>* regions);

}  // namespace grparse::pdf_form
