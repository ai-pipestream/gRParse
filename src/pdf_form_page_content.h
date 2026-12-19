#pragma once

// The second question a geometric keying asks the backend that sent a PDF's
// widgets: what is printed on the pages that have them.

#include <chrono>
#include <string>
#include <vector>

#include "grparse/collector_cancel.h"
#include "grparse/pdf_form_widgets.h"
#include "grparse/warning.h"

namespace grparse {

// Parse calls to `target` for PDF_FAMILY_TEXT_CELLS and
// PDF_FAMILY_VECTOR_SHAPES, one per run of consecutive pages of `pages`, so
// the pages between two runs are not read, each with the handshake of the
// widget call (`sha256` empty sends the bytes up front). All calls share
// one deadline.
// Fills text_cells, shapes, text_cells_read and shapes_read of each page; a
// family the backend does not read for this document, a load failure or a
// broken call leaves the page's flag false and the reason in content_gap.
// What the answer's trailer says about itself (content the engine skipped,
// a count that does not match) appends to `warnings`, attributed to
// `engine`. Never throws.
void fetch_pdf_form_page_content(const std::string& bytes, const std::string& target,
                                 std::chrono::system_clock::time_point deadline,
                                 const std::string& sha256, const CollectorCancelled& cancelled,
                                 const std::string& engine, std::vector<PdfPageWidgets>* pages,
                                 std::vector<Warning>* warnings);

}  // namespace grparse
