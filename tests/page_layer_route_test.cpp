#include <optional>
#include <string>
#include <vector>

#include "grparse/page_layer_route.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using OcrTuning = grparse::PageScheduler::OcrTuning;

// Page 1 is a scan, page 2 a broken font, page 3 good text with a bad glyph.
OcrTuning routed() {
  grparse::PdfRouteDecision route;
  route.ocr_pages = {1, 2, 3};
  route.distrusted_layers = {2, 3};
  route.layers_to_check = {3};
  OcrTuning tuning;
  grparse::apply_route_pages(route, &tuning);
  return tuning;
}

std::optional<grparse::OcrPage> layer(bool counted, bool unreadable) {
  grparse::OcrPage page;
  page.lines.push_back(grparse::OcrLine{"a line", {{0, 0}, {9, 0}, {9, 9}, {0, 9}}, std::nullopt});
  page.characters_counted = counted;
  page.text_layer_unreadable = unreadable;
  return page;
}

void verify_a_readable_layer_is_kept() {
  const OcrTuning tuning = routed();
  auto page = layer(true, false);
  require(grparse::reads_text_layer(tuning, 3), "a layer to check is read");
  require(!grparse::settle_named_page(tuning, 3, &page) && page.has_value(),
          "text for nearly every character: the layer stays and the page is not recognized");
}

void verify_a_layer_that_fails_the_check_is_dropped() {
  const OcrTuning tuning = routed();
  auto many_lost = layer(true, true);
  require(grparse::settle_named_page(tuning, 3, &many_lost) && !many_lost.has_value(),
          "too many characters without text");
  auto uncounted = layer(false, false);
  require(grparse::settle_named_page(tuning, 3, &uncounted) && !uncounted.has_value(),
          "a backend that counts nothing cannot vouch for the layer");
  std::optional<grparse::OcrPage> none;
  require(grparse::settle_named_page(tuning, 3, &none), "no layer, so the verdict holds");
}

void verify_a_broken_font_is_never_read() {
  const OcrTuning tuning = routed();
  require(!grparse::reads_text_layer(tuning, 2), "its words are wrong, not missing");
  std::optional<grparse::OcrPage> none;
  require(grparse::settle_named_page(tuning, 2, &none), "the page is recognized");
}

void verify_other_pages_are_as_before() {
  OcrTuning tuning = routed();
  auto scan = layer(true, false);
  require(grparse::reads_text_layer(tuning, 1) && grparse::settle_named_page(tuning, 1, &scan) && scan.has_value(),
          "a named scan is recognized and its layer still merges");
  auto text = layer(true, false);
  require(grparse::reads_text_layer(tuning, 4) && !grparse::settle_named_page(tuning, 4, &text),
          "an unnamed page is not recognized");
  tuning.mode = OcrTuning::Mode::kOff;
  require(grparse::reads_text_layer(tuning, 2) && !grparse::settle_named_page(tuning, 2, &text) && text.has_value(),
          "recognition off reads every layer");
  tuning.mode = OcrTuning::Mode::kForce;
  require(!grparse::reads_text_layer(tuning, 4), "forced recognition reads none");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("page-layer-route-test", {
      verify_a_readable_layer_is_kept,
      verify_a_layer_that_fails_the_check_is_dropped,
      verify_a_broken_font_is_never_read,
      verify_other_pages_are_as_before,
  });
}
