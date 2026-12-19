#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "grparse/ocr_lone_glyph.h"
#include "grparse/reading_order.h"
#include "support/check.h"

namespace {

using grparse_test::require;

grparse::OcrLine line_at(std::string text, int left, int top, int width, int height) {
  return grparse::OcrLine{std::move(text),
                          {{left, top}, {left + width, top}, {left + width, top + height}, {left, top + height}},
                          std::nullopt};
}

std::vector<std::string> texts_of(const std::vector<grparse::OcrLine>& lines) {
  std::vector<std::string> out;
  for (const auto& line : lines) out.push_back(line.text);
  return out;
}

// The York council logo (napierone pdf 0016, 0022): the crest comes back
// as "無", one glyph as tall as the logo. Without it the logo's three lines
// read top to bottom; with it they were one row read by left edge.
void verify_york_crest_is_dropped_and_the_logo_reads_down() {
  std::vector<grparse::OcrLine> lines = {
      line_at("\u7121", 2045, 1499, 68, 81), line_at("YORK", 2093, 1511, 127, 54),
      line_at("COUNCIL", 2122, 1552, 72, 21), line_at("CITY OF", 2125, 1505, 68, 18)};
  require(grparse::drop_lone_cjk_marks(&lines, {}) == 1, "the crest glyph is the one line removed");
  require(texts_of(lines) == std::vector<std::string>{"YORK", "COUNCIL", "CITY OF"},
          "the logo's words stay");
  grparse::OcrPage page{2339, 1654, lines};
  page.regions = {{"picture", 0.9F, 2051, 1499, 2211, 1572}};
  std::vector<std::string> ordered;
  for (const size_t index : grparse::reading_order(page)) ordered.push_back(page.lines[index].text);
  require(ordered == std::vector<std::string>{"CITY OF", "YORK", "COUNCIL"},
          "the logo reads top to bottom once the crest is gone");
}

void verify_cjk_pages_keep_every_line() {
  std::vector<grparse::OcrLine> lines = {line_at("\u53e3", 0, 0, 20, 20), line_at("\u4e2d\u6587", 0, 40, 40, 20),
                                         line_at("Latin words", 0, 80, 200, 20)};
  require(grparse::drop_lone_cjk_marks(&lines, {}) == 0 && lines.size() == 3,
          "a page with a CJK run keeps its single glyphs too");

  std::vector<grparse::OcrLine> only_glyphs = {line_at("\u53e3", 0, 0, 20, 20), line_at("12", 0, 40, 20, 20)};
  require(grparse::drop_lone_cjk_marks(&only_glyphs, {}) == 0, "a page without Latin text keeps its glyph");
}

void verify_marks_on_latin_pages_go_and_text_stays() {
  std::vector<grparse::OcrLine> lines = {
      line_at("\u53e3", 0, 0, 20, 20),       line_at("Option one", 30, 0, 200, 20),
      line_at(" \u767d ", 0, 40, 20, 20),    line_at("\u53e3 Option two", 0, 80, 220, 20),
      line_at("caf\u00e9", 0, 120, 80, 20)};
  lines.push_back(line_at("\u65e5", 0, 160, 20, 20));
  lines.back().origin = grparse::TextOrigin::kDigitalPdf;
  require(grparse::drop_lone_cjk_marks(&lines, {}) == 2, "two lone OCR glyphs are removed");
  require(texts_of(lines) == std::vector<std::string>{"Option one", "\u53e3 Option two", "caf\u00e9", "\u65e5"},
          "a glyph beside words, accented Latin and digital text stay");
}

// napierone pdf 0088: a ticked box read as one ideograph is the whole text
// of its check box region; beside a label the glyph is only noise.
void verify_a_check_box_keeps_its_only_mark() {
  std::vector<grparse::OcrLine> lines = {line_at("\u5188", 10, 10, 20, 20), line_at("\u56e2", 10, 60, 20, 20),
                                         line_at("Producing", 40, 60, 120, 20), line_at("Yes", 200, 10, 40, 20)};
  const std::vector<grparse::LayoutRegion> regions = {{"checkbox_selected", 0.9F, 5, 5, 35, 35},
                                                      {"checkbox_selected", 0.9F, 5, 55, 170, 85}};
  require(grparse::drop_lone_cjk_marks(&lines, regions) == 1, "only the glyph beside a label goes");
  require(texts_of(lines) == std::vector<std::string>{"\u5188", "Producing", "Yes"},
          "the box with no other text keeps its line");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("ocr-lone-glyph-test", {
      verify_york_crest_is_dropped_and_the_logo_reads_down,
      verify_cjk_pages_keep_every_line,
      verify_marks_on_latin_pages_go_and_text_stays,
      verify_a_check_box_keeps_its_only_mark,
  });
}
