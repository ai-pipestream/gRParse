#pragma once

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "grparse/pdf_catalog.h"

namespace grparse {

// Adds the links of a pdf inspector's Document, or of one page of it, to a
// catalog that has its pages: those of its text items by the words they are
// on, those of its pictures by their boxes.
void read_links(const ai::pipestream::document::v1::Document& inspector, PdfCatalog* catalog);

// Puts the links of `catalog` on a document, or on a page of one that goes
// out by itself, as apply_pdf_catalog says.
void put_links(const PdfCatalog& catalog, ai::pipestream::document::v1::Document* document);
void put_links(const PdfCatalog& catalog, ai::pipestream::parse::v1::PageData* page);

}  // namespace grparse
