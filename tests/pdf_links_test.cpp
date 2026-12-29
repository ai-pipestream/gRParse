// Links put on pages that were read without them. The file says of a link only
// which rectangle of the page it covers and where it leads. It has to end up on
// the words, numbers, signs and pictures under it and on nothing else.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "chunking/token_counter.h"
#include "grparse/document_assembly.h"
#include "grparse/document_geometry.h"
#include "grparse/document_repair.h"
#include "grparse/ocr_types.h"
#include "grparse/orientation_recovery.h"
#include "grparse/pdf_catalog.h"
#include "pdf_links/cases.h"
#include "support/check.h"
#include "support/document_builder.h"
#include "support/linked_page.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using namespace grparse_test;
using namespace grparse_test::linked_page;
using namespace pdf_links_test;
using grparse::chunking::codepoint_length;

namespace {

// Wall-clock budgets of the "done soon" cases. AddressSanitizer makes the same
// work several times slower, and the sanitizer battery runs two tests at once,
// so those builds get a wider budget that still fails a walk of each word for
// each link. The image builds keep the tight budgets.
#if defined(__SANITIZE_ADDRESS__)
constexpr auto kPageOfManyLinksBudget = std::chrono::seconds(60);
constexpr auto kAddressUnderManyLinksBudget = std::chrono::seconds(40);
constexpr auto kTextOverManyPagesBudget = std::chrono::seconds(20);
#else
constexpr auto kPageOfManyLinksBudget = std::chrono::seconds(15);
constexpr auto kAddressUnderManyLinksBudget = std::chrono::seconds(10);
constexpr auto kTextOverManyPagesBudget = std::chrono::seconds(5);
#endif

void require_done_soon(std::chrono::steady_clock::duration elapsed,
                       std::chrono::steady_clock::duration budget, const std::string& what) {
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
  const auto budget_ms = std::chrono::duration_cast<std::chrono::milliseconds>(budget).count();
  require(elapsed < budget, what + ": " + std::to_string(ms) + " ms, budget " +
                                std::to_string(budget_ms) + " ms");
}

void a_link_goes_on_the_words_under_it() {
  const Piece text = line("See the paper for more details");
  require_lent(text, {{under(text, "paper")}}, {"paper -> " + kFirst}, "one word");
  require_lent(text, {{under(text, "the paper for"), "#3"}}, {"the paper for -> #/pages/3"},
               "words that lead to a page");
  require_lent(text, {{under(text, "See")}, {under(text, "details"), kSecond}},
               {"See -> " + kFirst, "details -> " + kSecond}, "the ends of the line");
  require_lent(text, {{under(line("elsewhere", 300), "elsewhere")}}, {}, "another place");
}

void a_streamed_page_gets_the_same_links() {
  const Piece text = line("See the paper for more details");
  docv1::Document document = page_as_read();
  add_read(&document, words_of(text));
  parsev1::PageData page;
  page.set_page_number(1);
  *page.mutable_page_meta() = document.pages().at(1);
  *page.mutable_texts() = document.texts();
  grparse::apply_pdf_catalog_to_page(
      grparse::catalog_from_inspector_document(inspected(),
                                               in_the_file({{under(text, "paper")}})),
      &page);
  require_links(*grparse::text_base_of(page.texts(0)), {"paper -> " + kFirst}, "a page by itself");
}

void what_is_linked_already_stays_as_it_is() {
  const Piece text = line("See the paper for more details");
  docv1::Document document = page_as_read();
  docv1::TextItemBase* base = add_read(&document, words_of(text));
  docv1::InlineSpan* bold = base->add_spans();
  bold->mutable_range()->set_end(7);
  bold->mutable_formatting()->set_bold(true);
  lend({{under(text, "paper")}}, &document);
  lend({{under(text, "paper")}}, &document);
  require_links(*base, {"paper -> " + kFirst}, "a second time adds nothing");
  lend({{under(text, "the paper"), kSecond}}, &document);
  require_links(*base, {"paper -> " + kFirst, "the -> " + kSecond},
                "another link has what is left of its words");
  require(base->spans(0).formatting().bold(), "the letters keep their style");

  document = page_as_read();
  docv1::TextItemBase* whole = add_read(&document, words_of(text));
  whole->set_hyperlink(kThird);
  docv1::TextItemBase* to_a_page = add_read(&document, words_of(text));
  docv1::InlineSpan* span = to_a_page->add_spans();
  span->mutable_range()->set_start(8);
  span->mutable_range()->set_end(13);
  span->mutable_target()->set_ref("#/pages/2");
  docv1::TextItemBase* past_the_end = add_read(&document, words_of(text));
  past_the_end->add_spans()->mutable_range()->set_start(-3);
  past_the_end->mutable_spans(0)->mutable_range()->set_end(500);
  past_the_end->mutable_spans(0)->set_hyperlink(kThird);
  lend({{text.place}}, &document);
  require_equal(past_the_end->spans_size(), 1, "a link that goes on past the text has all of it");
  require_links(*whole, {}, "a text that is a link as a whole has none on its words");
  require_equal(whole->hyperlink(), kThird, "and keeps its own");
  require_links(*to_a_page,
                {"paper -> #/pages/2", "See the -> " + kFirst, "for more details -> " + kFirst},
                "a word that leads to a page still does");
}

// Two rows of a table say the same, and so does a line of the text; each has a
// link of its own or none.
void equal_words_are_told_apart_by_their_place() {
  docv1::Document document = page_as_read();
  const Piece prose = line("Choose a file and press PDF", 300);
  const docv1::TextItemBase* text = add_read(&document, words_of(prose));
  docv1::TableItem* table = add_table(&document, "#/body");
  docv1::ProvenanceItem* prov = table->add_prov();
  prov->set_page_no(1);
  set_place({kLeft, kTop, 400, kTop + 3 * kLine}, prov->mutable_bbox());
  std::vector<Link> links;
  const std::vector<std::string> to = {kFirst, kSecond, kThird};
  for (int row = 0; row < 3; ++row) {
    docv1::TableRow* cells = table->mutable_data()->add_grid();
    const Piece year = line("Annual report 202" + std::to_string(row), kTop + row * kLine);
    const Piece format = line("PDF", kTop + row * kLine, 300);
    for (const auto& [column, read] : {std::pair{0, year}, {1, format}}) {
      docv1::TableCell* cell =
          add_cell(table->mutable_data(), nullptr, read.text, false, row, column);
      set_place(read.place, cell->mutable_bbox());
      *cells->add_cells() = *cell;
    }
    links.push_back({format.place, to[row]});
  }
  lend(links, &document);
  require_links(*text, {}, "the text has no link");
  for (int row = 0; row < 3; ++row) {
    const std::string which = "row " + std::to_string(row);
    require_links(table->data().table_cells(2 * row), {}, which + ", the year");
    require_links(table->data().table_cells(2 * row + 1), {"PDF -> " + to[row]}, which);
    require_links(table->data().grid(row).cells(1), {"PDF -> " + to[row]}, which + " in the grid");
  }
}

void parts_of_a_word_have_links_of_their_own() {
  const Piece note = line("as high94 as before");
  require_lent(note, {{under(note, "94")}}, {"94 -> " + kFirst}, "the number of a note");
  require_lent(note, {{under(note, "high")}}, {"high -> " + kFirst}, "the word before it");
  const Piece sources = line("shown by [12,13,14] and others");
  require_lent(sources,
               {{under(sources, "12"), "#7"}, {under(sources, "13"), "#8"},
                {under(sources, "14"), "#9"}},
               {"12 -> #/pages/7", "13 -> #/pages/8", "14 -> #/pages/9"},
               "numbers with nothing but signs between them");
  require_lent(sources, {{under(sources, "[12,13,14]")}}, {"[12,13,14] -> " + kFirst},
               "all of them in one link");
}

// Of a line read in one piece only its ends are known. Where a number in the
// middle stands depends on how wide the letters before it are.
void letters_are_not_equally_wide() {
  for (const auto& [text, number] :
       {std::pair<std::string, std::string>{"If it is still little, fill it: 12, 94.", "12"},
        {"If it still tilts, fill it with 12 or 94 grams", "12"},
        {"NATO AND THE EU, page 7 of the report on it", "7"},
        {"\u8bf7\u53c2\u9605\u8bba\u6587 see paper", "see"}}) {
    const Piece print = line(text);
    require_lent(print, {{under(print, number)}}, {number + " -> " + kFirst}, "one of the line");
  }

  const double end = kLeft + 60;
  const Piece columns = {"No.\t7", {kLeft, kTop, end, kTop + kLine}};
  require_lent(std::vector{columns}, {{{end - width_of("7"), kTop, end, kTop + kLine}}},
               {"7 -> " + kFirst}, "a tab goes further than a letter");
}

// An accent of its own is no wider than nothing, and belongs to its letter.
void an_accent_is_linked_with_its_letter() {
  const std::string cafe = "cafe\u0301";
  const Piece text = line("The " + cafe + " is open");
  Place words = under(text, cafe);
  words.right -= 1;
  require_lent(text, {{words}}, {cafe + " -> " + kFirst}, "a word that ends in an accent");
}

void signs_have_links_like_words() {
  for (const std::string sign : {"\u2192", "---", "\u2265"}) {
    const Piece text = line("go on " + sign + " here");
    require_lent(text, {{under(text, sign)}}, {sign + " -> " + kFirst}, "a sign alone");
    require_lent(text, {{under(text, "on " + sign)}}, {"on " + sign + " -> " + kFirst},
                 "a sign and a word");
  }
}

void words_with_one_target_have_one_link() {
  const Piece text = line("See the paper for more details");
  const Piece next = line("and the notes", kTop + kLine);
  std::vector<Piece> pieces = words_of(text);
  for (const Piece& word : words_of(next)) pieces.push_back(word);
  require_lent(pieces, {{under(text, "more details")}, {under(next, "and the")}},
               {"more details and the -> " + kFirst}, "a link over two lines");
  require_lent(pieces, {{under(text, "more details")}, {under(next, "and the"), kSecond}},
               {"more details -> " + kFirst, "and the -> " + kSecond}, "two links side by side");
  require_lent(pieces, {{under(text, "details")}, {under(next, "the")}},
               {"details -> " + kFirst, "the -> " + kFirst}, "a word between them that is none");
}

void the_smallest_link_over_a_word_counts() {
  const Piece text = line("See the paper for more details");
  const Link all{text.place, kFirst};
  const Link one{under(text, "paper"), kSecond};
  for (const std::vector<Link>& links : {std::vector{all, one}, std::vector{one, all}}) {
    require_lent(text, links,
                 {"See the -> " + kFirst, "paper -> " + kSecond,
                  "for more details -> " + kFirst},
                 "a link inside another");
  }
  require_lent(text, {{one.place, kFirst}, {one.place, kSecond}, {all.place, kThird}},
               {"See the -> " + kThird, "paper -> " + kSecond,
                "for more details -> " + kThird},
               "of two in one place the later one lies on top");
}

// Rectangles sit a little high or low on their words, but the next line is not
// far either.
void a_rectangle_may_miss_the_middle_by_a_hair() {
  const Piece text = line("See the paper for more details");
  const double middle = kTop + kLine / 2;
  const auto linked = [&](double top, double bottom) {
    const Place words = under(text, "paper");
    docv1::Document document = page_as_read();
    const docv1::TextItemBase* base = add_read(&document, {text});
    lend({{{words.left, top, words.right, bottom}}}, &document);
    return base->spans_size() == 1;
  };
  require(linked(middle - 14, middle - 0.5), "half a point above the middle");
  require(linked(middle + 0.5, middle + 14), "half a point below it");
  require(!linked(middle - 14, middle - 1.5), "one and a half above");
  require(!linked(middle + 1.5, middle + 14), "one and a half below");
  require(linked(middle - 10, middle - 1.5), "the same with its own middle in the line");
  require(!linked(middle + 1.5, middle + 10), "the same below, where no number is raised");
}

// Letters the file has no code for are read from the picture of the page and
// come without a place.
void letters_without_a_place_stand_between_their_neighbours() {
  // The letters of a line that have a place, as "from, to"; those after
  // `next_line` stand in the line below, at the right side of the page.
  using Read = std::vector<std::pair<int, int>>;
  const auto require_whole = [](const std::string& text, const Read& read, int next_line,
                                const std::string& linked) {
    docv1::Document document = page_as_read();
    docv1::TextItemBase* base = add_words(&document, text);
    const std::vector<char32_t> letters = grparse::chunking::decode_utf8(text);
    const auto part = [&letters](int start, int end) {
      return grparse::chunking::encode_utf8(letters.data() + start, letters.data() + end);
    };
    for (const auto& [start, end] : read) {
      const int from = start < next_line ? 0 : next_line;
      const double top = start < next_line ? kTop : kTop + kLine;
      const double left = (from == 0 ? kLeft : 500) + width_of(part(from, start));
      add_place(base, line(part(start, end), top, left).place, start, end);
    }
    lend({{under(line(text), linked)}}, &document);
    require_links(*base, {linked + " -> " + kFirst}, "the link is on the whole word");
  };
  const std::string text = "At the conference site";
  require_whole(text, {{0, 2}, {3, 6}, {7, 11}, {12, 17}, {18, 22}}, 22, "conference");
  require_whole(text, {{0, 2}, {3, 6}, {7, 16}, {18, 22}}, 22, "conference");
  require_whole(text, {{0, 2}, {3, 6}, {8, 17}, {18, 22}}, 22, "conference");
  require_whole(text, {{0, 2}, {3, 6}, {7, 16}, {18, 22}}, 18, "conference");
  require_whole("if a \u2264 b", {{0, 2}, {3, 4}, {7, 8}}, 8, "\u2264");
}

// A list item's places count in the line with its marker, its links without.
void a_list_marker_does_not_shift_the_links() {
  const Piece print = line("\u2022 See the paper");
  docv1::Document document = page_as_read();
  add_text(&document, "#/body", docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           "See the paper");
  docv1::TextItemBase* base = grparse::mutable_text_base_of(document.mutable_texts(0));
  base->set_orig(print.text);
  int start = 0;
  for (const Piece& word : words_of(print)) {
    const int end = start + static_cast<int>(codepoint_length(word.text));
    add_place(base, word.place, start, end);
    start = end + 1;
  }
  lend({{under(print, "the")}}, &document);
  require_links(*base, {"the -> " + kFirst}, "the second word");

  base->clear_spans();
  base->clear_prov();
  add_place(base, print.place, std::numeric_limits<int32_t>::min(), start);
  lend({{under(print, "the")}}, &document);
  require_links(*base, {"the -> " + kFirst}, "a place from before the first letter on");

  // A link on all of the line, too, begins where the text does.
  base->clear_spans();
  lend({{print.place}}, &document);
  require_links(*base, {"See the paper -> " + kFirst}, "a link over the marker and the text");
}

// A line of a list that was read in one piece begins with the marker, which
// takes its room in it.
void a_list_marker_has_its_room_in_the_line() {
  const std::string address = "https://example.invalid/data";
  const Piece print = line("(viii) " + address + " has more");
  for (const bool is_said : {true, false}) {
    docv1::Document document = page_as_read();
    add_text(&document, "#/body", docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
             address + " has more");
    docv1::TextItemBase* base = grparse::mutable_text_base_of(document.mutable_texts(0));
    base->set_orig(print.text);
    docv1::ProvenanceItem* place =
        add_place(base, print.place, 0, static_cast<int>(print.text.size()));
    if (!is_said) place->clear_charspan();
    lend({{under(print, address)}}, &document);
    require_links(*base, {address + " -> " + kFirst}, "all of the address behind the marker");
  }

  // An address over two lines that is the whole item, and its number.
  const std::string both_lines = address + "/the-state-of-our-rivers-and-lakes-in-the-north.html";
  docv1::Document document = page_as_read();
  add_text(&document, "#/body", docv1::BaseTextItem::kListItem, docv1::DOC_ITEM_LABEL_LIST_ITEM,
           both_lines);
  docv1::TextItemBase* base = grparse::mutable_text_base_of(document.mutable_texts(0));
  base->set_orig("7. " + both_lines);
  add_place(base, {kLeft, kTop, 400, kTop + 2 * kLine}, 0, static_cast<int>(base->orig().size()));
  lend({{{kLeft + 14, kTop, 400, kTop + kLine}}, {{kLeft, kTop + kLine, 180, kTop + 2 * kLine}}},
       &document);
  require_links(*base, {both_lines + " -> " + kFirst}, "the one word behind the marker");
}

void the_places_of_a_text_come_in_any_order() {
  const Piece above = line("See the paper");
  const Piece below = line("for more details", kTop + kLine);
  docv1::Document document = page_as_read();
  docv1::TextItemBase* base = add_words(&document, above.text + " " + below.text);
  add_place(base, below.place, 14, 30);
  add_place(base, above.place, 0, 13);
  lend({{under(above, "paper")}, {under(below, "for")}, {under(below, "details"), kSecond}},
       &document);
  require_links(*base, {"paper for -> " + kFirst, "details -> " + kSecond}, "words of both lines");
}

// Some scripts have no spaces between their words.
void letters_without_spaces_are_linked_one_by_one() {
  // "Please see the paper for details" and "please read the PDF file" in Chinese,
  // and "see the report" in Thai, Burmese and Khmer.
  for (const std::vector<std::string>& parts :
       {std::vector<std::string>{"\u8bf7\u53c2\u9605", "\u8bba\u6587", "\u4e86\u89e3\u8be6\u60c5"},
        {"\u8bf7\u9605\u8bfb", "PDF", "\u6587\u4ef6"},
        {"\u0e14\u0e39", "\u0e23\u0e32\u0e22\u0e07\u0e32\u0e19", "\u0e19\u0e35\u0e49"},
        {"\u1012\u102e", "\u1021\u1005\u102e\u101b\u1004\u103a", "\u1000\u102d\u102f"},
        {"\u1798\u17be\u179b", "\u179a\u1794\u17b6\u1799", "\u1780\u17b6\u179a\u178e\u17cd"}}) {
    const Piece text = line(parts[0] + parts[1] + parts[2]);
    // Signs above or below a letter have its place and are linked with it, not
    // with the letter after them.
    Place place = under(text, parts[1]);
    place.left -= 1;
    require_lent(text, {{place}}, {parts[1] + " -> " + kFirst}, "some letters of a line");
  }
}

// Hebrew and Arabic are written from right to left, but the words of a line are
// read as they stand, the leftmost first. So are a name in Latin letters and a
// comma among them. Only within a word do the letters go the other way.
void words_from_right_to_left_are_linked_where_they_stand() {
  const std::string article = "\u05d4\u05de\u05d0\u05de\u05e8";
  const std::string here = "\u05db\u05d0\u05df";
  const Piece text = line(here + " PDF FDP " + article + " \u05e8\u05d0\u05d5");
  for (const std::string& words : {here, article, std::string("PDF"), "FDP " + article}) {
    require_lent(text, {{under(text, words)}}, {words + " -> " + kFirst}, "words of the line");
  }

  const std::string arabic = "\u0648\u0639\u0644\u064a\u0647";
  for (const std::string ahead : {"\u060c", "\u0661\u0669", "\u06f1\u06f9"}) {
    const Piece piece = line(ahead + arabic);
    for (const std::string& part : {ahead, arabic}) {
      require_lent(piece, {{under(piece, part)}}, {part + " -> " + kFirst},
                   "a comma and a number stand where they are read");
    }
  }

  // Two writings meet without a space, and each part goes its own way.
  const std::string three_parts = article + "PDF" + here;
  const Piece mixed = line(three_parts);
  for (const std::string& part : {article, std::string("PDF"), here}) {
    require_lent(mixed, {{under(mixed, part)}}, {part + " -> " + kFirst}, "a part of the word");
  }

  // A Persian word with a joiner inside is one word.
  const std::string books = "\u06a9\u062a\u0627\u0628\u200c\u0647\u0627";
  const Piece persian = line(books + " PDF");
  Place from_its_middle = under(persian, books);
  from_its_middle.left += (from_its_middle.right - from_its_middle.left) * 0.4;
  require_lent(persian, {{from_its_middle}}, {books + " -> " + kFirst}, "a word with a joiner");

  // The question mark ends the word, which is at its left.
  const std::string mark = "\u061f";
  const Piece question = line(arabic + mark);
  const double between = question.place.left + width_of(mark);
  Place of_mark = question.place;
  of_mark.right = between;
  Place of_word = question.place;
  of_word.left = between;
  require_lent(question, {{of_mark}}, {mark + " -> " + kFirst}, "the mark at the left end");
  require_lent(question, {{of_word}}, {arabic + " -> " + kFirst}, "the word right of it");
}

void a_text_that_is_one_link_says_so() {
  const Piece text = line("The paper.");
  const auto link_of_all = [&](const std::vector<Link>& links) -> std::optional<std::string> {
    docv1::Document document = page_as_read();
    const docv1::TextItemBase* base = add_read(&document, {text});
    lend(links, &document);
    return base->has_hyperlink() ? std::optional(base->hyperlink()) : std::nullopt;
  };
  require(link_of_all({{text.place}}) == kFirst, "a link over all of it");
  require(link_of_all({{under(text, "The")}, {under(text, "paper.")}}) == kFirst,
          "two links with one address");
  require(!link_of_all({{under(text, "The paper")}}), "a link without the full stop");
  require(!link_of_all({{under(text, "The")}, {under(text, "paper."), kSecond}}), "two addresses");
  require(!link_of_all({{text.place, "#2"}}), "a page is no address");
  require(!link_of_all({{under(text, "The"), "#2"}, {under(text, "paper.")}}),
          "a page and an address");
  require(!link_of_all({}), "no link at all");
}

void a_picture_has_the_link_over_its_middle() {
  const auto add = [](docv1::Document* document, const std::vector<std::pair<int, Place>>& places) {
    docv1::PictureItem* picture = add_picture(document, "#/body", "");
    for (const auto& [page, place] : places) {
      docv1::ProvenanceItem* prov = picture->add_prov();
      prov->set_page_no(page);
      set_place(place, prov->mutable_bbox());
    }
    return picture;
  };
  constexpr Place kLogo{100, 100, 200, 160};
  constexpr Place kMirrored{100, kPointsHigh - 160, 200, kPointsHigh - 100};
  docv1::Document document = page_as_read(2);
  const docv1::PictureItem* logo = add(&document, {{1, kLogo}});
  const docv1::PictureItem* mirrored = add(&document, {{1, kMirrored}});
  const docv1::PictureItem* over_two_pages = add(&document, {{1, kMirrored}, {2, kLogo}});
  docv1::PictureItem* linked = add(&document, {{1, kLogo}});
  linked->set_hyperlink(kThird);
  const Piece caption = line("Home page", 130, 120);
  const docv1::TextItemBase* text = add_read(&document, {caption});
  lend({{kLogo}, {kLogo, "#1", 2}, {under(caption, "page"), kSecond}}, &document);
  require_equal(logo->hyperlink(), kFirst, "the picture under the link");
  require(!mirrored->has_hyperlink() && !mirrored->has_target(), "a picture elsewhere");
  require_equal(over_two_pages->target().ref(), std::string("#/pages/1"),
                "a picture whose second page has the link");
  require_equal(linked->hyperlink(), kThird, "a picture that has one keeps it");
  require_links(*text, {"Home -> " + kFirst, "page -> " + kSecond}, "the words on the picture");
}

void a_link_stays_on_its_page() {
  const Piece text = line("See the paper");
  docv1::Document document = page_as_read(2);
  docv1::TextItemBase* base = add_words(&document, "See the paper See the paper");
  add_place(base, text.place, 0, 13, 1);
  add_place(base, text.place, 14, 27, 2);
  lend({{under(text, "paper"), kSecond, 2}}, &document);
  require_equal(base->spans_size(), 1, "one link");
  require_equal(base->spans(0).range().start(), 22, "the word on the second page has it");
}

// A page ends inside a word, or between two words of one link.
void a_link_goes_on_over_a_page_break() {
  const Piece before = line("See the exam");
  const Piece after = line("ple below", kTop, 300);
  const auto over_two_pages = [&](const std::string& between, const std::vector<Link>& links) {
    docv1::Document document = page_as_read(2);
    const std::string text = before.text + between + after.text;
    docv1::TextItemBase* base = add_words(&document, text);
    const int second = static_cast<int>(before.text.size() + between.size());
    add_place(base, before.place, 0, static_cast<int>(before.text.size()), 1);
    add_place(base, after.place, second, static_cast<int>(text.size()), 2);
    lend(links, &document);
    return links_of(*base);
  };
  const Link first{under(before, "exam"), kFirst, 1};
  const Link second{under(after, "ple"), kFirst, 2};
  const Link elsewhere{under(after, "ple"), kSecond, 2};
  using Strings = std::vector<std::string>;
  require(over_two_pages("", {first, second}) == Strings{"example -> " + kFirst}, "a word");
  require(over_two_pages(" ", {first, second}) == Strings{"exam ple -> " + kFirst}, "two words");
  require(over_two_pages("", {first, elsewhere}) ==
              Strings{"exam -> " + kFirst, "ple -> " + kSecond}, "two links");
}

// A backend's links come when the halves of a paragraph are one again. When it
// was cut inside a word, the hyphen is gone.
void a_paragraph_joined_over_a_hyphen_has_its_links() {
  const Piece before = line("The annual report has more infor-", 700);
  const Piece after = line("mation on the web site of the office");
  docv1::Document document = page_as_read(2);
  add_read(&document, words_of(before));
  for (docv1::ProvenanceItem& place : *add_read(&document, words_of(after))->mutable_prov()) {
    place.set_page_no(2);
  }
  require_equal(grparse::merge_continuations(&document, {}), 1, "the halves are joined");
  lend({{under(before, "report")},
        {under(before, "infor-")},
        {under(after, "mation"), kFirst, 2},
        {under(after, "web site"), kSecond, 2}},
       &document);
  require_links(document.texts(0).text().base(),
                {"report -> " + kFirst, "information -> " + kFirst, "web site -> " + kSecond},
                "both halves");
}

// The text loses a hyphen that ended a line, and the places of its lines count
// without it. What was read keeps it.
void a_rejoined_hyphen_does_not_shift_the_links() {
  const Piece before = line("See the report for more infor-");
  const Piece after = line("mation of this kind", kTop + kLine);
  docv1::Document document = page_as_read();
  docv1::TextItemBase* base = add_read(&document, {before, after});
  base->set_orig(base->text());
  base->add_source()->mutable_collector()->set_collector("grparse");
  const std::vector<std::string> join_lines = grparse::RepairOptions{}.line_joined_collectors;
  require_equal(grparse::rejoin_hyphenation(&document, join_lines).rejoined, 1, "it is gone");
  lend({{under(before, "See")}, {under(before, "report")}, {under(after, "this"), kSecond}},
       &document);
  require_links(*base, {"See -> " + kFirst, "report -> " + kFirst, "this -> " + kSecond},
                "both lines");
}

// A scan that was fed in on its side or upside down is turned before its words
// are read. The file has the link where it was before.
void links_turn_with_their_page() {
  for (const int degrees : {90, 180, 270}) {
    const cv::Rect in_file =
        degrees == 180 ? cv::Rect(400, 500, 160, 30) : cv::Rect(400, 500, 30, 160);
    cv::Mat sheet = cv::Mat::zeros(static_cast<int>(kPixelsHigh), static_cast<int>(kPixelsWide),
                                   CV_8UC1);
    sheet(in_file).setTo(255);
    const cv::Mat upright = grparse::turn_raster(sheet, degrees);
    const auto word = [](const std::string& text, const cv::Rect& box) {
      return grparse::OcrLine{text, {box.tl(), {box.br().x, box.y}, box.br(), {box.x, box.br().y}}};
    };
    const cv::Point middle = (in_file.tl() + in_file.br()) / 2;
    grparse::OcrPage read{upright.cols, upright.rows,
                          {word("paper", cv::boundingRect(upright)),
                           word("elsewhere", {middle.x - 80, middle.y - 15, 160, 30})}};
    read.rotation_degrees = degrees;

    grparse::AssemblyCursor cursor;
    parsev1::PageData page;
    grparse::append_page_data(read, 1, &cursor, &page);
    const Place link{in_file.x / kScale, in_file.y / kScale, in_file.br().x / kScale,
                     in_file.br().y / kScale};
    grparse::apply_pdf_catalog_to_page(
        grparse::catalog_from_inspector_document(inspected(), in_the_file({{link}})), &page);
    std::vector<std::string> links;
    for (const docv1::BaseTextItem& text : page.texts()) {
      std::ranges::move(links_of(*grparse::text_base_of(text)), std::back_inserter(links));
    }
    require(links == std::vector{"paper -> " + kFirst},
            "the link on a page turned by " + std::to_string(degrees) + " degrees");
  }
}

void set_place_in_points(const Place& place, docv1::BoundingBox* box) {
  box->set_l(place.left);
  box->set_t(place.top);
  box->set_r(place.right);
  box->set_b(place.bottom);
}

// The inspector reads a page as the file shows it and states the rotation it is
// shown with. Nobody turned the page after that.
void a_page_read_off_the_file_is_not_turned() {
  const Piece text = line("See the paper");
  for (const double degrees : {90, 180, 270}) {
    docv1::Document document = inspected();
    document.mutable_pages()->at(1).mutable_quality()->set_rotation_degrees(degrees);
    docv1::TextItemBase* base = add_words(&document, text.text);
    set_place_in_points(text.place, add_place(base, text.place, 0, 13)->mutable_bbox());
    lend({{under(text, "paper")}}, &document);
    require_links(*base, {"paper -> " + kFirst}, "a page that the file has rotated");
  }
}

// A side of a page that only one reading knows is taken for the other's. On a
// page that was turned to be read it is the other side.
void a_page_without_a_size_is_measured_like_the_other() {
  const Piece text = line("See the paper");
  const Place paper = under(text, "paper");
  const Place before_the_turn{paper.top, kPointsHigh - paper.right, paper.bottom,
                              kPointsHigh - paper.left};
  for (const bool on_its_side : {false, true}) {
    for (const bool the_file_knows : {true, false}) {
      docv1::Document file = inspected();
      docv1::Document document = inspected();
      docv1::PageItem* page = &document.mutable_pages()->at(1);
      page->set_unit("px");
      if (on_its_side) {
        page->mutable_size()->set_width(kPointsHigh);
        page->mutable_size()->set_height(kPointsWide);
        page->mutable_quality()->set_rotation_degrees(90);
      }
      docv1::TextItemBase* base = add_words(&document, text.text);
      set_place_in_points(text.place, add_place(base, text.place, 0, 13)->mutable_bbox());
      (the_file_knows ? *page : file.mutable_pages()->at(1)).clear_size();
      grparse::lend_pdf_catalog(file, in_the_file({{on_its_side ? before_the_turn : paper}}),
                                &document);
      require_links(*base, {"paper -> " + kFirst}, "the size is known from the other side");
    }
  }
}

void what_nobody_can_place_gets_no_link() {
  const Piece text = line("See the paper");
  docv1::Document document = page_as_read();
  const docv1::TextItemBase* nowhere = add_words(&document, text.text);
  docv1::TextItemBase* twice = add_words(&document, text.text);
  add_place(twice, text.place, 0, 13);
  add_place(twice, line("another", 200).place, 4, 7);
  docv1::TextItemBase* shorter = add_words(&document, text.text);
  add_place(shorter, text.place, 0, 40);
  add_code(&document, "#/body", text.text, docv1::CODE_LANGUAGE_LABEL_BASH);
  docv1::ProvenanceItem* prov = document.mutable_texts(3)->mutable_code()->add_prov();
  prov->set_page_no(1);
  set_place(text.place, prov->mutable_bbox());
  lend({{text.place}}, &document);
  require_links(*nowhere, {}, "a text without a place");
  require_links(*twice, {}, "a text whose pieces have the same letters");
  require_links(*shorter, {text.text + " -> " + kFirst}, "a piece that goes on past the text");

  require_lent(text, {{text.place, "#0"}}, {}, "a link that leads nowhere");
  const double middle = kTop + kLine / 2;
  require_lent(text, {{{text.place.left, middle, text.place.right, middle}}}, {},
               "a link without a height");
}

// Every second word of a full page has a link of its own, under two piles of
// others: some are as high as the page and touch no word, some are as large as
// the page. Looking at each word for each link would be 55 billion looks.
void a_page_of_many_links_is_done_soon() {
  constexpr int kRows = 400;
  constexpr int kColumns = 300;
  docv1::Document document = page_as_read();
  std::vector<Link> links;
  std::vector<docv1::TextItemBase*> texts;
  const auto page_of = [](int row, int column) {
    return "#" + std::to_string(row * kColumns + column + 1);
  };
  for (int row = 0; row < kRows; ++row) {
    std::vector<Piece> words;
    for (int column = 0; column < kColumns; ++column) {
      const double left = 2.0 * column;
      const double top = 1.95 * row;
      words.push_back({"a", {left + 0.3, top, left + 1.7, top + 1.5}});
      if (column % 2 == 0) links.push_back({words.back().place, page_of(row, column)});
    }
    texts.push_back(add_read(&document, words));
  }
  for (int more = 0; more < 200'000; ++more) {
    const double between = 2.0 * (more % kColumns);
    links.push_back({{between - 0.2, 0, between + 0.2, kPointsHigh}});
  }
  for (int more = 0; more < 200'000; ++more) {
    links.push_back({{0, 0, kPointsWide, kPointsHigh}, kSecond});
  }
  const auto started = std::chrono::steady_clock::now();
  lend(links, &document);
  require_done_soon(std::chrono::steady_clock::now() - started, kPageOfManyLinksBudget,
                    "the page is done soon");
  for (int row = 0; row < kRows; ++row) {
    require_equal(texts[row]->spans_size(), kColumns, "every word has a link");
    for (int column = 0; column < kColumns; column += 2) {
      require_equal(texts[row]->spans(column).target().ref(),
                    "#/pages/" + page_of(row, column).substr(1), "its own");
      require_equal(texts[row]->spans(column + 1).hyperlink(), kSecond, "or that of the page");
    }
  }
}

// An address over some lines, and on its first line one link beside the other,
// each on less than a letter. Parting the line at every one of them would be 20
// billion looks.
void an_address_under_many_links_is_done_soon() {
  constexpr int kLinks = 200'000;
  const std::string address = "https://example.invalid/reports/of-the-members/and-of-all-others";
  const Piece read{address, {kLeft, kTop, kLeft + 0.4 * width_of(address), kTop + 3 * kLine}};
  const double wide = (read.place.right - read.place.left) / kLinks;
  std::vector<Link> links;
  for (int link = 0; link < kLinks; ++link) {
    const double left = kLeft + link * wide;
    links.push_back({{left, kTop, left + wide, kTop + kLine}, "#" + std::to_string(link)});
  }
  docv1::Document document = page_as_read();
  const docv1::TextItemBase* text = add_read(&document, {read});
  const auto started = std::chrono::steady_clock::now();
  lend(links, &document);
  require_done_soon(std::chrono::steady_clock::now() - started, kAddressUnderManyLinksBudget,
                    "the address is done soon");
  require_links(*text, {}, "none of them is its own");
}

// A paragraph that goes on over all pages of a book, each with a link. Going
// through all of it for each page would be 8 billion letters.
void a_text_over_many_pages_is_done_soon() {
  constexpr int kPages = 4000;
  docv1::Document document = page_as_read(kPages);
  std::string words;
  while (words.size() < 500) words += "word ";
  const Piece print = line(words + "last");
  std::string text;
  std::vector<Link> links;
  for (int page = 1; page <= kPages; ++page) {
    text += print.text + " ";
    links.push_back({under(print, "last"), "#" + std::to_string(page), page});
  }
  docv1::TextItemBase* base = add_words(&document, text);
  const int size = static_cast<int>(print.text.size());
  for (int page = 0; page < kPages; ++page) {
    const int start = page * (size + 1);
    add_place(base, print.place, start, start + size, page + 1);
  }
  const auto started = std::chrono::steady_clock::now();
  lend(links, &document);
  require_done_soon(std::chrono::steady_clock::now() - started, kTextOverManyPagesBudget,
                    "the text is done soon");
  require_equal(base->spans_size(), kPages, "every page has a link");
  for (int page = 1; page <= kPages; ++page) {
    const docv1::InlineSpan& span = base->spans(page - 1);
    require_equal(span.range().end(), page * (size + 1) - 1, "the last word of a page");
    require_equal(span.target().ref(), "#/pages/" + std::to_string(page), "its own link");
  }
}

}  // namespace

int main() {
  return run_test_main(
      "pdf links", "links stand on what they were put on",
      {a_link_goes_on_the_words_under_it, a_streamed_page_gets_the_same_links,
       what_is_linked_already_stays_as_it_is, equal_words_are_told_apart_by_their_place,
       parts_of_a_word_have_links_of_their_own, letters_are_not_equally_wide,
       an_accent_is_linked_with_its_letter, signs_have_links_like_words,
       words_with_one_target_have_one_link, the_smallest_link_over_a_word_counts,
       a_rectangle_may_miss_the_middle_by_a_hair, a_word_broken_over_two_lines_is_linked_as_one,
       a_page_in_larger_letters_has_no_broken_words,
       a_word_split_over_two_crooked_lines_is_in_both,
       a_lone_word_that_does_not_fit_in_a_line_is_broken,
       a_paragraph_in_one_box_is_linked_as_a_whole, some_lines_of_a_box_are_not_all_of_it,
       a_text_of_a_line_and_a_bit_may_have_two, the_lines_of_an_address_are_not_equally_long,
       links_around_an_address_are_not_on_it, the_link_of_an_address_can_come_in_pieces,
       a_page_with_a_million_links_on_its_addresses_gives_them_none,
       the_last_link_of_a_page_counts_like_the_others,
       an_address_with_two_targets_has_no_link,
       a_word_in_a_narrow_column_is_on_all_its_lines, a_line_is_as_high_on_a_page_of_any_shape,
       letters_without_a_place_stand_between_their_neighbours,
       a_list_marker_does_not_shift_the_links, a_list_marker_has_its_room_in_the_line,
       the_places_of_a_text_come_in_any_order, letters_without_spaces_are_linked_one_by_one,
       words_from_right_to_left_are_linked_where_they_stand,
       a_cell_is_linked_when_its_words_are_certain,
       a_high_link_on_one_line_of_a_cell_is_not_on_the_others, a_cell_may_be_wider_than_its_words,
       a_raised_number_behind_a_lone_word_has_its_own_link,
       a_raised_number_may_be_above_the_middle_of_its_line,
       a_link_on_a_line_is_not_on_the_large_letters_under_it,
       a_raised_number_is_in_the_nearest_line_under_it, every_copy_of_a_cell_has_its_links,
       a_text_that_is_one_link_says_so, a_picture_has_the_link_over_its_middle,
       a_link_stays_on_its_page, a_link_goes_on_over_a_page_break,
       a_paragraph_joined_over_a_hyphen_has_its_links,
       a_rejoined_hyphen_does_not_shift_the_links, links_turn_with_their_page,
       a_page_read_off_the_file_is_not_turned, a_page_without_a_size_is_measured_like_the_other,
       what_nobody_can_place_gets_no_link,
       a_page_of_many_links_is_done_soon, an_address_under_many_links_is_done_soon,
       a_text_over_many_pages_is_done_soon});
}
