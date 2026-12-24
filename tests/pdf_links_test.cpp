// Links lent from the pdf inspector to a page read by the layout pipeline:
// the inspector measures in points up from the bottom of the page, the
// pipeline in the render's pixels down from its top, and the two agree on the
// letters of a page but not on its spaces, hyphens and ligatures. A link has
// to end up on the words somebody linked and nowhere else.

#include <chrono>
#include <string>
#include <utility>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "chunking/token_counter.h"
#include "grparse/document_geometry.h"
#include "grparse/pdf_catalog.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using namespace grparse_test;

namespace {

// A letter page in the inspector's points, and the render of it.
constexpr double kPointsWide = 612;
constexpr double kPointsHigh = 792;
constexpr double kPixelsWide = 1700;
constexpr double kPixelsHigh = 2200;

struct Rect {
  double left = 0;
  double top = 0;
  double right = 0;
  double bottom = 0;
};

// The part of the page `text` stands on in `whole`, in code points.
std::pair<int, int> range_of(const std::string& whole, const std::string& text, size_t from = 0) {
  const size_t at = whole.find(text, from);
  require(at != std::string::npos, "the fixture has \"" + text + "\"");
  const int start = static_cast<int>(grparse::chunking::codepoint_length(whole.substr(0, at)));
  return {start, start + static_cast<int>(grparse::chunking::codepoint_length(text))};
}

docv1::Document inspector_page() {
  docv1::Document document = base_document("linked.pdf");
  add_page(&document, 1, kPointsWide, kPointsHigh)->set_unit("pt");
  return document;
}

docv1::Document layout_page() {
  docv1::Document document = base_document("linked.pdf");
  add_page(&document, 1, kPixelsWide, kPixelsHigh)->set_unit("px");
  return document;
}

docv1::TextItemBase* base_at(docv1::Document* document, int index) {
  return grparse::mutable_text_base_of(document->mutable_texts(index));
}

// A paragraph of the inspector's page; `place` is given down from the top.
docv1::TextItemBase* inspector_text(docv1::Document* document, const std::string& text,
                                    Rect place) {
  add_paragraph(document, "#/body", text);
  docv1::TextItemBase* base = base_at(document, document->texts_size() - 1);
  add_prov(base->mutable_prov(), 1, place.left, kPointsHigh - place.top, place.right,
           kPointsHigh - place.bottom, docv1::COORD_ORIGIN_BOTTOMLEFT);
  return base;
}

// A place on the render, given in the inspector's points down from the top.
docv1::ProvenanceItem* add_render_prov(
    google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>* prov, Rect place) {
  constexpr double kScale = kPixelsWide / kPointsWide;
  return add_prov(prov, 1, place.left * kScale, place.top * kScale, place.right * kScale,
                  place.bottom * kScale);
}

// A paragraph of the render.
docv1::TextItemBase* layout_text(docv1::Document* document, const std::string& text, Rect place) {
  add_paragraph(document, "#/body", text);
  docv1::TextItemBase* base = base_at(document, document->texts_size() - 1);
  docv1::ProvenanceItem* prov = add_render_prov(base->mutable_prov(), place);
  prov->mutable_charspan()->set_start(0);
  prov->mutable_charspan()->set_end(
      static_cast<int>(grparse::chunking::codepoint_length(text)));
  return base;
}

docv1::InlineSpan* link_words(docv1::TextItemBase* base, std::pair<int, int> range) {
  docv1::InlineSpan* span = base->add_spans();
  span->mutable_range()->set_start(range.first);
  span->mutable_range()->set_end(range.second);
  return span;
}

// The links of a text or a table cell as "words -> where they lead", in the
// order they stand.
template <typename Home>
std::vector<std::string> links_of(const Home& home) {
  const std::vector<char32_t> points = grparse::chunking::decode_utf8(home.text());
  std::vector<std::string> links;
  for (const docv1::InlineSpan& span : home.spans()) {
    links.push_back(grparse::chunking::encode_utf8(points.data() + span.range().start(),
                                                   points.data() + span.range().end()) +
                    " -> " + (span.has_target() ? span.target().ref() : span.hyperlink()));
  }
  return links;
}

template <typename Home>
void require_links(const Home& home, const std::vector<std::string>& expected,
                   const std::string& what) {
  const std::vector<std::string> links = links_of(home);
  std::string shown;
  for (const std::string& link : links) shown += "\n  " + link;
  require(links == expected, what + ", but \"" + home.text() + "\" has:" + shown);
}

void require_links(const docv1::BaseTextItem& item, const std::vector<std::string>& expected,
                   const std::string& what) {
  require_links(*grparse::text_base_of(item), expected, what);
}

constexpr Rect kNearTop{72, 90, 540, 130};
constexpr Rect kBelow{72, 134, 540, 174};
constexpr Rect kBoth{kNearTop.left, kNearTop.top, kBelow.right, kBelow.bottom};
// As far from the bottom of the page as kNearTop is from its top.
constexpr Rect kNearBottom{72, 662, 540, 702};

const std::string kFirst = "https://example.invalid/1";
const std::string kSecond = "https://example.invalid/2";

// A text of the inspector, with a link on these words of it.
struct Linked {
  std::string text;
  std::string words;
  Rect place = kNearTop;
  std::string leads_to = kFirst;
};

// A text of the render, and the links that belong on it.
struct Read {
  std::string text;
  std::vector<std::string> links;
  Rect place = kNearTop;
};

docv1::Document inspector_with(const std::vector<Linked>& texts) {
  docv1::Document inspector = inspector_page();
  for (const Linked& text : texts) {
    docv1::TextItemBase* base = inspector_text(&inspector, text.text, text.place);
    if (text.words.empty()) continue;
    link_words(base, range_of(text.text, text.words))->set_hyperlink(text.leads_to);
  }
  return inspector;
}

void require_lent(const std::vector<Linked>& inspected, const std::vector<Read>& page,
                  const std::string& what) {
  docv1::Document layout = layout_page();
  for (const Read& read : page) layout_text(&layout, read.text, read.place);
  grparse::lend_pdf_catalog(inspector_with(inspected), &layout);
  for (int item = 0; item < layout.texts_size(); ++item) {
    require_links(layout.texts(item), page[item].links, what);
  }
}

// A paragraph with three links near the top of the page, and one without any
// at the same distance from its bottom.
struct LinkedPage {
  docv1::Document inspector = inspector_page();
  docv1::Document layout = layout_page();

  LinkedPage() {
    const std::string read =
        "As shown in Table 2, the e\xEF\xAC\x80"
        "ect is stronger than the one reported in [12] and [13].";
    docv1::TextItemBase* base = inspector_text(&inspector, read, kNearTop);
    link_words(base, range_of(read, "Table 2"))->mutable_target()->set_ref("#/pages/4");
    link_words(base, range_of(read, "[12]"))->set_hyperlink("https://example.invalid/12");
    link_words(base, range_of(read, "[13]"))->set_hyperlink("https://example.invalid/13");
    inspector_text(&inspector, "Nobody linked a word of this.", kNearBottom);

    layout_text(&layout,
                "As shown in Table  2 , the effect is stronger than the one re-\n"
                "ported in [12] and [13].",
                kNearTop);
    layout_text(&layout, "Nobody linked a word of this.", kNearBottom);
  }
};

const std::vector<std::string> kThreeLinks = {"Table  2 -> #/pages/4",
                                              "[12] -> https://example.invalid/12",
                                              "[13] -> https://example.invalid/13"};

void a_link_goes_on_the_words_it_was_put_on() {
  LinkedPage page;
  grparse::lend_pdf_catalog(page.inspector, &page.layout);
  require_links(page.layout.texts(1), {}, "a text at the mirrored place has no link");
  require_links(page.layout.texts(0), kThreeLinks, "each link is on its own words");
  require(!grparse::text_base_of(page.layout.texts(0))->has_hyperlink(),
          "a paragraph with a linked word is not a link itself");
}

void a_streamed_page_gets_the_same_links() {
  LinkedPage page;
  parsev1::PageData streamed;
  streamed.set_page_number(1);
  *streamed.mutable_page_meta() = page.layout.pages().at(1);
  *streamed.mutable_texts() = page.layout.texts();
  grparse::apply_pdf_catalog_to_page(grparse::catalog_from_inspector_document(page.inspector),
                                     &streamed);
  require_links(streamed.texts(1), {}, "a text at the mirrored place has no link");
  require_links(streamed.texts(0), kThreeLinks, "each link is on its own words");
}

void lending_twice_adds_nothing() {
  LinkedPage page;
  grparse::lend_pdf_catalog(page.inspector, &page.layout);
  grparse::lend_pdf_catalog(page.inspector, &page.layout);
  require_links(page.layout.texts(0), kThreeLinks, "a link stands once on its words");
}

void what_stands_around_the_words_tells_two_of_them_apart() {
  const std::string text = "See [1] for the method. The numbers in [1] are older.";
  docv1::Document inspector = inspector_page();
  docv1::TextItemBase* base = inspector_text(&inspector, text, kNearTop);
  link_words(base, range_of(text, "[1]", text.find("numbers")))
      ->set_hyperlink("https://example.invalid/1");

  docv1::Document layout = layout_page();
  layout_text(&layout, text, kNearTop);
  grparse::lend_pdf_catalog(inspector, &layout);
  require_links(layout.texts(0), {"[1] -> https://example.invalid/1"}, "one link");
  require_equal(grparse::text_base_of(layout.texts(0))->spans(0).range().start(),
                range_of(text, "[1]", text.find("numbers")).first, "it is on the second [1]");
}

void words_the_page_has_twice_are_not_guessed_at() {
  require_lent({{"Download", "Download", kBoth}},
               {{"Download", {}, kNearTop}, {"Download", {}, kBelow}},
               "neither of two equal texts in the place of the link has it");
  require_lent({{"Download", "Download", kBoth}, {"Size: 3 MB", "", kNearBottom}},
               {{"Download", {}, kNearTop},
                {"Save as", {}, kNearTop},
                {"Download", {}, kBelow},
                {"About", {}, kBelow}},
               "the first letter of the text that comes next does not decide");
}

void a_text_of_the_same_words_is_the_likelier_one() {
  require_lent({{"Download", "Download", kBoth}},
               {{"Download now", {}, kNearTop}, {"Download", {"Download -> " + kFirst}, kBelow}},
               "the text that is nothing else has the link");
}

void where_the_words_stand_tells_two_of_them_apart() {
  const std::string link = "Download -> " + kFirst;
  require_lent({{"Download", "Download"}},
               {{"Download", {link}}, {"Download", {}, kNearBottom}},
               "the text in the place of the link has it");
  require_lent({{"Download", "Download"}},
               {{"D0wnload", {}}, {"Download", {}, kNearBottom}},
               "a text elsewhere does not get the link of a misread one");
}

void words_inside_longer_ones_are_not_the_same() {
  require_lent({{"Table 2", "Table 2"}}, {{"Table 23", {}}}, "Table 23 is not Table 2");
  require_lent({{"Table 2", "Table 2"}}, {{"Stable 2", {}}}, "Stable 2 is not Table 2");
  require_lent({{"art", "art"}}, {{"A party", {}}}, "a party is not art");
  require_lent({{"cafe\u0301", "cafe\u0301"}}, {{"cafe\u0301s", {}}}, "an accent ends no word");
}

void words_that_were_misread_get_no_link() {
  require_lent({{"See [7] for the method.", "[7]"}}, {{"See [1] for the method.", {}}},
               "[1] is not [7]");
  require_lent({{"method1 that", "1"}, {"Section 1 thus", "", kBelow}},
               {{"method that", {}}, {"Section 1 thus", {}, kBelow}},
               "a mark that was not read is not on another number");
  // The inspector has no text for what a picture shows.
  require_lent({{"method1 that", "1", kBoth}},
               {{"method that", {}}, {"Section 1 thus", {}, kBelow}},
               "nor on a number the inspector does not have");
  require_lent({{"1 See the notes", "1", kBoth}},
               {{"See the notes", {}}, {"Section 1 thus", {}, kBelow}},
               "where the inspector's text begins says little");
  require_lent({{"Model Alpha: Details", "Details", kNearTop, kFirst},
                {"Model Beta: Details", "Details", kBelow, kSecond}},
               {{"Model Alpha: Detai1s", {}}, {"Model Beta: Details", {"Details -> " + kSecond},
                                               kBelow}},
               "each link is on the words of its own line");
}

// Two texts of the inspector are one text of the render, so where they stand
// does not tell their words apart.
void a_misread_link_does_not_go_on_the_words_of_another() {
  const std::string link = "Download the report -> ";
  require_lent({{"Q1: Download the report", "Download the report", kNearTop, kFirst},
                {"Q2: Download the report", "Download the report", kBelow, kSecond}},
               {{"Q1: Download the report\nQ2: Download the report",
                 {link + kFirst, link + kSecond}, kBoth}},
               "both links are there");
  require_lent({{"Q1: Download the report", "Download the report", kNearTop, kFirst},
                {"Q2: Download the report", "Download the report", kBelow, kSecond}},
               {{"Q1: Download the rep0rt\nQ2: Download the report", {link + kSecond}, kBoth}},
               "the first link is not on the words of the second");
  require_lent({{"Q1: Download the report", "Download the report", kNearTop, kFirst},
                {"Q2: Download the report", "", kBelow}},
               {{"Q1: Download the rep0rt\nQ2: Download the report", {}, kBoth}},
               "nor on words nobody linked");
}

void signs_are_no_letters() {
  const std::string mail = "a@example.invalid";
  const std::string address = "Electronic address: " + mail;
  const std::string link = address + " -> " + kFirst;
  // An asterisk operator, an arrow, and fullwidth brackets.
  for (const std::string& text : {"\u2217" + address, address + "\u2192",
                                  "\uFF08" + address + "\uFF09", "*" + address}) {
    require_lent({{address, address}}, {{text, {link}}}, "the sign does not hide the words");
  }
}

void a_space_lost_beside_the_words_does_not_matter() {
  const std::string text = "As shown in Table 2 the effect is strong.";
  const std::string link = "Table 2 -> " + kFirst;
  require_lent({{text, "Table 2"}}, {{"As shown in Table 2the effect is strong.", {link}}},
               "a space lost after the words");
  require_lent({{text, "Table 2"}}, {{"As shown inTable 2 the effect is strong.", {link}}},
               "a space lost before the words");
  require_lent({{"As shown in Table 2the effect is strong.", "Table 2"}}, {{text, {link}}},
               "a space the inspector lost");
}

void a_letter_misread_beside_a_mark_does_not_matter() {
  const std::string text = "The mode11 is described in the notes.";
  docv1::Document layout = layout_page();
  layout_text(&layout, text, kNearTop);
  grparse::lend_pdf_catalog(
      inspector_with({{"The model1 is described in the notes.", "1"}}), &layout);
  require_links(layout.texts(0), {"1 -> " + kFirst}, "the mark is linked");
  require_equal(grparse::text_base_of(layout.texts(0))->spans(0).range().start(),
                range_of(text, "1 is").first, "and not the letter beside it");
}

void a_text_of_few_letters_is_enough() {
  for (const std::string text : {"42", "7", "Go", "\u4E2D", "\u4E2D\u6587"}) {
    require_lent({{text, text}}, {{text, {text + " -> " + kFirst}}}, "all of the text is linked");
  }
}

void words_are_found_among_their_parts() {
  require_lent({{"abcdefgh", "abcdefgh", kBoth}},
               {{"abcdef", {}}, {"bcdefg", {}}, {"cdefgh", {}, kBelow},
                {"abcdefgh", {"abcdefgh -> " + kFirst}, kBelow}},
               "the words are there once");
}

void words_in_two_texts_are_linked_in_both() {
  require_lent({{"OpenAI", "OpenAI"}},
               {{"Open", {"Open -> " + kFirst}}, {"AI", {"AI -> " + kFirst}}},
               "the render has them in two texts");
  require_lent({{"Open", "Open", kNearTop, kFirst}, {"AI", "AI", kNearTop, kSecond}},
               {{"OpenAI", {"Open -> " + kFirst, "AI -> " + kSecond}}},
               "the inspector has them in two texts");
  require_lent({{"OpenAI", "OpenAI"}}, {{"Open", {}}, {"AI", {}, kNearBottom}},
               "words that go on elsewhere are other words");
}

void case_accents_and_letter_forms_do_not_matter() {
  const std::string composed = "caf\u00E9";
  const std::string decomposed = "cafe\u0301";
  const std::vector<std::pair<std::string, std::string>> readings = {
      {composed, decomposed},          {decomposed, composed},   {"\u00C9tude", "\u00E9tude"},
      {"\uFB01gure 3", "figure 3"},    {"figure 3", "\uFB01gure 3"},
      {"\uFF21\uFF22\uFF23", "ABC"}, {"10\u00B2 m", "102 m"}, {"x \u2265 1", "x >= 1"},
  };
  for (const auto& [inspected, read] : readings) {
    require_lent({{inspected, inspected}}, {{read, {read + " -> " + kFirst}}},
                 "\"" + inspected + "\" is linked");
    require_lent({{"See " + inspected + ".", inspected}},
                 {{"See " + read + ".", {read + " -> " + kFirst}}},
                 "\"" + inspected + "\" is linked inside a text");
  }
}

// A vowel sign is as much of a word as a letter.
void vowel_signs_are_not_accents() {
  const std::string ki = "\u0915\u093F";
  const std::string ku = "\u0915\u0941";
  require_lent({{ki, ki}}, {{ku, {}}}, "two syllables are not the same");
  require_lent({{ki, ki, kBoth}}, {{ku, {}}, {ki, {ki + " -> " + kFirst}, kBelow}},
               "the one that is the same is linked");
}

void a_text_that_is_one_link_is_a_link_itself() {
  docv1::Document inspector = inspector_page();
  docv1::TextItemBase* base = inspector_text(&inspector, "example.invalid/data", kNearTop);
  link_words(base, {0, 20})->set_hyperlink("https://example.invalid/data");
  base->set_hyperlink("https://example.invalid/data");

  docv1::Document layout = layout_page();
  layout_text(&layout, "example.invalid/data", kNearTop);
  grparse::lend_pdf_catalog(inspector, &layout);
  require_links(layout.texts(0), {"example.invalid/data -> https://example.invalid/data"},
                "the words are linked");
  require_equal(grparse::text_base_of(layout.texts(0))->hyperlink(),
                std::string("https://example.invalid/data"), "and so is the text");
}

void signs_outside_the_link_are_no_part_of_it() {
  docv1::Document layout = layout_page();
  layout_text(&layout, "(hello)", kNearTop);
  layout_text(&layout, " (hello)\n", kBelow);
  grparse::lend_pdf_catalog(inspector_with({{"(hello)", "hello", kNearTop, kFirst},
                                            {"(hello)", "(hello)", kBelow, kSecond}}),
                            &layout);
  require_links(layout.texts(0), {"hello -> " + kFirst}, "the word is linked");
  require(!grparse::text_base_of(layout.texts(0))->has_hyperlink(),
          "its brackets are not, so the text is not a link itself");
  require_links(layout.texts(1), {"(hello) -> " + kSecond}, "the brackets are linked");
  require_equal(grparse::text_base_of(layout.texts(1))->hyperlink(), kSecond,
                "white space around a link does not count");
}

// A row of a table of the render, its cells side by side in `place`.
void layout_row(docv1::Document* document, const std::vector<std::string>& cells, Rect place,
                bool with_boxes) {
  docv1::TableItem* table = add_table(document, "#/body");
  add_render_prov(table->mutable_prov(), place);
  docv1::TableData* data = table->mutable_data();
  docv1::TableRow* row = data->add_grid();
  const double width = (place.right - place.left) / static_cast<double>(cells.size());
  for (int column = 0; column < static_cast<int>(cells.size()); ++column) {
    docv1::TableCell* cell = add_cell(data, nullptr, cells[column], false, 0, column);
    if (with_boxes) {
      google::protobuf::RepeatedPtrField<docv1::ProvenanceItem> prov;
      const double left = place.left + column * width;
      add_render_prov(&prov, {left, place.top, left + width, place.bottom});
      *cell->mutable_bbox() = prov[0].bbox();
    }
    *row->add_cells() = *cell;
  }
}

void require_cell_links(const docv1::Document& layout, const std::string& linked,
                        const std::string& link, const std::string& what) {
  const docv1::TableData& data = layout.tables(0).data();
  for (int column = 0; column < data.table_cells_size(); ++column) {
    std::vector<std::string> expected;
    if (data.table_cells(column).text() == linked) expected.push_back(link);
    require_links(data.table_cells(column), expected, what);
    require_links(data.grid(0).cells(column), expected, what + ", in the grid");
  }
}

void a_link_in_a_table_is_on_its_cell() {
  const std::string prose = "Download the corpus before you start";
  const std::string link = "Download -> " + kFirst;
  for (const bool with_boxes : {true, false}) {
    // The inspector has the row and the prose in two texts, then in one.
    for (const std::vector<Linked>& inspected :
         {std::vector<Linked>{{"Corpus Download 3 MB", "Download"}, {prose, "", kBelow}},
          std::vector<Linked>{{"Corpus Download 3 MB " + prose, "Download", kBoth}}}) {
      docv1::Document layout = layout_page();
      layout_text(&layout, prose, kBelow);
      layout_row(&layout, {"Corpus", "Download", "3 MB"}, kNearTop, with_boxes);
      grparse::lend_pdf_catalog(inspector_with(inspected), &layout);
      require_cell_links(layout, "Download", link, "the link is on its cell");
      require_links(layout.texts(0), {}, "it is not in the prose");
    }
  }
}

void equal_words_in_two_cells_are_told_apart_by_their_place() {
  constexpr Rect kRightHalf{(kNearTop.left + kNearTop.right) / 2, kNearTop.top, kNearTop.right,
                            kNearTop.bottom};
  docv1::Document layout = layout_page();
  layout_row(&layout, {"Download", "Download"}, kNearTop, /*with_boxes=*/true);
  grparse::lend_pdf_catalog(inspector_with({{"Download", "Download", kRightHalf}}), &layout);
  require_links(layout.tables(0).data().table_cells(0), {}, "the left cell");
  require_links(layout.tables(0).data().table_cells(1), {"Download -> " + kFirst},
                "the right cell");
}

void a_cell_over_two_columns_is_linked_in_both() {
  docv1::Document layout = layout_page();
  docv1::TableItem* table = add_table(&layout, "#/body");
  add_render_prov(table->mutable_prov(), kNearTop);
  docv1::TableData* data = table->mutable_data();
  docv1::TableRow* row = data->add_grid();
  const docv1::TableCell wide = *add_cell(data, nullptr, "Download", true, 0, 0, 1, 2);
  *row->add_cells() = wide;
  *row->add_cells() = wide;
  *row->add_cells() = *add_cell(data, nullptr, "Size", true, 0, 2);
  grparse::lend_pdf_catalog(inspector_with({{"Download Size", "Download"}}), &layout);
  const std::string link = "Download -> " + kFirst;
  require_links(data->table_cells(0), {link}, "the cell");
  require_links(row->cells(0), {link}, "its first place in the grid");
  require_links(row->cells(1), {link}, "its second place in the grid");
  require_links(row->cells(2), {}, "the cell beside it");
}

void a_link_in_code_is_not_on_the_prose() {
  // The inspector has code and prose in two texts, then in one.
  for (const std::vector<Linked>& inspected :
       {std::vector<Linked>{{"git clone repo", "repo"}, {"The repo is large.", "", kBelow}},
        std::vector<Linked>{{"git clone repo The repo is large.", "repo", kBoth}}}) {
    docv1::Document layout = layout_page();
    add_code(&layout, "#/body", "git clone repo", docv1::CODE_LANGUAGE_LABEL_BASH);
    add_render_prov(layout.mutable_texts(0)->mutable_code()->mutable_prov(), kNearTop);
    layout_text(&layout, "The repo is large.", kBelow);
    grparse::lend_pdf_catalog(inspector_with(inspected), &layout);
    require_links(layout.texts(1), {}, "the prose has no link");
  }
}

void code_tells_equal_words_beside_it_apart() {
  const std::string text = "Download wget one Download wget two Download wget three";
  docv1::Document inspector = inspector_page();
  link_words(inspector_text(&inspector, text, kNearTop),
             range_of(text, "Download", text.find("one")))->set_hyperlink(kFirst);
  docv1::Document layout = layout_page();
  for (const char* command : {"wget one", "wget two", "wget three"}) {
    layout_text(&layout, "Download", kNearTop);
    add_code(&layout, "#/body", command, docv1::CODE_LANGUAGE_LABEL_BASH);
    add_render_prov(
        layout.mutable_texts(layout.texts_size() - 1)->mutable_code()->mutable_prov(), kNearTop);
  }
  grparse::lend_pdf_catalog(inspector, &layout);
  require_links(layout.texts(0), {}, "the text before the first command");
  require_links(layout.texts(2), {"Download -> " + kFirst}, "the text before the second");
  require_links(layout.texts(4), {}, "the text before the third");
}

// Has a link on each word of a text, and says how many of them the render of
// the same text gets. The first `lines_elsewhere` lines of the render's text
// are in another place.
int links_lent(const std::vector<std::string>& words, int lines_elsewhere = 0) {
  std::string text;
  std::vector<std::pair<int, int>> places;
  for (const std::string& word : words) {
    const int start = static_cast<int>(text.size());
    text += word + " ";
    places.emplace_back(start, start + static_cast<int>(word.size()));
  }
  docv1::Document inspector = inspector_page();
  docv1::TextItemBase* base = inspector_text(&inspector, text, kNearTop);
  for (size_t word = 0; word < words.size(); ++word) {
    link_words(base, places[word])->set_hyperlink("https://example.invalid/" +
                                                  std::to_string(word));
  }
  docv1::Document layout = layout_page();
  docv1::TextItemBase* read = layout_text(&layout, text, kNearTop);
  for (int line = 0; line < lines_elsewhere; ++line) {
    add_render_prov(read->mutable_prov(), kNearBottom);
  }
  read->mutable_prov()->SwapElements(0, lines_elsewhere);
  grparse::lend_pdf_catalog(inspector, &layout);
  return read->spans_size();
}

void a_page_of_many_links_gets_them_all() {
  std::vector<std::string> numbers;
  for (int number = 1; number <= 1000; ++number) numbers.push_back(std::to_string(number));
  require_equal(links_lent(numbers), 1000, "every number has its link");
}

// Each of these words could be any other. For each link there is every one of
// them to look at, the letters around it and the lines of its text, which would
// take minutes. The more there is to look at, the fewer links are lent before
// the page is given up.
void a_page_of_one_word_is_given_up() {
  for (const auto& [lines_elsewhere, most] : {std::pair{0, 10}, {20'000, 0}}) {
    const auto started = std::chrono::steady_clock::now();
    const int lent = links_lent(std::vector<std::string>(20'000, "1"), lines_elsewhere);
    require(std::chrono::steady_clock::now() - started < std::chrono::seconds(10),
            "the page is left soon");
    require(lent <= most, std::to_string(lent) + " links were lent before that");
  }
}

// The size of a page that only one reading knows is taken for the other's.
void a_page_without_a_size_is_measured_like_the_other() {
  const std::vector<Linked> inspected = {{"Download", "Download"}};
  for (const bool inspector_knows : {true, false}) {
    docv1::Document inspector = inspector_with(inspected);
    docv1::Document layout = inspector_page();
    docv1::TextItemBase* there = inspector_text(&layout, "Download", kNearTop);
    docv1::TextItemBase* elsewhere = inspector_text(&layout, "Download", kNearBottom);
    (inspector_knows ? layout : inspector).mutable_pages()->at(1).clear_size();
    grparse::lend_pdf_catalog(inspector, &layout);
    require_links(*there, {"Download -> " + kFirst}, "the text in the place of the link");
    require_links(*elsewhere, {}, "the text elsewhere");
  }
}

void a_picture_is_found_by_its_place() {
  docv1::Document inspector = inspector_page();
  docv1::PictureItem* logo = add_picture(&inspector, "#/body", "");
  add_prov(logo->mutable_prov(), 1, kNearTop.left, kPointsHigh - kNearTop.top, kNearTop.right,
           kPointsHigh - kNearTop.bottom, docv1::COORD_ORIGIN_BOTTOMLEFT);
  logo->set_hyperlink("https://example.invalid/home");

  constexpr double kScale = kPixelsWide / kPointsWide;
  docv1::Document layout = layout_page();
  for (const Rect& place : {kNearTop, kNearBottom}) {
    add_prov(add_picture(&layout, "#/body", "")->mutable_prov(), 1, place.left * kScale,
             place.top * kScale, place.right * kScale, place.bottom * kScale);
  }
  grparse::lend_pdf_catalog(inspector, &layout);
  require(!layout.pictures(1).has_hyperlink(), "the picture at the mirrored place has no link");
  require_equal(layout.pictures(0).hyperlink(), std::string("https://example.invalid/home"),
                "the picture at the same place has it");
}

// The box of a picture's first page says nothing about its second.
void a_picture_on_two_pages_is_linked_by_its_place_on_the_page_of_the_link() {
  docv1::Document inspector = inspector_page();
  add_page(&inspector, 2, kPointsWide, kPointsHigh)->set_unit("pt");
  docv1::PictureItem* logo = add_picture(&inspector, "#/body", "");
  add_prov(logo->mutable_prov(), 2, kNearTop.left, kPointsHigh - kNearTop.top, kNearTop.right,
           kPointsHigh - kNearTop.bottom, docv1::COORD_ORIGIN_BOTTOMLEFT);
  logo->set_hyperlink("https://example.invalid/home");

  constexpr double kScale = kPixelsWide / kPointsWide;
  docv1::Document layout = layout_page();
  add_page(&layout, 2, kPixelsWide, kPixelsHigh)->set_unit("px");
  for (const auto& [first, second] : {std::pair{kNearBottom, kNearTop}, {kNearTop, kNearBottom}}) {
    docv1::PictureItem* picture = add_picture(&layout, "#/body", "");
    int page_no = 0;
    for (const Rect& place : {first, second}) {
      add_prov(picture->mutable_prov(), ++page_no, place.left * kScale, place.top * kScale,
               place.right * kScale, place.bottom * kScale);
    }
  }
  grparse::lend_pdf_catalog(inspector, &layout);
  require_equal(layout.pictures(0).hyperlink(), std::string("https://example.invalid/home"),
                "the picture whose place on page 2 is the link's has it");
  require(!layout.pictures(1).has_hyperlink(), "its place on page 1 gives no picture the link");
}

}  // namespace

int main() {
  return run_test_main("pdf links", "links stand on the words they were put on",
                       {a_link_goes_on_the_words_it_was_put_on, a_streamed_page_gets_the_same_links,
                        lending_twice_adds_nothing,
                        what_stands_around_the_words_tells_two_of_them_apart,
                        words_the_page_has_twice_are_not_guessed_at,
                        a_text_of_the_same_words_is_the_likelier_one,
                        where_the_words_stand_tells_two_of_them_apart,
                        words_inside_longer_ones_are_not_the_same,
                        words_that_were_misread_get_no_link,
                        a_misread_link_does_not_go_on_the_words_of_another,
                        signs_are_no_letters, a_space_lost_beside_the_words_does_not_matter,
                        a_letter_misread_beside_a_mark_does_not_matter,
                        a_text_of_few_letters_is_enough, words_are_found_among_their_parts,
                        words_in_two_texts_are_linked_in_both,
                        case_accents_and_letter_forms_do_not_matter, vowel_signs_are_not_accents,
                        a_text_that_is_one_link_is_a_link_itself,
                        signs_outside_the_link_are_no_part_of_it, a_link_in_a_table_is_on_its_cell,
                        equal_words_in_two_cells_are_told_apart_by_their_place,
                        a_cell_over_two_columns_is_linked_in_both,
                        a_link_in_code_is_not_on_the_prose, code_tells_equal_words_beside_it_apart,
                        a_page_of_many_links_gets_them_all, a_page_of_one_word_is_given_up,
                        a_page_without_a_size_is_measured_like_the_other,
                        a_picture_is_found_by_its_place,
                        a_picture_on_two_pages_is_linked_by_its_place_on_the_page_of_the_link});
}
