#pragma once

// A label printed in a ruled cell of its own over the cell it heads.
//
// A form may rule a field's label in two tiers: "Date of Rehire (if
// applicable)" in a cell by itself, and under it a cell with "Date
// (mm/dd/yyyy)" and the field. The two cells have the same left and right
// edges, so the upper one heads that one cell and both texts name its
// field; the layout returns them as two blocks, and the field is named by
// the lower one alone. A head cell that is wider than the cell under it
// ("New Name (if applicable)" over the cells of a last name, a first name
// and an initial) heads a group and stays what it is.

#include <set>
#include <span>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "form_keying/types.h"
#include "form_keying_lines.h"
#include "form_page_items.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {

// How far apart two edges of printed cells may be and still be one edge,
// in points.
inline constexpr double kCellEdge = 2.0;
// How far under the rule between the two cells the lower cell's text may
// start, in heights of the head's line.
inline constexpr double kHeadReach = 2.0;

// Joins each one-line paragraph of the page that stands alone in a printed
// cell (form_keying::printed_cell over `rules`, thin boxes on the rendered
// page) to the block in the cell right under it, as that block's first
// line, when
// - the two cells share their left and right edges and the rule between
//   them,
// - the upper cell holds no field of `fields` and no other text, and
// - the lower cell holds a field and one block of text, all of it, which
//   starts no further than kHeadReach line heights under that rule.
// Both are plain paragraphs (no list marker, not a heading, not a check
// box label, not inside a field); formatting runs move with their text. The
// joined paragraph is left without text and its reference is added to
// `emptied` for the caller's remove_text_items(). Nothing joins on a page
// without rules.
void join_cell_heads(ai::pipestream::document::v1::Document* document,
                     const PageItems& items, const PageSpace& space, const PageWords& words,
                     std::span<const form_keying::Box> fields,
                     std::span<const form_keying::Box> rules, std::set<std::string>* emptied);

}  // namespace grparse::pdf_form
