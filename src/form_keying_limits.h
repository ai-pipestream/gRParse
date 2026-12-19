#pragma once

// Which pages the geometric fold reads (pdf_form_geometric.h).
//
// Reading a page pairs its widgets with its words (the words printed inside
// a widget, the values a widget paints) and its painted rules with one
// another, and the keying compares its values with one another; the
// keying's own limits (on texts, value and text pairs, candidates, the
// candidate search and the solver's time) apply only after that. So a page
// past these bounds is not read: its widgets become fields without keys.
// The bounds lie about seven times past the largest page of the 13 recorded
// forms (132 widgets, 1,721 words, 160,000 widget and word pairs, 1,868
// painted segments), so a hostile page costs no more than one at the bounds.
// A document has no bound of its own: each page is read from its own items
// alone (form_page_items.h, form_page_body.h), so a document costs what its
// pages hold.

#include <cstddef>
#include <optional>
#include <string>

#include "grparse/pdf_form_widgets.h"

namespace grparse::pdf_form {

inline constexpr size_t kMaxPageWidgets = 1'000;
inline constexpr size_t kMaxPageWords = 12'000;
inline constexpr size_t kMaxPageWidgetWords = 2'000'000;
inline constexpr size_t kMaxPageSegments = 16'000;

// Why the page is not read ("1001 widgets x 3 words exceed the page
// limit"), or nothing. Its words are the backend's or the `pieces` of text
// the document itself places on the page (PageItems::pieces), whichever are
// more: the fold reads the document's where the backend sent none.
std::optional<std::string> past_page_limit(const PdfPageWidgets& page, size_t pieces);

}  // namespace grparse::pdf_form
