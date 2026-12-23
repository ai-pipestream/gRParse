#pragma once

#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/pdf_catalog.h"

namespace grparse {

// The links a pdf inspector's Document, or one page of it, states: those of
// its text items by the words they are on, those of its pictures by their
// boxes.
std::vector<PdfHyperlinkRegion> inspector_links(
    const ai::pipestream::document::v1::Document& inspector);

// What one page of a Document holds that a link can go on, and the size its
// boxes are measured against.
struct LinkablePage {
  std::vector<ai::pipestream::document::v1::TextItemBase*> texts;
  std::vector<ai::pipestream::document::v1::PictureItem*> pictures;
  ai::pipestream::document::v1::Size size;
};

// Puts the links `catalog` has for page `page_no` on that page's items. A
// link that names its words goes on the same words, when the page has them in
// one place only; any other goes on each line and picture whose middle its box
// covers.
void put_links(const PdfCatalog& catalog, int page_no, const LinkablePage& page);

}  // namespace grparse
