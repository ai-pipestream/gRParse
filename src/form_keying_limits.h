#pragma once

// Which pages the geometric fold reads (pdf_form_geometric.h).
//
// Reading a page looks its widgets up among its words and blocks, and its
// painted rules up among one another, through indexes (form_box_grid.h,
// form_keying/printed_cells.h): a page costs about what it holds. The
// keying's own limits (on texts, value and text pairs, candidates, the
// candidate search and the solver's time, form_keying/assign.h) apply
// after that, as they do in the reference. These bounds are a deployment's
// guard against a page that is far past anything a form holds: a page past
// one is not read, its widgets become fields without keys, and a warning
// names the page and the counts.
//
// Each bound is a setting (the variable beside it, a positive integer up to
// the setting's index bound; read per document, and at startup so that a
// malformed or out-of-range value stops the server). The defaults lie far
// past every page of the eval corpora and the battery (96,661 PDFs, 375,152
// pages, 2,953 of them with fields; largest form page: 259 widgets, 1,641
// words, 156,978 widget and word pairs, 39,546 painted segments; largest
// page of any kind: 14,586 words, 1,157,348 painted segments).
//
// A document has no bound of its own: each page is read from its own items
// alone (form_page_items.h, form_page_body.h), so a document costs what its
// pages hold.

#include <cstddef>
#include <limits>
#include <optional>
#include <string>

#include "grparse/pdf_form_widgets.h"

namespace grparse::pdf_form {

// Upper bounds on the index-backed page limits so every BoxGrid and
// PrintedCells::Lanes position fits in int.
inline constexpr size_t kMaxPageWidgetsLimit =
    static_cast<size_t>(std::numeric_limits<int>::max());
inline constexpr size_t kMaxPageWordsLimit =
    static_cast<size_t>(std::numeric_limits<int>::max());
// Each segment adds at most one line box and each painted shape at most one
// thin box (form_keying_page.cpp), so 2 * segments bounds the rule count.
inline constexpr size_t kMaxPageSegmentsLimit =
    static_cast<size_t>(std::numeric_limits<int>::max() / 2);

struct PageLimits {
  // GRPARSE_FORM_KEYING_MAX_PAGE_WIDGETS (at most kMaxPageWidgetsLimit, INT_MAX).
  size_t widgets = 10'000;
  // GRPARSE_FORM_KEYING_MAX_PAGE_WORDS (at most kMaxPageWordsLimit, INT_MAX).
  size_t words = 100'000;
  // GRPARSE_FORM_KEYING_MAX_PAGE_PAIRS: widgets x words. Placing the fields
  // among the page's blocks compares the two (form_keying/reading_slots.h).
  // Product rather than an index, so no index upper bound applies.
  size_t pairs = 100'000'000;
  // GRPARSE_FORM_KEYING_MAX_PAGE_SEGMENTS: painted path segments (at most
  // kMaxPageSegmentsLimit, INT_MAX / 2).
  size_t segments = 2'000'000;
};

// The limits as set; std::invalid_argument names a variable that is not a
// positive integer or that exceeds its index upper bound.
PageLimits page_limits();

// Why the page is not read ("1001 widgets x 3 words exceed the page
// limit"), or nothing. Its words are the backend's or the `pieces` of text
// the document itself places on the page (PageItems::pieces), whichever are
// more: the fold reads the document's where the backend sent none.
std::optional<std::string> past_page_limit(const PdfPageWidgets& page, size_t pieces,
                                           const PageLimits& limits);

}  // namespace grparse::pdf_form
