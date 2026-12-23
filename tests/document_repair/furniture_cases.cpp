// Running headers, footers and page numbers.

#include "cases.h"
#include "common.h"

#include <string>
#include <vector>

#include "grparse/document_repair.h"
#include "support/check.h"

namespace document_repair_test {

namespace {

bool contains(const std::vector<std::string>& refs, const std::string& ref) {
  for (const auto& have : refs) {
    if (have == ref) return true;
  }
  return false;
}

}  // namespace

void verify_running_header_demoted() {
  docv1::Document document = report_with_running_header();
  std::vector<std::string> patterns;
  const int demoted = grparse::demote_running_furniture(&document, {}, &patterns);
  require(demoted == 4, "the header on four of five pages is demoted");
  require(patterns == std::vector<std::string>{"acme quarterly report"},
          "the report names the normalized header");
  const std::vector<std::string> furniture = refs_of(document.furniture());
  require(furniture == std::vector<std::string>{"#/texts/0", "#/texts/2", "#/texts/4", "#/texts/6"},
          "the furniture tree holds the headers in page order");
  for (const auto& ref : furniture) {
    const auto& base = base_at(document, ref);
    require(base.label() == docv1::DOC_ITEM_LABEL_PAGE_HEADER, "a top-band item becomes a header");
    require(base.content_layer() == docv1::CONTENT_LAYER_FURNITURE, "demoted items carry the furniture layer");
    require(base.parent().ref() == "#/furniture", "demoted items re-parent to the furniture group");
  }
  require(document.body().children_size() == 5, "the body keeps the five paragraphs");
  require(document.texts_size() == 9, "demotion retires nothing from the arena");
  require(!contains(refs_of(document.body()), "#/texts/0"), "the body no longer lists a header");
  require_tree_resolves(document);
}

void verify_page_numbers_demoted() {
  docv1::Document document = base_document();
  add_pages(&document, 3);
  add_prose(&document, "1", 1, 970.0, 990.0);
  add_prose(&document, "- 2 -", 2, 970.0, 990.0);
  add_prose(&document, "Page 3 of 3", 3, 970.0, 990.0);
  add_prose(&document, "iv", 2, 10.0, 30.0);
  add_prose(&document, "Chapter 3 begins here.", 2, 400.0, 420.0);
  std::vector<std::string> patterns;
  const int demoted = grparse::demote_running_furniture(&document, {}, &patterns);
  require(demoted == 4, "each standalone page number is demoted although none recurs");
  require(patterns == std::vector<std::string>{"<page number>"},
          "page numbers report as one pattern");
  for (const auto& ref : {"#/texts/0", "#/texts/1", "#/texts/2"}) {
    require(base_at(document, ref).label() == docv1::DOC_ITEM_LABEL_PAGE_FOOTER,
            "a bottom-band page number becomes a footer");
  }
  require(base_at(document, "#/texts/3").label() == docv1::DOC_ITEM_LABEL_PAGE_HEADER,
          "a top-band roman numeral becomes a header");
  require(refs_of(document.body()) == std::vector<std::string>{"#/texts/4"},
          "the paragraph mentioning a number outside the bands stays in the body");
  require(refs_of(document.furniture()) ==
              std::vector<std::string>{"#/texts/0", "#/texts/1", "#/texts/3", "#/texts/2"},
          "furniture lands in page order, body order within a page");
}

void verify_section_header_in_band_not_demoted() {
  docv1::Document document = base_document();
  add_pages(&document, 4);
  for (int page = 1; page <= 4; ++page) {
    add_section_header(&document, "Introduction", page, 20.0, 40.0);
    add_prose(&document, "Notes", page, 500.0, 520.0);
    add_prose(&document, "Body " + std::to_string(page) + ".", page, 300.0, 320.0);
  }
  const docv1::Document before = document;
  const grparse::RepairReport report = grparse::repair_document(&document);
  require(report.furniture_demoted == 0,
          "neither a repeated section header in the band nor repeated mid-page prose is demoted");
  require(same(before, document), "nothing else changed");
}

// A paragraph whose first line sits in the top band but which runs down
// the page is body text on every page, however alike the pages read.
void verify_page_spanning_paragraph_not_demoted() {
  docv1::Document document = base_document();
  add_pages(&document, 3);
  for (int page = 1; page <= 3; ++page) {
    const std::string ref = add_prose(&document, "the mixed document, page " + std::to_string(page) +
                                                     " lorem ipsum dolor sit amet",
                                      page, 40.0, 60.0);
    auto* base = document.mutable_texts(std::stoi(ref.substr(8)))->mutable_text()->mutable_base();
    for (int line = 1; line < 40; ++line) place(base, page, 40.0 + 22.0 * line, 60.0 + 22.0 * line);
  }
  require(grparse::demote_running_furniture(&document, {}, nullptr) == 0,
          "a paragraph spanning the page is never furniture");

  // The same paragraph set entirely inside the band, on every page, with
  // only its page number varying: too many words to be a running header.
  docv1::Document banded = base_document();
  add_pages(&banded, 3);
  std::string words;
  for (int word = 0; word < 40; ++word) words += " lorem";
  for (int page = 1; page <= 3; ++page) {
    add_prose(&banded, "the mixed document, page " + std::to_string(page) + words, page, 40.0, 100.0);
  }
  require(grparse::demote_running_furniture(&banded, {}, nullptr) == 0,
          "a forty-word item in the band is a paragraph, not furniture");
  grparse::RepairOptions generous;
  generous.maximum_furniture_words = 100;
  require(grparse::demote_running_furniture(&banded, generous, nullptr) == 3,
          "the word cap is what protects it");
}

// Separate line items stacked from the band down into the body form one
// block; none of them is a running header even when every page repeats
// them, while a header standing apart above them still is.
void verify_top_text_block_not_demoted() {
  docv1::Document document = base_document();
  add_pages(&document, 3);
  for (int page = 1; page <= 3; ++page) {
    add_prose(&document, "Running header", page, 10.0, 22.0);
    for (int line = 0; line < 12; ++line) {
      add_prose(&document, "lorem ipsum dolor sit amet line " + std::to_string(line), page,
                60.0 + 14.0 * line, 72.0 + 14.0 * line);
    }
  }
  std::vector<std::string> patterns;
  require(grparse::demote_running_furniture(&document, {}, &patterns) == 3,
          "only the header apart from the block is demoted");
  require(patterns == std::vector<std::string>{"running header"}, "the block's lines report nothing");
}

void verify_single_page_untouched() {
  docv1::Document document = base_document();
  add_pages(&document, 1);
  add_prose(&document, "Page 1", 1, 970.0, 990.0);
  add_prose(&document, "Only page.", 1, 300.0, 320.0);
  const docv1::Document before = document;
  const grparse::RepairReport report = grparse::repair_document(&document);
  require(!report.changed_anything(), "a single-page document has no running furniture");
  require(same(before, document), "a single-page document is left as it was");
}

void verify_normalization_and_page_number_shapes() {
  require(grparse::normalize_running_text("  Page  12 \n of 40 ") == "page # of #",
          "normalization folds case, collapses whitespace, and replaces digit runs");
  require(grparse::normalize_running_text("Page 3") == grparse::normalize_running_text("PAGE 14"),
          "page numbers on different pages normalize alike");
  for (const auto* text : {"3", "- 3 -", "Page 3 of 12", "iv", "p. 7", "3 / 12", "[3]", "7.",
                           "31", "11", "- 11 -", "Page 11 of 11"}) {
    require(grparse::is_page_number(text, 11), std::string("page number: ") + text);
  }
  for (const auto* text : {"Chapter 3", "3 apples", "", "Introduction", "Table 3: results",
                           "2023.", "2023", "45", "0", "mmm", "3, 4", "7.."}) {
    require(!grparse::is_page_number(text, 11), std::string("not a page number: ") + text);
  }
  require(grparse::is_page_number("1850", 1900), "a year is a page when the document is that long");
}

void verify_reference_years_are_not_page_numbers() {
  docv1::Document document = base_document();
  add_pages(&document, 11);
  add_prose(&document, "Zhengfu He, Tianxiang Sun, Qiong Tang, Kuanning Wang, Xuan-Jing", 11,
            940.0, 960.0);
  const std::string year = add_prose(&document, "2023.", 11, 962.0, 982.0);
  const std::string plain = add_prose(&document, "11", 3, 970.0, 990.0);
  const std::string dashed = add_prose(&document, "- 11 -", 5, 970.0, 990.0);
  const std::string of = add_prose(&document, "Page 11 of 11", 7, 970.0, 990.0);
  require(grparse::demote_running_furniture(&document, {}, nullptr) == 3,
          "the three page numbers are demoted and the reference year is not");
  require(base_at(document, year).label() == docv1::DOC_ITEM_LABEL_TEXT,
          "a wrapped reference line ending in a year stays prose");
  for (const auto& ref : {plain, dashed, of}) {
    require(base_at(document, ref).label() == docv1::DOC_ITEM_LABEL_PAGE_FOOTER,
            "a plausible page number in the bottom band is a footer");
  }
}

}  // namespace document_repair_test

