#pragma once

// The end of a printed line that the layout gave a block of its own.
//
// A numbered line of a form ends in the label of its amount box ("3(a) $"),
// and a label can stand in two parts on one line ("Tax liability:" and
// "Month 1"). The page layout often makes the last part a block by itself,
// and a field beside it is then named by that part alone. Before a page is
// keyed such a part joins the block whose last line it goes on.
//
// Two parts of a line that belong to different fields stay apart: "Yes" and
// "No" beside their check boxes, the labels over a row of fields, a word
// between two fields, the words printed inside two date boxes.

#include <set>
#include <span>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "form_keying/types.h"
#include "form_keying_lines.h"
#include "form_page_items.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {

// Joins each one-line paragraph or list item of the page to the block whose
// last line stops before it on the same line of `words`, nearest first.
// `fields` are the boxes of the page's fields on the rendered page. Two
// parts are not joined when
// - a field stands between them on the line,
// - one stands right over or under a field and the other stands over or
//   under another field or none,
// - one is printed inside a field the other is not in, or
// - either is a check box label, or one ends between them on the line.
// A joined item is left without text and its reference is added to
// `emptied` for the caller's remove_text_items(). Nothing joins without the
// page's words.
void join_line_ends(ai::pipestream::document::v1::Document* document,
                    const PageItems& items, const PageSpace& space, const PageWords& words,
                    std::span<const form_keying::Box> fields, std::set<std::string>* emptied);

}  // namespace grparse::pdf_form
