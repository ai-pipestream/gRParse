#pragma once

// Lines that a brace joins.
//
// A form sets a choice of amounts as a list beside one tall brace:
//
//                  • $768,700 if you're married filing jointly
//   9   Enter:  {  • $640,600 if you're single               }  . . .  9  $
//                  • $384,350 if you're married filing separately
//
// The brace says that the lines beside it are one text with what leads into
// it. The page layout returns them as separate blocks (the brace is on one
// line of the text layer with one of them), and the field at the end of
// the row was named by that one alone. Before a page is keyed the blocks a
// brace spans join the block the brace is in.

#include <set>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "form_keying_lines.h"
#include "form_page_items.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {

// An opening brace spans lines when it is at least this many times as tall
// as the words of its line.
inline constexpr double kBraceLines = 2.0;

// For each plain paragraph of the page with a piece "{" at least kBraceLines
// times as tall as the middle one of the other pieces of its line: the
// paragraphs and list items whose every line has its middle between the
// brace's top and bottom, starts right of the brace and ends left of the
// closing brace of like height on its row (when there is one) are added to
// the end of that paragraph, top line first. Headings, check box labels and
// items inside a field join nothing. A joined item is left without text
// and its reference is added to `emptied` for the caller's
// remove_text_items().
void join_braced_lines(ai::pipestream::document::v1::Document* document,
                       const PageItems& items, const PageSpace& space, const PageWords& words,
                       std::set<std::string>* emptied);

}  // namespace grparse::pdf_form
