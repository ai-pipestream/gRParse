#pragma once

// The text blocks of a form page, settled before the page is keyed.
//
// A field's key is a block of the page's text, so the keying depends on
// where one block ends and the next begins. The body of a finished
// Document cuts a form page more finely and less evenly than a key needs:
// a printed line may be shared between two items (a label and the leader
// dots and line number after it), and where the page layout marks a form,
// a key-value area or an index, every stray label in it sits in one text
// item labelled FORM, KEY_VALUE_REGION or DOCUMENT_INDEX.
//
// settle_page_blocks() reads the page's text items as a layout's answers
// and the page's printed lines as the text (form_keying/blocks.h): a
// printed line belongs to one block, the one that covers most of it; a line
// no block covers by more than a fifth, and every line of a form area, is a
// block of its own; blocks that then lie on each other are one. The items
// are rewritten to be those blocks:
// - an item whose lines are the ones it had is not touched;
// - an item that only gained lines after its last keeps its text and has
//   them appended; any other item whose lines changed gets its text from
//   its lines in the page's order, joined by single spaces, its formatting
//   runs dropped (a marker the item printed before its text stays out of
//   the text when the lines still start with it);
// - a line that became a block of its own is a new TEXT item after the
//   item its first word came from; the first one made of a form area's
//   words takes the area's place and reference;
// - an item left without lines is emptied.
//
// Only items the page can move text between take part: titles, headings,
// list items and paragraphs of this page alone, without children and
// outside a field, whose provenance places every piece of their text. All
// others (a paragraph that goes on overleaf, code, formulas) keep their
// text, and the page's lines are read without it.

#include <set>
#include <span>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "form_keying/types.h"
#include "form_keying_lines.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {

// Settles the text blocks of `page`. `widgets` are the page's widgets on
// the rendered page: a check box label's block reaches to its check box
// (form_keying_checkbox_blocks.h). Lines join across items only by their
// place among `words`: without them each item's own lines are the page's
// lines. The reference of every item left without text is added to
// `emptied` for the caller's remove_text_items().
void settle_page_blocks(ai::pipestream::document::v1::Document* document, int page,
                        const PageSpace& space, const PageWords& words,
                        std::span<const form_keying::Widget> widgets,
                        std::set<std::string>* emptied);

}  // namespace grparse::pdf_form
