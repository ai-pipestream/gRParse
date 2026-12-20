#pragma once

#include <optional>

#include "grparse/document_collectors.h"
#include "grparse/ocr_types.h"
#include "grparse/page_scheduler.h"

namespace grparse {

// Hands a route's page sets to the tuning of the CV run.
void apply_route_pages(const PdfRouteDecision& route, PageScheduler::OcrTuning* tuning);

// What the pdf inspector's verdicts mean for one page of a routed document
// (PageScheduler::OcrTuning). Every answer is for kSelective mode with a
// routed page set; in any other case no page is named and none is distrusted.

// Whether the page's text layer is worth reading at all: not when the
// inspector says its characters are the wrong ones.
bool reads_text_layer(const PageScheduler::OcrTuning& tuning, int page_number);

// Settles a page whose text layer the inspector distrusts, after the layer
// was read. A layer whose backend counted its characters and has text for
// enough of them (OcrPage::text_layer_unreadable) is kept; the rest are read
// from the pixels one by one (unmapped_characters.h). Any other distrusted
// layer is dropped, so recognition replaces it. Returns whether the
// inspector's verdict sends the page to recognition.
bool settle_named_page(const PageScheduler::OcrTuning& tuning, int page_number,
                       std::optional<OcrPage>* digital);

}  // namespace grparse
