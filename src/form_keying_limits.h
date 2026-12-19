#pragma once

// How much of a document the geometric fold reads (pdf_form_geometric.h).
//
// Reading a page pairs its widgets with its words (the words printed inside
// a widget, the values a widget paints) and its painted rules with one
// another, and the keying compares its values with one another; the
// keying's own limits (on texts, value and text pairs, candidates, the
// candidate search and the solver's time) apply only after that. And each
// page read looks through the whole document for what is on that page. So
// the fold measures first, in one pass over the document, and a page, or a
// whole document, past these bounds is not read: its widgets become fields
// without keys. The bounds lie about seven times past the largest page of
// the 13 recorded forms (132 widgets, 1,721 words, 160,000 widget and word
// pairs, 1,868 painted segments), so a hostile page or document costs no
// more than one at the bounds.

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/pdf_form_widgets.h"

namespace grparse::pdf_form {

inline constexpr size_t kMaxPageWidgets = 1'000;
inline constexpr size_t kMaxPageWords = 12'000;
inline constexpr size_t kMaxPageWidgetWords = 2'000'000;
inline constexpr size_t kMaxPageSegments = 16'000;
// Pages read times the items each read looks through (the document's
// texts, tables, pictures and body children, and the field items the fold
// adds): about one second.
inline constexpr size_t kMaxDocumentWork = 2'000'000;

// What the fold counts of a document before it reads any page.
struct DocumentSize {
  // Texts, tables, pictures, body children, and widgets (each becomes at
  // least one item).
  size_t items = 0;
  // The pieces of text the document itself places on each page (one per
  // provenance entry): the words the fold reads where the backend sent
  // none.
  std::map<int, size_t> words;
};

DocumentSize measure(const ai::pipestream::document::v1::Document& document,
                     const std::vector<const PdfPageWidgets*>& pages);

// Why the page is not read ("1001 widgets x 3 words exceed the page
// limit"), or nothing. Its words are the backend's or the document's,
// whichever are more.
std::optional<std::string> past_page_limit(const PdfPageWidgets& page, const DocumentSize& size);

// Why the document is not read, or nothing.
std::optional<std::string> past_document_limit(const std::vector<const PdfPageWidgets*>& pages,
                                               const DocumentSize& size);

// Every widget of `pages` (ordered by page) a field without a key, one field
// region per page after the page's last body child, in one pass over the
// body.
void fold_unread_pages(const std::vector<const PdfPageWidgets*>& pages, const std::string& engine,
                       ai::pipestream::document::v1::Document* document);

}  // namespace grparse::pdf_form
