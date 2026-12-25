#pragma once

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "grparse/pdf_catalog.h"

namespace grparse {

// Whether a link leads anywhere and has a rectangle that words can be in.
bool can_be_put(const PdfHyperlinkRegion& link);

// Puts the links of `catalog` on a document, or on a page of one that goes
// out by itself, as apply_pdf_catalog says.
void put_links(const PdfCatalog& catalog, ai::pipestream::document::v1::Document* document);
void put_links(const PdfCatalog& catalog, ai::pipestream::parse::v1::PageData* page);

}  // namespace grparse
