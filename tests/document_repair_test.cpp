// Proves the post-merge repair pass on hand-built Documents: running
// headers and page numbers demoted to furniture while section headers and
// single-page documents are left alone, line-break hyphenation rejoined
// with known compounds kept and soft hyphens dropped, paragraphs a page
// break split merged with provenance appended and every reference
// renumbered, the cases that must not merge, and idempotence of the whole
// pass.

#include <cstdio>
#include <functional>
#include <print>
#include <stdexcept>
#include <string>
#include <vector>

#include <google/protobuf/util/message_differencer.h>

#include "grparse/document_assembly.h"
#include "grparse/document_repair.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;

namespace {

using grparse_test::require;

docv1::Document base_document() {
  docv1::Document document;
  document.set_name("repair.pdf");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  document.mutable_furniture()->set_self_ref("#/furniture");
  document.mutable_furniture()->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
  return document;
}

void add_pages(docv1::Document* document, int count, double height = 1000.0,
               double width = 800.0) {
  for (int page = 1; page <= count; ++page) {
    auto& item = (*document->mutable_pages())[page];
    item.set_page_no(page);
    item.mutable_size()->set_width(width);
    item.mutable_size()->set_height(height);
  }
}

// A body-level TextItem whose box is given edge by edge in the stated
// coordinate origin, the way a collector's provenance arrives.
std::string add_prose_box(docv1::Document* document, const std::string& text, int page,
                          double l, double t, double r, double b, docv1::CoordOrigin origin) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* base = document->add_texts()->mutable_text()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(text);
  auto* prov = base->add_prov();
  prov->set_page_no(page);
  auto* box = prov->mutable_bbox();
  box->set_l(l);
  box->set_t(t);
  box->set_r(r);
  box->set_b(b);
  box->set_coord_origin(origin);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

void place(docv1::TextItemBase* base, int page, double top, double bottom) {
  auto* prov = base->add_prov();
  prov->set_page_no(page);
  auto* box = prov->mutable_bbox();
  box->set_l(60.0);
  box->set_t(top);
  box->set_r(740.0);
  box->set_b(bottom);
  box->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
}

// A body-level TextItem with the given label, placed on a page.
std::string add_prose(docv1::Document* document, const std::string& text, int page, double top,
                      double bottom, docv1::DocItemLabel label = docv1::DOC_ITEM_LABEL_TEXT) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* base = document->add_texts()->mutable_text()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(label);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(text);
  place(base, page, top, bottom);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

std::string add_section_header(docv1::Document* document, const std::string& text, int page,
                               double top, double bottom) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* item = document->add_texts()->mutable_section_header();
  item->set_level(1);
  auto* base = item->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_SECTION_HEADER);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(text);
  place(base, page, top, bottom);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

std::string add_list_item(docv1::Document* document, const std::string& text, int page,
                          double top, double bottom) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* base = document->add_texts()->mutable_list_item()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_LIST_ITEM);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(text);
  place(base, page, top, bottom);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

const docv1::TextItemBase& base_at(const docv1::Document& document, const std::string& ref) {
  const int index = std::stoi(ref.substr(std::string("#/texts/").size()));
  require(index < document.texts_size(), "reference " + ref + " names an arena slot");
  const auto& item = document.texts(index);
  switch (item.item_case()) {
    case docv1::BaseTextItem::kText: return item.text().base();
    case docv1::BaseTextItem::kSectionHeader: return item.section_header().base();
    case docv1::BaseTextItem::kListItem: return item.list_item().base();
    default: throw std::runtime_error("unexpected item kind at " + ref);
  }
}

std::vector<std::string> refs_of(const docv1::GroupItem& group) {
  std::vector<std::string> refs;
  for (const auto& child : group.children()) refs.push_back(child.ref());
  return refs;
}

bool contains(const std::vector<std::string>& refs, const std::string& ref) {
  for (const auto& have : refs) {
    if (have == ref) return true;
  }
  return false;
}

// Every reference the body and furniture trees hold names an arena item
// whose self_ref agrees with it.
void require_tree_resolves(const docv1::Document& document) {
  for (const auto* group : {&document.body(), &document.furniture()}) {
    for (const auto& child : group->children()) {
      if (!child.ref().starts_with("#/texts/")) continue;
      require(base_at(document, child.ref()).self_ref() == child.ref(),
              "tree reference " + child.ref() + " resolves to an item that agrees");
    }
  }
}

bool same(const docv1::Document& left, const docv1::Document& right) {
  return google::protobuf::util::MessageDifferencer::Equals(left, right);
}

// A five-page report with a running header on four pages and a body
// paragraph on every page.
docv1::Document report_with_running_header() {
  docv1::Document document = base_document();
  add_pages(&document, 5);
  for (int page = 1; page <= 5; ++page) {
    if (page <= 4) add_prose(&document, "ACME Quarterly Report", page, 20.0, 40.0);
    add_prose(&document, "Body paragraph " + std::to_string(page) + ".", page, 300.0, 320.0);
  }
  return document;
}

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

void verify_hyphen_rejoin() {
  grparse::HyphenationCounts counts;
  require(grparse::rejoin_hyphenated_words("infor-\nmation", &counts) == "information",
          "a line-break hyphen inside a word is rejoined");
  require(grparse::rejoin_hyphenated_words("infor- mation", nullptr, true) == "information",
          "the single space a line join left counts as the break in joined lines");
  require(grparse::rejoin_hyphenated_words("infor- mation") == "infor- mation",
          "a single space is not a break in authored text");
  require(grparse::rejoin_hyphenated_words("short- and long-term") == "short- and long-term",
          "a suspended hyphen in authored prose stays");
  require(grparse::rejoin_hyphenated_words("short- and long-term", nullptr, true) ==
              "short- and long-term",
          "a suspended hyphen stays even where a space is a break");
  require(grparse::rejoin_hyphenated_words("pre- and post-war", nullptr, true) ==
              "pre- and post-war",
          "a suspended known prefix stays");
  require(grparse::rejoin_hyphenated_words("Vor-\nund Nachteile") == "Vor-\nund Nachteile",
          "a suspended hyphen at a line end stays");
  require(grparse::rejoin_hyphenated_words("pota-\nto") == "potato",
          "a conjunction-shaped tail closing the text is the rest of a word");
  require(grparse::rejoin_hyphenated_words("pre- or post-war", nullptr, true) ==
              "pre- or post-war",
          "a suspended hyphen before a hyphenated word stays");
  require(grparse::rejoin_hyphenated_words("tick-\net office") == "ticket office",
          "a word split whose tail spells a conjunction rejoins");
  require(grparse::rejoin_hyphenated_words("the col-\nor of it") == "the color of it",
          "a split \"or\" tail before a plain word rejoins");
  require(grparse::rejoin_hyphenated_words("a thous- and people", nullptr, true) ==
              "a thousand people",
          "a split \"and\" tail before a plain word rejoins");
  require(grparse::rejoin_hyphenated_words("mi-\nnor changes") == "minor changes",
          "a split \"nor\" tail before a plain word rejoins");
  require(grparse::rejoin_hyphenated_words("pota-\nto and") == "potato and",
          "a split \"to\" tail before another conjunction rejoins");
  require(grparse::rejoin_hyphenated_words("the hon-\nor The") == "the honor The",
          "a capitalized word after an English conjunction does not suspend");
  require(grparse::rejoin_hyphenated_words("well-\nknown") == "well-known",
          "a known compound keeps its hyphen");
  require(grparse::rejoin_hyphenated_words("self- aware", nullptr, true) == "self-aware",
          "self- keeps its hyphen before any letter");
  require(grparse::rejoin_hyphenated_words("re-\nenter") == "re-enter",
          "re- keeps its hyphen before a vowel");
  require(grparse::rejoin_hyphenated_words("re-\nmain") == "remain",
          "re- before a consonant is a broken word");
  require(grparse::rejoin_hyphenated_words("pre-\nvious") == "previous",
          "pre- before a consonant is a broken word");
  require(grparse::rejoin_hyphenated_words("Hong-\nKong") == "Hong-\nKong",
          "an uppercase second fragment is not rejoined");
  require(grparse::rejoin_hyphenated_words("42-\nyear") == "42-\nyear",
          "a numeric first fragment is not rejoined");
  require(grparse::rejoin_hyphenated_words("x - y") == "x - y",
          "a spaced dash is not a line-break hyphen");
  require(grparse::rejoin_hyphenated_words("end-\n") == "end-\n",
          "a hyphen with nothing after the break stays");
  require(grparse::rejoin_hyphenated_words("the hyper-\nt\xE2\x88\x92" "1 t t parameter") ==
              "the hyper-\nt\xE2\x88\x92" "1 t t parameter",
          "a one-letter tail token is a stray glyph line, not the rest of the word");
  require(grparse::rejoin_hyphenated_words("co-\nx2 rate") == "co-\nx2 rate",
          "a tail token with a digit is not a word");
  require(grparse::rejoin_hyphenated_words("infor-\nmation, and") == "information, and",
          "trailing punctuation on the tail token does not block the rejoin");
  require(grparse::rejoin_hyphenated_words("some-\nthing.") == "something.",
          "a tail word closing the sentence rejoins");
  require(grparse::rejoin_hyphenated_words("un-\ndo it") == "undo it",
          "a two-letter tail word is long enough");
  require(grparse::rejoin_hyphenated_words("exam\xC2\xAD\nple") == "example",
          "a soft hyphen on a line break joins the word");
  require(grparse::rejoin_hyphenated_words("soft\xC2\xADhyphen", &counts) == "softhyphen",
          "an inline soft hyphen is removed");
  require(counts.rejoined == 1 && counts.soft_hyphens_removed == 1,
          "counts accumulate across calls");

  docv1::Document document = base_document();
  add_pages(&document, 1);
  const std::string prose =
      add_prose(&document, "The infor-\nmation was well-\nknown.", 1, 300.0, 320.0);
  const std::string header =
      add_section_header(&document, "Intro-\nduction", 1, 100.0, 120.0);
  const grparse::HyphenationCounts document_counts = grparse::rejoin_hyphenation(&document);
  require(document_counts.rejoined == 2, "both hyphens in the paragraph are visited");
  require(base_at(document, prose).text() == "The information was well-known.",
          "the paragraph reads as words");
  require(base_at(document, header).text() == "Intro-\nduction",
          "a section header is not prose and is left alone");
}

void verify_hyphen_rejoin_by_producer() {
  docv1::Document document = base_document();
  add_pages(&document, 1);
  const std::string joined = add_prose(&document, "The infor- mation flows.", 1, 100.0, 120.0);
  document.mutable_texts(0)->mutable_text()->mutable_base()->add_source()->mutable_collector()
      ->set_collector("pdf");
  const std::string authored = add_prose(&document, "Plan for infor- mation and short- and "
                                         "long-term goals.", 1, 200.0, 220.0);
  document.mutable_texts(1)->mutable_text()->mutable_base()->add_source()->mutable_collector()
      ->set_collector("docx");
  const std::string transcribed = add_prose(&document, "A tran- scribed line.", 1, 300.0, 320.0);
  document.mutable_texts(2)->mutable_text()->mutable_base()->add_source()->mutable_collector()
      ->set_collector("vlm-convert");
  const grparse::HyphenationCounts counts =
      grparse::rejoin_hyphenation(&document, grparse::RepairOptions{}.line_joined_collectors);
  require(counts.rejoined == 2, "only the line-joined collectors' items rejoin");
  require(base_at(document, joined).text() == "The information flows.",
          "a pdf item's space after a hyphen is a line join");
  require(base_at(document, authored).text() ==
              "Plan for infor- mation and short- and long-term goals.",
          "an authored item's spaced hyphens are text");
  require(base_at(document, transcribed).text() == "A transcribed line.",
          "a VLM transcription's space after a hyphen is a line join");
}

// grparse's own OCR and layout assembly joins a prose region's lines with
// one space, so a hyphen a scanned line ended on reaches the pass as
// "infor- mation": the default options rejoin it there too, and each
// member line's charspan follows the text.
void verify_hyphen_rejoin_in_cv_assembly() {
  grparse::OcrPage page{1000, 1000, {
      {"Scanned infor-", {{60, 100}, {700, 100}, {700, 120}, {60, 120}}, 0.9F},
      {"mation reads as one word.", {{60, 124}, {700, 124}, {700, 144}, {60, 144}}, 0.9F},
  }};
  page.regions = {{"text", 0.9F, 50, 90, 750, 150}};
  docv1::Document document = base_document();
  grparse::AssemblyCursor cursor;
  std::string plain_text;
  grparse::append_page_to_document(page, 1, &cursor, &document, &plain_text);
  require(document.texts_size() == 1, "one region, one item");
  const std::string ref = "#/texts/0";
  const auto& assembled = base_at(document, ref);
  require(assembled.text() == "Scanned infor- mation reads as one word.",
          "assembly joins the region's lines with one space");
  require(assembled.source_size() == 1 && assembled.source(0).collector().collector() == "grparse",
          "the item names the grparse collector");

  const grparse::RepairReport report = grparse::repair_document(&document);
  require(report.hyphens_rejoined == 1, "the scanned line-break hyphen rejoins");
  const auto& repaired = base_at(document, ref);
  require(repaired.text() == "Scanned information reads as one word.",
          "the paragraph reads as words");
  require(repaired.prov_size() == 2 && repaired.prov(0).charspan().end() == 13 &&
              repaired.prov(1).charspan().start() == 13 &&
              repaired.prov(1).charspan().end() == 38,
          "the member charspans meet at the joined word");
}

void verify_hyphen_rejoin_moves_spans() {
  docv1::Document document = base_document();
  add_pages(&document, 1);
  // "\xC3\xBC" is one code point: span ranges count code points, not bytes.
  const std::string ref =
      add_prose(&document, "\xC3\xBC infor-\nmation and exam\xC2\xADple link", 1, 100.0, 120.0);
  auto* base = document.mutable_texts(0)->mutable_text()->mutable_base();
  auto* link = base->add_spans();
  link->mutable_range()->set_start(29);  // "link"
  link->mutable_range()->set_end(33);
  link->set_hyperlink("https://example.com/");
  auto* word = base->add_spans();
  word->mutable_range()->set_start(2);  // "infor-\nmation"
  word->mutable_range()->set_end(15);
  base->mutable_prov(0)->mutable_charspan()->set_start(0);
  base->mutable_prov(0)->mutable_charspan()->set_end(33);
  const grparse::HyphenationCounts counts = grparse::rejoin_hyphenation(&document);
  require(counts.rejoined == 1 && counts.soft_hyphens_removed == 1, "both repairs apply");
  const auto& repaired = base_at(document, ref);
  require(repaired.text() == "\xC3\xBC information and example link", "the text is repaired");
  require(repaired.spans(0).range().start() == 26 && repaired.spans(0).range().end() == 30,
          "a span after the removals moves left by what was removed");
  require(repaired.spans(1).range().start() == 2 && repaired.spans(1).range().end() == 13,
          "a span around a rejoin shrinks to the joined word");
  require(repaired.prov(0).charspan().start() == 0 && repaired.prov(0).charspan().end() == 30,
          "the charspan covers the repaired text");
}

// Many rejoins in one item, with a multi-byte character before each: the
// removed runs come back in code points, and every span still lands on its
// word after the remap.
void verify_hyphen_rejoin_remaps_many_runs() {
  constexpr int kWords = 2000;
  // "\xC3\xA9 wo-\nrd " is 9 code points; "wo-\nrd" starts at 2 within it.
  constexpr int kChunk = 9;
  std::string text;
  for (int index = 0; index < kWords; ++index) text += "\xC3\xA9 wo-\nrd ";
  std::vector<grparse::RemovedRun> removed;
  const std::string repaired = grparse::rejoin_hyphenated_words(text, nullptr, false, &removed);
  require(removed.size() == static_cast<size_t>(kWords), "one removed run per rejoin");
  require(removed[1].start == kChunk + 4 && removed[1].end == kChunk + 6,
          "a removed run is measured in code points");

  docv1::Document document = base_document();
  add_pages(&document, 1);
  const std::string ref = add_prose(&document, text, 1, 100.0, 120.0);
  auto* base = document.mutable_texts(0)->mutable_text()->mutable_base();
  for (int index = 0; index < kWords; ++index) {
    auto* range = base->add_spans()->mutable_range();
    range->set_start(index * kChunk + 2);
    range->set_end(index * kChunk + 8);
  }
  require(grparse::rejoin_hyphenation(&document).rejoined == kWords, "every word rejoins");
  const auto& result = base_at(document, ref);
  require(result.text() == repaired, "the item matches the string repair");
  // "\xC3\xA9 word " is 7 code points.
  for (int index = 0; index < kWords; ++index) {
    const auto& range = result.spans(index).range();
    require(range.start() == index * 7 + 2 && range.end() == index * 7 + 6,
            "span " + std::to_string(index) + " lands on its word");
  }
}

void verify_continuation_merged_across_pages() {
  docv1::Document document = base_document();
  add_pages(&document, 2);
  add_section_header(&document, "Minutes", 1, 100.0, 120.0);
  const std::string head =
      add_prose(&document, "The committee decided that the", 1, 900.0, 920.0);
  add_prose(&document, "budget would be approved.", 2, 100.0, 120.0);
  const std::string later = add_prose(&document, "Next item.", 2, 200.0, 220.0);
  auto* table = document.add_tables();
  table->set_self_ref("#/tables/0");
  table->mutable_parent()->set_ref("#/body");
  table->add_comments()->set_ref(later);
  document.mutable_body()->add_children()->set_ref("#/tables/0");
  auto* tail_base = document.mutable_texts(2)->mutable_text()->mutable_base();
  tail_base->add_source()->mutable_collector()->set_collector("pdf");
  (*tail_base->mutable_meta()->mutable_custom_fields())["font"].set_string_value("serif");
  auto* head_span = document.mutable_texts(1)->mutable_text()->mutable_base()->mutable_prov(0)->mutable_charspan();
  head_span->set_start(0);
  head_span->set_end(30);
  tail_base->mutable_prov(0)->mutable_charspan()->set_start(0);
  tail_base->mutable_prov(0)->mutable_charspan()->set_end(25);

  const int merged = grparse::merge_continuations(&document, {});
  require(merged == 1, "one continuation merges");
  require(document.texts_size() == 3, "the absorbed item leaves the arena");
  const auto& merged_base = base_at(document, head);
  require(merged_base.text() == "The committee decided that the budget would be approved.",
          "texts join with one space");
  require(merged_base.prov_size() == 2 && merged_base.prov(0).page_no() == 1 &&
              merged_base.prov(1).page_no() == 2,
          "the tail's provenance appends to the head's");
  require(merged_base.prov(0).charspan().end() == 30 && merged_base.prov(1).charspan().start() == 31 &&
              merged_base.prov(1).charspan().end() == 56,
          "the tail's charspan counts from the joined item's start");
  require(merged_base.source_size() == 1 && merged_base.source(0).collector().collector() == "pdf",
          "the tail's source carries over");
  require(merged_base.meta().custom_fields().at("font").string_value() == "serif",
          "the tail's custom fields carry over");
  require(refs_of(document.body()) ==
              std::vector<std::string>{"#/texts/0", "#/texts/1", "#/texts/2", "#/tables/0"},
          "the body tree is renumbered");
  require(base_at(document, "#/texts/2").text() == "Next item.",
          "the later item moved down one slot");
  require(document.tables(0).comments(0).ref() == "#/texts/2",
          "a reference into the later item follows the renumbering");
  require_tree_resolves(document);
}

void verify_continuation_applies_hyphen_rule() {
  docv1::Document document = base_document();
  add_pages(&document, 2);
  const std::string head = add_prose(&document, "All the infor-", 1, 900.0, 920.0);
  add_prose(&document, "mation flows.", 2, 100.0, 120.0);
  const std::string compound_head = add_prose(&document, "It is well-", 2, 900.0, 920.0);
  add_prose(&document, "known here.", 3, 100.0, 120.0);
  (*document.mutable_pages())[3].set_page_no(3);
  (*document.mutable_pages())[3].mutable_size()->set_height(1000.0);
  require(grparse::merge_continuations(&document, {}) == 2, "both pairs merge");
  require(base_at(document, head).text() == "All the information flows.",
          "a hyphen at the break joins the word");
  require(base_at(document, "#/texts/1").text() == "It is well-known here.",
          "a known compound keeps its hyphen across the break");
}

// Across a page break a suspended hyphen keeps its hyphen and the two
// parts meet at a space; a word split whose tail spells a conjunction is
// joined.
void verify_continuation_keeps_suspended_hyphen() {
  docv1::Document document = base_document();
  add_pages(&document, 3);
  const std::string suspended = add_prose(&document, "We plan both short-", 1, 900.0, 920.0);
  add_prose(&document, "and long-term goals.", 2, 100.0, 120.0);
  const std::string split = add_prose(&document, "There were a thous-", 2, 900.0, 920.0);
  add_prose(&document, "and people there.", 3, 100.0, 120.0);
  require(grparse::merge_continuations(&document, {}) == 2, "both pairs merge");
  require(base_at(document, suspended).text() == "We plan both short- and long-term goals.",
          "a suspended hyphen keeps its hyphen across the break");
  require(base_at(document, "#/texts/1").text() == "There were a thousand people there.",
          "a word split across the break is joined");
}

// The tail's spans shift by code points, past the leading whitespace the
// join trimmed; and a survivor without a self_ref is named by its body
// reference, so references into the tail follow it there.
void verify_continuation_shifts_spans_by_code_points() {
  docv1::Document document = base_document();
  add_pages(&document, 2);
  const std::string head = add_prose(&document, "Die Pr\xC3\xBC" "fung \xC3\xBC" "ber die", 1, 900.0, 920.0);
  add_prose(&document, "  weiteren Schritte folgen.", 2, 100.0, 120.0);
  auto* tail = document.mutable_texts(1)->mutable_text()->mutable_base();
  auto* span = tail->add_spans();
  span->mutable_range()->set_start(2);  // "weiteren"
  span->mutable_range()->set_end(10);
  document.mutable_texts(0)->mutable_text()->mutable_base()->clear_self_ref();
  tail->clear_self_ref();
  auto* table = document.add_tables();
  table->set_self_ref("#/tables/0");
  table->mutable_parent()->set_ref("#/body");
  table->add_comments()->set_ref("#/texts/1");
  document.mutable_body()->add_children()->set_ref("#/tables/0");

  require(grparse::merge_continuations(&document, {}) == 1, "the continuation merges");
  const auto& merged = document.texts(0).text().base();
  require(merged.text() == "Die Pr\xC3\xBC" "fung \xC3\xBC" "ber die weiteren Schritte folgen.",
          "texts join with one space");
  require(merged.spans_size() == 1 && merged.spans(0).range().start() == 21 &&
              merged.spans(0).range().end() == 29,
          "the tail's span lands on its word in code points");
  require(document.tables(0).comments(0).ref() == head,
          "a reference into the tail follows it to the survivor's body reference");
}

// Provenance charspans measure code points from the item's start, as the
// inline spans do; a tail line's charspan follows its text into the merged
// item by the same shift.
void verify_continuation_shifts_charspans_by_code_points() {
  docv1::Document document = base_document();
  add_pages(&document, 2);
  const std::string head =
      add_prose(&document, "Die Pr\xC3\xBC" "fung \xC3\xBC" "ber die", 1, 900.0, 920.0);
  add_prose(&document, "  weiteren Schritte folgen.", 2, 100.0, 120.0);
  auto* head_line = document.mutable_texts(0)->mutable_text()->mutable_base()->mutable_prov(0);
  head_line->mutable_charspan()->set_start(0);
  head_line->mutable_charspan()->set_end(20);
  auto* tail_line = document.mutable_texts(1)->mutable_text()->mutable_base()->mutable_prov(0);
  tail_line->mutable_charspan()->set_start(2);  // "weiteren Schritte folgen."
  tail_line->mutable_charspan()->set_end(27);

  require(grparse::merge_continuations(&document, {}) == 1, "the continuation merges");
  const auto& merged = base_at(document, head);
  require(merged.text() == "Die Pr\xC3\xBC" "fung \xC3\xBC" "ber die weiteren Schritte folgen.",
          "texts join with one space");
  require(merged.prov_size() == 2, "the tail's provenance appends to the head's");
  require(merged.prov(0).charspan().start() == 0 && merged.prov(0).charspan().end() == 20,
          "the head's line keeps its charspan");
  require(merged.prov(1).charspan().start() == 21 && merged.prov(1).charspan().end() == 46,
          "the tail's line lands on its text in code points");
}

// A two-page paragraph split at the page break: the head at the foot of
// page 1, its continuation at the top of page 2.
docv1::Document split_paragraph() {
  docv1::Document document = base_document();
  add_pages(&document, 2);
  add_prose(&document, "The committee decided that the", 1, 900.0, 920.0);
  add_prose(&document, "budget would be approved.", 2, 100.0, 120.0);
  return document;
}

docv1::BaseMeta* meta_of(docv1::Document* document, int index) {
  return document->mutable_texts(index)->mutable_text()->mutable_base()->mutable_meta();
}

// The typed meta an enrichment attached to the second half survives the
// merge: mentions and ranged alternatives move by the same shift as spans,
// keywords and topics join the head's without repeats.
void verify_continuation_carries_the_typed_meta_of_the_tail() {
  docv1::Document document = split_paragraph();
  docv1::BaseMeta* head_meta = meta_of(&document, 0);
  auto* committee = head_meta->mutable_entities()->add_mentions();
  committee->set_text("committee");
  committee->mutable_charspan()->set_start(4);
  committee->mutable_charspan()->set_end(13);
  head_meta->mutable_keywords()->add_values("committee");
  head_meta->mutable_keywords()->add_values("budget");
  head_meta->mutable_language()->set_code_raw("en");
  docv1::BaseMeta* tail_meta = meta_of(&document, 1);
  auto* budget = tail_meta->mutable_entities()->add_mentions();
  budget->set_text("budget");
  budget->set_label("TOPIC");
  budget->mutable_charspan()->set_start(0);
  budget->mutable_charspan()->set_end(6);
  tail_meta->mutable_entities()->add_mentions()->set_text("approval");
  tail_meta->mutable_keywords()->add_values("budget");
  tail_meta->mutable_keywords()->add_values("approval");
  tail_meta->mutable_topics()->add_values("finance");
  tail_meta->mutable_language()->set_code_raw("en");
  tail_meta->mutable_alternatives()->set_created_by("vlm");
  auto* reading = tail_meta->mutable_alternatives()->add_hypotheses();
  reading->set_text("budged");
  reading->mutable_range()->set_start(0);
  reading->mutable_range()->set_end(6);

  require(grparse::merge_continuations(&document, {}) == 1, "the continuation merges");
  const docv1::BaseMeta& merged = document.texts(0).text().base().meta();
  require(merged.entities().mentions_size() == 3 &&
              merged.entities().mentions(0).text() == "committee" &&
              merged.entities().mentions(0).charspan().start() == 4 &&
              merged.entities().mentions(1).text() == "budget" &&
              merged.entities().mentions(1).label() == "TOPIC" &&
              merged.entities().mentions(1).charspan().start() == 31 &&
              merged.entities().mentions(1).charspan().end() == 37 &&
              merged.entities().mentions(2).text() == "approval" &&
              !merged.entities().mentions(2).has_charspan(),
          "the tail's mentions follow the head's, on their words in the joined text: " +
              merged.entities().ShortDebugString());
  require(std::vector<std::string>(merged.keywords().values().begin(),
                                   merged.keywords().values().end()) ==
              std::vector<std::string>{"committee", "budget", "approval"},
          "the tail's keywords join the head's once each: " +
              merged.keywords().ShortDebugString());
  require(merged.topics().values_size() == 1 && merged.topics().values(0) == "finance",
          "the tail's topics carry over: " + merged.topics().ShortDebugString());
  require(merged.alternatives().created_by() == "vlm" &&
              merged.alternatives().hypotheses_size() == 1 &&
              merged.alternatives().hypotheses(0).text() == "budged" &&
              merged.alternatives().hypotheses(0).range().start() == 31 &&
              merged.alternatives().hypotheses(0).range().end() == 37,
          "the tail's ranged alternative lands on its word in the joined text: " +
              merged.alternatives().ShortDebugString());
  require(merged.language().code_raw() == "en", "the language both halves share stays");
}

// A field that describes exactly one item's text (a summary, a language
// label, an alternative reading of the whole item) has no place on the
// joined paragraph unless the head says the same. Such a pair stays two
// items, as the collector sent them, rather than merge and lose the field.
void verify_continuation_whose_meta_cannot_be_carried_stays_apart() {
  const auto stays_apart = [](const std::string& what,
                              const std::function<void(docv1::Document*)>& annotate) {
    docv1::Document document = split_paragraph();
    annotate(&document);
    const docv1::Document before = document;
    require(grparse::merge_continuations(&document, {}) == 0,
            "a tail with " + what + " must not be absorbed");
    require(same(before, document), "a pair left apart for " + what + " is left untouched");
  };
  stays_apart("a summary of its own", [](docv1::Document* document) {
    meta_of(document, 1)->mutable_summary()->set_text("The budget passes.");
  });
  stays_apart("a language label the head lacks", [](docv1::Document* document) {
    meta_of(document, 1)->mutable_language()->set_code_raw("en");
  });
  stays_apart("a language label unlike the head's", [](docv1::Document* document) {
    meta_of(document, 0)->mutable_language()->set_code_raw("en");
    meta_of(document, 1)->mutable_language()->set_code_raw("de");
  });
  stays_apart("an alternative reading of the whole item", [](docv1::Document* document) {
    meta_of(document, 1)->mutable_alternatives()->add_hypotheses()->set_text(
        "budget would be improved.");
  });
  stays_apart("alternatives from another engine than the head's", [](docv1::Document* document) {
    meta_of(document, 0)->mutable_alternatives()->set_created_by("engine-a");
    auto* tail = meta_of(document, 1)->mutable_alternatives();
    tail->set_created_by("engine-b");
    auto* reading = tail->add_hypotheses();
    reading->set_text("budged");
    reading->mutable_range()->set_end(6);
  });
}

void set_column(docv1::Document* document, int index, double left, double right) {
  auto* box = document->mutable_texts(index)->mutable_text()->mutable_base()->mutable_prov(0)->mutable_bbox();
  box->set_l(left);
  box->set_r(right);
}

void verify_continuation_merges_within_a_page() {
  docv1::Document document = base_document();
  add_pages(&document, 1);
  const std::string head = add_prose(&document, "Column one ends mid", 1, 900.0, 920.0);
  add_prose(&document, "sentence in column two.", 1, 100.0, 120.0);
  set_column(&document, 0, 60.0, 380.0);
  set_column(&document, 1, 420.0, 740.0);
  require(grparse::merge_continuations(&document, {}) == 1, "a column break merges");
  require(base_at(document, head).text() == "Column one ends mid sentence in column two.",
          "same-page neighbours join");
}

// The live case: a paragraph cut mid-sentence at the foot of page 2 (a
// bottom-left box on a 612x792 page) followed on page 3 by a sub-figure
// caption the layout model emitted as the next body item.
constexpr const char* kLongParagraph =
    "Text generation is a discrete generation task, where the model must choose one token "
    "at every step and the diffusion process has to be defined over a discrete space, where t";

void verify_next_page_caption_does_not_merge() {
  {
    docv1::Document document = base_document();
    add_pages(&document, 3, 792.0, 612.0);
    add_prose_box(&document, kLongParagraph, 2, 108.0, 153.0, 504.0, 60.6,
                  docv1::COORD_ORIGIN_BOTTOMLEFT);
    add_prose_box(&document, "b Regular reverse diffusion.", 3, 120.9, 684.8, 312.8, 669.9,
                  docv1::COORD_ORIGIN_BOTTOMLEFT);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a sub-figure caption on the next page is not the rest of the sentence");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 3, 792.0, 612.0);
    add_prose_box(&document, kLongParagraph, 2, 108.0, 153.0, 504.0, 60.6,
                  docv1::COORD_ORIGIN_BOTTOMLEFT);
    add_prose_box(&document, "regular reverse diffusion.", 3, 120.9, 684.8, 312.8, 669.9,
                  docv1::COORD_ORIGIN_BOTTOMLEFT);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a short punctuated fragment after a long paragraph is caption-like");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 3, 792.0, 612.0);
    const std::string head = add_prose_box(&document, kLongParagraph, 2, 108.0, 153.0, 504.0,
                                           60.6, docv1::COORD_ORIGIN_BOTTOMLEFT);
    add_prose_box(&document,
                  "denotes the step index and the transition kernel is a categorical "
                  "distribution over the vocabulary.",
                  3, 108.0, 700.0, 504.0, 620.0, docv1::COORD_ORIGIN_BOTTOMLEFT);
    require(grparse::merge_continuations(&document, {}) == 1,
            "the genuine rest of the sentence on the next page still merges");
    require(base_at(document, head).text().ends_with("where t denotes the step index and the "
                                                     "transition kernel is a categorical "
                                                     "distribution over the vocabulary."),
            "the bottom-left boxes read as one paragraph");
  }
}

void verify_side_by_side_captions_do_not_merge() {
  {
    docv1::Document document = base_document();
    add_pages(&document, 1);
    add_prose(&document, "a Forward diffusion", 1, 500.0, 520.0);
    add_prose(&document, "b Regular reverse diffusion.", 1, 500.0, 520.0);
    set_column(&document, 0, 60.0, 380.0);
    set_column(&document, 1, 420.0, 740.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "two sub-figure captions sharing a row are not a column break");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 1);
    add_prose(&document, "a Forward diffusion", 1, 500.0, 520.0);
    add_prose(&document, "regular reverse diffusion.", 1, 505.0, 525.0);
    set_column(&document, 0, 60.0, 380.0);
    set_column(&document, 1, 420.0, 740.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a same-row neighbour does not merge even when it starts with a word");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 1);
    add_prose(&document, "Column one ends mid", 1, 900.0, 920.0);
    add_prose(&document, "b continues in column two.", 1, 100.0, 120.0);
    set_column(&document, 0, 60.0, 380.0);
    set_column(&document, 1, 420.0, 740.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a single-letter first token is an enumerator, not a continuation");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 1);
    add_prose(&document, "Column one ends mid", 1, 900.0, 920.0);
    add_prose(&document, "sentence overlapping the first column.", 1, 100.0, 120.0);
    set_column(&document, 0, 60.0, 380.0);
    set_column(&document, 1, 300.0, 740.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "horizontal overlap with the head is not a column to its right");
  }
}

void verify_continuation_not_merged() {
  {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    add_prose(&document, "The committee decided that the", 1, 900.0, 920.0);
    add_prose(&document, "Budget was a separate matter.", 2, 100.0, 120.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "an uppercase start is a new paragraph");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    add_prose(&document, "The agenda covered", 1, 900.0, 920.0);
    add_list_item(&document, "budget approval", 2, 100.0, 120.0);
    require(grparse::merge_continuations(&document, {}) == 0, "a list item never merges");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    add_prose(&document, "The committee decided that the", 1, 900.0, 920.0);
    add_section_header(&document, "Budget", 2, 50.0, 70.0);
    add_prose(&document, "budget would be approved.", 2, 100.0, 120.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a section header between two paragraphs keeps them apart");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 3);
    add_prose(&document, "The committee decided that the", 1, 900.0, 920.0);
    add_prose(&document, "budget would be approved.", 3, 100.0, 120.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a paragraph two pages on is not a continuation");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    add_prose(&document, "The meeting closed.", 1, 900.0, 920.0);
    add_prose(&document, "any other business followed.", 2, 100.0, 120.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "terminal punctuation ends the paragraph");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 2);
    add_prose(&document, "one", 1, 2.0, 12.0);
    add_prose(&document, "two", 2, 2.0, 12.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a paragraph that stopped in the upper half of its page did not run out of page");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 1);
    add_prose(&document, "the first line", 1, 300.0, 320.0);
    add_prose(&document, "the second line below it", 1, 340.0, 360.0);
    require(grparse::merge_continuations(&document, {}) == 0,
            "a lower neighbour in the same column is not a column break");
  }
  {
    docv1::Document document = base_document();
    add_pages(&document, 3);
    add_prose(&document, "line one", 1, 900.0, 920.0);
    add_prose(&document, "line two", 2, 900.0, 920.0);
    add_prose(&document, "line three", 3, 100.0, 120.0);
    grparse::RepairOptions options;
    options.maximum_continuation_merges = 1;
    require(grparse::merge_continuations(&document, options) == 1, "the cap bounds a pass");
    require(document.texts_size() == 2, "only the capped merge happened");
  }
}

void verify_pass_is_idempotent() {
  docv1::Document document = report_with_running_header();
  for (int page = 1; page <= 5; ++page) {
    add_prose(&document, std::to_string(page), page, 970.0, 990.0);
  }
  const std::string head = add_prose(&document, "Every infor-\nmation item was", 4, 800.0, 820.0);
  add_prose(&document, "carried over to the next page.", 5, 100.0, 120.0);
  const grparse::RepairReport first = grparse::repair_document(&document);
  require(first.furniture_demoted == 9, "four headers and five page numbers are demoted");
  require(first.paragraphs_merged == 1 && first.hyphens_rejoined == 1,
          "the continuation merges and the hyphen rejoins");
  require(base_at(document, head).text() ==
              "Every information item was carried over to the next page.",
          "the merged paragraph reads as prose");
  const docv1::Document once = document;
  const grparse::RepairReport second = grparse::repair_document(&document);
  require(!second.changed_anything(), "a second pass finds nothing");
  require(same(once, document), "a second pass changes nothing");
  require_tree_resolves(document);
}

void verify_totals_accumulate() {
  docv1::Document document = report_with_running_header();
  const grparse::RepairTotals before = grparse::repair_totals();
  grparse::RepairOptions options;
  const grparse::RepairReport report = grparse::run_repair_pass(&document, options);
  const grparse::RepairTotals after = grparse::repair_totals();
  require(after.furniture_demoted - before.furniture_demoted ==
              static_cast<uint64_t>(report.furniture_demoted),
          "the process-wide totals grow by the report");
  options.demote_running_furniture = false;
  docv1::Document untouched = report_with_running_header();
  require(!grparse::run_repair_pass(&untouched, options).changed_anything(),
          "a disabled repair does nothing");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("document-repair-test", "ok", {
      verify_running_header_demoted,
      verify_page_numbers_demoted,
      verify_section_header_in_band_not_demoted,
      verify_page_spanning_paragraph_not_demoted,
      verify_top_text_block_not_demoted,
      verify_single_page_untouched,
      verify_normalization_and_page_number_shapes,
      verify_reference_years_are_not_page_numbers,
      verify_hyphen_rejoin,
      verify_hyphen_rejoin_by_producer,
      verify_hyphen_rejoin_in_cv_assembly,
      verify_hyphen_rejoin_moves_spans,
      verify_hyphen_rejoin_remaps_many_runs,
      verify_continuation_merged_across_pages,
      verify_continuation_applies_hyphen_rule,
      verify_continuation_keeps_suspended_hyphen,
      verify_continuation_shifts_spans_by_code_points,
      verify_continuation_shifts_charspans_by_code_points,
      verify_continuation_carries_the_typed_meta_of_the_tail,
      verify_continuation_whose_meta_cannot_be_carried_stays_apart,
      verify_continuation_merges_within_a_page,
      verify_side_by_side_captions_do_not_merge,
      verify_next_page_caption_does_not_merge,
      verify_continuation_not_merged,
      verify_pass_is_idempotent,
      verify_totals_accumulate,
  });
}
