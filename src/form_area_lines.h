#pragma once

// Form areas whose loose text arrives as one block.
//
// Where the page layout marks a form, a key-value area or an index, the
// text in it that no finer block claims is assembled into one text item
// labelled FORM, KEY_VALUE_REGION or DOCUMENT_INDEX: every stray label of
// the form in one paragraph. A field's key is one of those labels, so
// before a page is keyed each such item is taken apart into its printed
// lines (form_keying_lines.h):
// - a line that goes on where a block's last line stops (the leader dots
//   and the line number after a numbered line of a tax form), or that leads
//   into a block's first line, joins that block: a printed line belongs to
//   one block;
// - a line that is the line before it gone on stays with it: a label
//   wrapped at the end of the measure, where the first line ends in a word
//   and the first word of the next, set directly under it, would not have
//   fitted after it;
// - every other line becomes a TEXT item of its own, in the item's place
//   and in its order. The first of them keeps the item's reference; the
//   others are new items after it under the same parent.
// The lines are ordinary blocks of the page from then on: the area itself,
// whose box the document does not keep, is not rebuilt around them.

#include <set>
#include <span>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "form_keying_lines.h"
#include "form_page_items.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {

// A block a line can join: a paragraph, heading, list item or check box
// label of `page` alone, outside any field.
bool is_block(const ai::pipestream::document::v1::BaseTextItem& item, int page);

// Makes `base` the lines `lines` of `from` and nothing else: their texts
// joined by spaces as its text, their pieces as its provenance, each
// spanning its part of that text. The label stays. `lines` is not empty.
void keep_lines(std::span<const PrintedLine* const> lines,
                const ai::pipestream::document::v1::TextItemBase& from,
                ai::pipestream::document::v1::TextItemBase* base);

// Adds `line`, a line of `from`, to the end of `base`: its text after a
// space, and its pieces as provenance entries spanning that text.
void append_line(const PrintedLine& line, const ai::pipestream::document::v1::TextItemBase& from,
                 ai::pipestream::document::v1::TextItemBase* base);

// Takes apart the FORM, KEY_VALUE_REGION and DOCUMENT_INDEX text items of
// the page. An item with text on another page too, with children, or inside
// a field is left as it is. Lines join another block only by their place
// among `words`: a line the page has no words for (all of them when `words`
// is empty) becomes a block of its own. An item whose every line joined
// another block is left without text: its reference is added to `emptied`
// for the caller's remove_text_items().
void split_form_areas(ai::pipestream::document::v1::Document* document,
                      const PageItems& items, const PageSpace& space, const PageWords& words,
                      std::set<std::string>* emptied);

}  // namespace grparse::pdf_form
