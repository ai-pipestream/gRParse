#include "grparse/page_layer_route.h"

namespace grparse {

namespace {

using OcrTuning = PageScheduler::OcrTuning;

bool distrusted(const OcrTuning& tuning, int page_number) {
  return tuning.mode == OcrTuning::Mode::kSelective && tuning.distrusted_layers.contains(page_number);
}

}  // namespace

void apply_route_pages(const PdfRouteDecision& route, PageScheduler::OcrTuning* tuning) {
  tuning->ocr_pages.insert(route.ocr_pages.begin(), route.ocr_pages.end());
  tuning->distrusted_layers.insert(route.distrusted_layers.begin(), route.distrusted_layers.end());
  tuning->layers_to_check.insert(route.layers_to_check.begin(), route.layers_to_check.end());
}

bool reads_text_layer(const OcrTuning& tuning, int page_number) {
  if (tuning.mode == OcrTuning::Mode::kForce) return false;
  return !distrusted(tuning, page_number) || tuning.layers_to_check.contains(page_number);
}

bool settle_named_page(const OcrTuning& tuning, int page_number, std::optional<OcrPage>* digital) {
  if (tuning.mode != OcrTuning::Mode::kSelective) return false;
  if (!distrusted(tuning, page_number)) return tuning.ocr_pages.contains(page_number);
  const bool layer_holds = digital->has_value() && (*digital)->characters_counted &&
                           !(*digital)->text_layer_unreadable && !(*digital)->lines.empty();
  if (!layer_holds) digital->reset();
  return !layer_holds;
}

}  // namespace grparse
