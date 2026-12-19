#pragma once

// A block that goes on under the end of a label.
//
// A label of a form often runs out in a dot leader to the field it names:
// "LLC. Enter the tax classification . . . . [ ]". The label ends at that
// field. What is printed on the lines under it is another text (a note on
// the line, the next line of the form), and the page layout sometimes
// returns the two as one block: the field and the check box of the line
// are then named by the label and the note together. Before a page is
// keyed such a block is cut after the leader.

#include <span>

#include "ai/pipestream/document/v1/document.pb.h"
#include "form_keying/types.h"
#include "form_keying_lines.h"
#include "form_page_items.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {

// How far after the last dot of a leader its field may start, in heights
// of that line. The dots of a leader are set about two line heights apart.
inline constexpr double kLeaderReach = 3.0;

// Cuts each plain paragraph and check box label of the page after a printed
// line that ends in a dot leader (two dots or more) where one of `fields`,
// boxes on the rendered page, stands on that line after the last dot, no
// further than kLeaderReach line heights, and the block has lines under
// it. The block keeps the lines down to the leader, with its label and its
// reference; the lines after it become a TEXT item after it under the same
// parent, which is cut the same way. Formatting runs go to the part they
// are in. Items with a list marker, headings, and items inside a field
// are left whole.
void cut_leader_ends(ai::pipestream::document::v1::Document* document,
                     const PageItems& items, const PageSpace& space, const PageWords& words,
                     std::span<const form_keying::Box> fields);

}  // namespace grparse::pdf_form
