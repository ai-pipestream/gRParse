#pragma once

// The check box that ends a numbered line
// (AssignOptions::line_end_boxes).
//
//   4   If no wages, tips, and other compensation are subject to
//       social security or Medicare tax       [ ] Check here and go to line 6.
//   18  If you're a seasonal employer ... . . . [ ] Check here.
//
// The words after such a box say what to do with it, and the line says
// what is checked. A check box is keyed by the text after it, as a box
// among options is ("[ ] Yes"), and this one comes out as "Check here.".
//
// A check box is the box of a numbered line when
// - it is keyed by the text right after it (box_before) and has no hint;
// - no other check box stands on its row, and none right over or under it
//   (no farther than kListLead line heights): the boxes of a list of
//   options stand on one line or on neighbouring lines, and the first of
//   them may share its row with the question;
// - the text nearest before it on its row is the last line of a block
//   whose first line begins with a number and goes on, with no field and
//   no upright printed rule between that text and the box;
// - the block is no part of another field's key or hint: the question
//   over a list of options stays the head of its options.

#include <span>

#include "form_keying/rules.h"
#include "form_keying/types.h"

namespace grparse::form_keying {

inline constexpr double kListLead = 2.0;

// Keys each such box by the block of its line; the words after the box are
// left as text. `rules` are the page's printed rules (separate_rules).
// Values in detected tables stay as they are. The program and its optimum
// are the same either way.
void name_line_end_boxes(std::span<const Region> regions, std::span<const Rule> rules,
                         Assignment* assignment);

}  // namespace grparse::form_keying
