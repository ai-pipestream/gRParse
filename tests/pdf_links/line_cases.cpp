// Links on words that go over lines, and on texts that come with all of their
// lines in one box.

#include "cases.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/document_geometry.h"
#include "support/check.h"
#include "support/linked_page.h"

namespace pdf_links_test {

namespace docv1 = ai::pipestream::document::v1;

using namespace grparse_test;
using namespace grparse_test::linked_page;

namespace {

// The place of a word whose line is printed twice as large.
Place twice_as_large(Place place) {
  place.left = kLeft + 2 * (place.left - kLeft);
  place.right = kLeft + 2 * (place.right - kLeft);
  place.bottom = place.top + 2 * kLine;
  return place;
}

// The place of a word whose line is printed in letters less than half as wide.
Place narrow(Place place) {
  place.left = kLeft + 0.45 * (place.left - kLeft);
  place.right = kLeft + 0.45 * (place.right - kLeft);
  return place;
}

}  // namespace

// An address broken over two lines comes as one word, in a box around both.
void a_word_broken_over_two_lines_is_linked_as_one() {
  constexpr double kRight = 400;
  const Piece before = line("The data are in", kTop);
  const Piece after = line("since May", kTop + kLine, 200);
  std::vector<Piece> pieces = words_of(before);
  const std::string address = "https://example.invalid/data";
  pieces.push_back({address, {kLeft, kTop, kRight, kTop + 2 * kLine}});
  for (const Piece& word : words_of(after)) pieces.push_back(word);
  const Link first{{kRight - 10, kTop + 2, kRight, kTop + kLine - 2}};
  const Link second{{kLeft, kTop + kLine + 2, 180, kTop + 2 * kLine - 2}};
  for (const std::vector<Link>& links :
       {std::vector{first, second}, std::vector{first}, std::vector{second}}) {
    require_lent(pieces, links, {address + " -> " + kFirst}, "the address has the link");
  }
  require_lent(pieces, {{under(before, "in")}, {under(after, "since")}},
               {"in -> " + kFirst, "since -> " + kFirst}, "the words around it have theirs");
  require_lent(pieces, {{under(before, "in")}, first, second},
               {"in " + address + " -> " + kFirst}, "one link from the word before it on");
  require_lent(pieces, {{under(before, "in")}, first, {second.place, kSecond}},
               {"in -> " + kFirst}, "two links on it, and nobody says where one ends");

  Piece large = line("Chapter3");
  const Place number = under(large, "3");
  large.place.bottom += 0.4 * kLine;
  require_lent({large, line("The data", kTop, 200), line("and more", kTop, 300)}, {{number}},
               {"3 -> " + kFirst}, "a word in larger letters is not broken");

  const Piece print = line("See Annex7 to the report");
  std::vector<Piece> narrow_words = words_of(print);
  for (Piece& word : narrow_words) word.place = narrow(word.place);
  require_lent(narrow_words, {{narrow(under(print, "7"))}}, {"7 -> " + kFirst},
               "a word is no higher than those beside it");

  // A line of a title is twice as high, and has several words.
  const Piece title = line("Annual Report 2024 Download");
  const std::vector<Piece> page = {{title.text, twice_as_large(title.place)},
                                   line("All figures", kTop + 3 * kLine),
                                   line("are in euros", kTop + 4 * kLine)};
  for (const std::string word : {"Annual Report", "2024", "Download"}) {
    require_lent(page, {{twice_as_large(under(title, word))}}, {word + " -> " + kFirst},
                 "a line in larger letters");
  }
}

// How high a line is, each page says for itself.
void a_page_in_larger_letters_has_no_broken_words() {
  const Piece small = line("See the list of all annexes in");
  const Piece large = line("Annex7 to the report");
  docv1::Document document = page_as_read(2);
  docv1::TextItemBase* base = add_words(&document, small.text + " " + large.text);
  int start = 0;
  for (const auto& [page, print] : {std::pair{1, small}, {2, large}}) {
    for (const Piece& word : words_of(print)) {
      const int end = start + static_cast<int>(word.text.size());
      add_place(base, page == 1 ? word.place : twice_as_large(word.place), start, end, page);
      start = end + 1;
    }
  }
  lend({{under(small, "list"), kSecond}, {twice_as_large(under(large, "7")), kFirst, 2}},
       &document);
  require_links(*base, {"list -> " + kSecond, "7 -> " + kFirst}, "a number in larger letters");
}

// When a page was fed in askew, the box of a line is higher than the line. Those
// of two lines share half of it. A word that goes on in the second line is in
// two places all the same.
void a_word_split_over_two_crooked_lines_is_in_both() {
  Piece above = line("Whoever has a question about the reading list may look closely at the exam");
  Piece below = line("ple below, which the members of the group had put on the list in May",
                     kTop + kLine);
  const std::vector<Link> links = {{under(above, "exam")}, {under(below, "ple")}};
  docv1::Document document = page_as_read();
  docv1::TextItemBase* base = add_words(&document, above.text + below.text);
  const int split = static_cast<int>(above.text.size());
  const int end = split + static_cast<int>(below.text.size());
  above.place.bottom += kLine;
  below.place.bottom += kLine;
  add_place(base, above.place, 0, split);
  add_place(base, below.place, split, end);
  lend({{{links[0].place.left, kTop, links[0].place.right, above.place.bottom}},
        {{links[1].place.left, kTop + kLine, links[1].place.right, below.place.bottom}}},
       &document);
  require_links(*base, {"example -> " + kFirst}, "both parts of the word");
}

// A text of one word has no other piece that shows how high a line is. But a
// word with more letters than one line of its box has room for is broken, and
// then each of its lines has a link.
void a_lone_word_that_does_not_fit_in_a_line_is_broken() {
  constexpr double kRight = 492;
  const std::string address =
      "https://example.invalid/reports/2024/the-state-of-our-rivers-and-lakes-in-the-north.html";
  const Piece word{address, {kLeft, kTop + 1, kRight, kTop + 2 * kLine - 1}};
  const std::vector<std::string> whole = {address + " -> " + kFirst};
  // The links end where the first line does or a little above it.
  for (const double higher : {0.0, 2.0}) {
    const double top = kTop - higher;
    const Link first{{kLeft + 60, top, kRight, top + kLine}};
    const Link indented{{250, top, kRight, top + kLine}};
    const Link last{{kLeft, top + kLine, 90, top + 2 * kLine}};
    const Link wide{{kLeft, top + kLine, 380, top + 2 * kLine}};
    const Piece number{"4", {kLeft - 8, kTop, kLeft - 4, kTop + 0.6 * kLine}};
    const Piece bracket{"5", {kRight + 4, kTop + kLine, kRight + 8, kTop + 1.6 * kLine}};
    for (const Link& at_end : {first, indented}) {
      for (const Link& at_start : {last, wide}) {
        require_lent(std::vector{word}, {at_end, at_start}, whole, "the address has the link");
        require_lent(std::vector{Piece{" " + address + " ", word.place}}, {at_end, at_start}, whole,
                     "spaces around it");
        require_lent({number, word}, {at_end, at_start}, whole, "a small number before it");
        require_lent({word, bracket}, {at_end, {at_start.place, kSecond}, {bracket.place, kThird}},
                     {"5 -> " + kThird}, "two links on it, and nobody says where one ends");
      }
    }
    for (const Link& link : {first, indented, last, wide}) {
      require_lent(std::vector{word}, {link}, {},
                   "a link on one line alone, and nobody says on which letters");
    }
    require_lent(std::vector{word}, {{{kLeft, top, kRight, top + 2 * kLine}}}, whole,
                 "one link around both lines");
  }

  Piece heading = line("Introduction1");
  heading.place.bottom += 1;
  Place raised = under(heading, "1");
  raised.bottom = raised.top + 0.55 * (kLine + 1);
  require_lent(std::vector{heading}, {{raised}}, {"1 -> " + kFirst},
               "a raised number has its own link");
  require_lent(std::vector{heading}, {{under(heading, "1")}}, {"1 -> " + kFirst},
               "or one of the whole line");
  Piece high = heading;
  high.place.bottom = high.place.top + 1.75 * kLine;
  require_lent(std::vector{high}, {{under(high, "1")}}, {"1 -> " + kFirst},
               "a word in a box that is higher than its line");
  Place low = under(heading, "Introduction");
  low.top += 0.2 * kLine;
  low.bottom -= 0.2 * kLine;
  require_lent(std::vector{heading}, {{low}}, {"Introduction -> " + kFirst},
               "a low link in the middle is on what it covers");
  const Place beside{heading.place.right - 2, kTop, heading.place.right + 60, kTop + kLine};
  require_lent(std::vector{heading}, {{beside}}, {}, "the link of the words after it");
  for (const double lower : {-0.65, 0.65}) {
    const double top = kTop + lower * kLine;
    const Place other_line{kLeft, top, heading.place.right, top + kLine};
    require_lent(std::vector{heading}, {{other_line}}, {}, "a link that reaches into its line");
  }

  // The halves of a word in two columns, with one box around both.
  const Piece columns{"ferric-NOM", {kLeft, kTop, kRight, kTop + 40 * kLine}};
  const Place other_words{kLeft + 20, kTop + 9.5 * kLine, kRight + 50, kTop + 10.5 * kLine};
  require_lent(std::vector{columns}, {{other_words}}, {}, "a line of forty is another text's");
}

// Some readers give a paragraph with all of its lines in one box. On which of
// its words a link is, nothing says then, unless it is around all of them.
void a_paragraph_in_one_box_is_linked_as_a_whole() {
  const auto require_whole_only = [](const Piece& text, const std::vector<Place>& inside) {
    const Place& box = text.place;
    require_lent(std::vector{text}, {{{box.left - 1, box.top - 1, box.right + 1, box.bottom + 1}}},
                 {text.text + " -> " + kFirst}, "a link around all of the lines");
    for (const Place& place : inside) {
      require_lent(std::vector{text}, {{place}}, {}, "a link on some of the words");
    }
    std::vector<Link> all;
    for (const Place& place : inside) all.push_back({place});
    require_lent(std::vector{text}, all, {}, "links on some of the words with one target");
  };
  const auto lines = [](double left, double right, int from, int to) {
    return Place{left, kTop + from * kLine, right, kTop + to * kLine};
  };

  require_whole_only({"The committee met in spring and read all of the notes, see the guide for "
                      "what it decided there, and in the autumn it met again for the last time.",
                      lines(kLeft, 330, 0, 3)},
                     {lines(246, 274, 1, 2), lines(kLeft, 330, 0, 1), lines(kLeft, 330, 1, 2),
                      lines(kLeft, 330, 2, 3), lines(kLeft, 200, 0, 3), lines(200, 330, 0, 3)});
  // A link that goes on in the second of two lines is not on all of them.
  require_whole_only({"The members keep all of their notes and minutes in the shared folder",
                      lines(kLeft, 330, 0, 2)},
                     {lines(290, 330, 0, 1), lines(kLeft, 130, 1, 2)});
  // "Everybody who works here can read the report on the rivers and lakes of the
  // north" in Chinese, without a space.
  require_whole_only({"\u6bcf\u4e2a\u5728\u8fd9\u91cc\u5de5\u4f5c\u7684"
                      "\u4eba\u90fd\u53ef\u4ee5\u9605\u8bfb\u6709\u5173"
                      "\u5317\u65b9\u6cb3\u6d41\u548c\u6e56\u6cca\u7684\u62a5\u544a",
                      lines(kLeft, kLeft + 14 * kLine, 0, 2)},
                     {lines(kLeft + 9 * kLine, kLeft + 14 * kLine, 0, 1),
                      lines(kLeft, kLeft + 5 * kLine, 1, 2)});
  // A text without a word.
  const Piece blank{"   ", lines(kLeft, kLeft + 2, 0, 1)};
  require_lent(std::vector{blank}, {{blank.place}}, {}, "only spaces");
  // One line that goes up the side of the page.
  require_whole_only({"Downloaded from example.invalid in May", {20, 200, 20 + kLine, 420}},
                     {{20, 200, 20 + kLine, 300}, {20, 320, 20 + kLine, 420}});

  // A paragraph that goes on in the next column is in two boxes.
  const Piece left{"The committee met in spring and read all of the notes of the members",
                   lines(kLeft, 250, 0, 3)};
  const Piece right{"and in the autumn it met again to look at the rest of them once more",
                    lines(320, 498, 0, 3)};
  require_lent({left, right}, {{left.place}}, {left.text + " -> " + kFirst}, "one of two boxes");
}

// However many lines a box has, one rectangle around some of them is not on the
// whole text. The same goes for a word that is so long.
void some_lines_of_a_box_are_not_all_of_it() {
  constexpr double kColumn = 260;
  const std::vector<std::string> words = {"The",  "members", "met",   "in",  "spring", "and",
                                          "read", "all",     "of",    "the", "notes,", "see",
                                          "the",  "guide",   "for",   "what", "they",  "said"};
  for (const std::string between : {" ", "-"}) {
    for (int lines = 3; lines <= 10; ++lines) {
      Piece text{"", {kLeft, kTop, kLeft, kTop + lines * kLine}};
      double end = kLeft;
      for (int line = 1, word = 0; line < lines || end < kLeft + kColumn / 2; ++word) {
        const std::string next = words[word % words.size()] + between;
        if (end + width_of(next) > kLeft + kColumn) {
          ++line;
          end = kLeft;
        }
        end += width_of(next);
        text.text += next;
        text.place.right = std::max(text.place.right, end);
      }
      text.text.pop_back();
      for (int from = 0; from < lines; ++from) {
        for (int to = from + 1; to <= lines; ++to) {
          const Place some{kLeft, kTop + from * kLine, text.place.right, kTop + to * kLine};
          std::vector<std::string> expected;
          if (to - from == lines) expected.push_back(text.text + " -> " + kFirst);
          require_lent(std::vector{text}, {{some}}, expected,
                       std::to_string(to - from) + " of " + std::to_string(lines) + " lines");
        }
      }
    }
  }
}

// Two lines close to each other, the second of them short, have a few more
// letters than one line has room for. A low link on one of them is not on the
// words that would stand there in a single line.
void a_text_of_a_line_and_a_bit_may_have_two() {
  const Piece above = line("The members met in spring and read all of the notes");
  const Piece below = line("of the last year", kTop + kLine);
  Piece read{above.text + " " + below.text, above.place};
  read.place.bottom = kTop + 1.72 * kLine;
  for (const auto& [on, words] : {std::pair{above, "notes"}, {above, "The"}, {below, "of"},
                                  {below, "year"}}) {
    Place low = under(on, words);
    low.bottom = low.top + 0.72 * kLine;
    require_lent(std::vector{read}, {{low}}, {}, "a link on a word of one of the lines");
  }
}

// An address by itself is broken where the line is full, or where it has a sign.
// It can begin behind other words, and its lines can be centred. Then a link that
// is on its first line and on its last has all of it.
void the_lines_of_an_address_are_not_equally_long() {
  constexpr double kColumn = 240;
  const std::string address =
      "https://example.invalid/reports/2024/the-state-of-our-rivers-and-lakes-in-the-north-and-"
      "in-the-south/tables-and-maps-of-all-the-places-that-were-visited-in-the-last-ten-years.html";
  // From where to where each line goes, in shares of the column.
  const std::vector<std::vector<std::pair<double, double>>> broken = {
      {{0, 1}, {0, 0.1}},
      {{0, 0.6}, {0, 1}},
      {{0, 0.6}, {0, 1}, {0, 0.2}},
      {{0, 0.7}, {0, 0.9}, {0, 1}, {0, 0.6}},
      {{0.7, 1}, {0, 1}},
      {{0.9, 1}, {0, 1}, {0, 0.3}},
      {{0, 1}, {0.3, 0.7}},
      {{0.2, 0.8}, {0, 1}, {0.4, 0.6}},
      {{0, 0.2}, {0, 1}},
      {{0.55, 0.9}, {0, 1}},
      {{0, 1}, {0.7, 0.9}},
      {{0.1, 0.4}, {0.3, 0.9}, {0, 1}},
      {{0, 0.35}, {0, 1}, {0.1, 0.2}},
  };
  for (const auto& lines : broken) {
    const double high = static_cast<double>(lines.size()) * kLine;
    Piece read{"", {kLeft, kTop, kLeft + kColumn, kTop + high}};
    std::vector<Link> links;
    double width = 0;
    for (const auto& [from, to] : lines) {
      const double top = kTop + static_cast<double>(links.size()) * kLine;
      links.push_back({{kLeft + from * kColumn, top, kLeft + to * kColumn, top + kLine}});
      width += (to - from) * kColumn;
    }
    while (width_of(read.text) < width) read.text = address.substr(0, read.text.size() + 1);
    const std::vector<std::string> whole = {read.text + " -> " + kFirst};
    const std::string what = " on an address over " + std::to_string(lines.size()) + " lines";
    require_lent(std::vector{read}, links, whole, "a link on each line" + what);
    // Some are drawn around the small letters alone.
    std::vector<Link> low = links;
    for (Link& link : low) {
      link.place.top += 0.3 * kLine;
      link.place.bottom -= 0.2 * kLine;
    }
    require_lent(std::vector{read}, low, whole, "a low link on each line" + what);
    for (const Link& alone : links) {
      require_lent(std::vector{read}, {alone}, {}, "a link on one line" + what);
    }
    std::vector<Link> two_targets = links;
    two_targets.back().to = kSecond;
    require_lent(std::vector{read}, two_targets, {}, "links that lead to two places" + what);
    // The number of a note stands where the longest of the first lines end.
    std::vector<Link> with_a_note = links;
    const double end = read.place.right;
    with_a_note.push_back({{end - 5, kTop, end, kTop + 0.6 * kLine}, kSecond});
    if (lines.front() == std::pair{0.0, 1.0}) {
      require_lent(std::vector{read}, with_a_note, whole, "a link of a note beside those" + what);
    }
  }
}

// How high a line is next to its letters does not depend on the page, only the
// shares of its sides do.
void a_line_is_as_high_on_a_page_of_any_shape() {
  const Piece one_line = line("see www.example.invalid/map1 for it");
  const std::string words = "example.invalid/map1";
  Piece two_lines = line("https://www.example.invalid/reports/of-all-years/maps");
  const double end = kLeft + 0.55 * width_of(two_lines.text);
  two_lines.place.right = end;
  two_lines.place.bottom = kTop + 2 * kLine;
  const Link first{{kLeft, kTop, end, kTop + kLine}};
  const Link last{{kLeft, kTop + kLine, end - 20, kTop + 2 * kLine}};
  const std::vector<std::string> whole = {two_lines.text + " -> " + kFirst};
  for (const auto& [wide, high] : {std::pair{960.0, 540.0}, {500.0, 2000.0}}) {
    const auto require_on_this_page = [&, wide, high](const Piece& read,
                                                      const std::vector<Link>& links,
                                                      const std::vector<std::string>& expected) {
      docv1::Document document = page_as_read(1, wide, high);
      const docv1::TextItemBase* text = add_read(&document, {read});
      const docv1::TableCell& cell = add_one_cell(&document, read)->table_cells(0);
      lend(links, &document, wide, high);
      const std::string what = " on a page of " + std::to_string(wide / high) + " to 1";
      require_links(*text, expected, "a text" + what);
      require_links(cell, expected, "a cell" + what);
    };
    require_on_this_page(one_line, {{under(one_line, words)}}, {words + " -> " + kFirst});
    require_on_this_page(two_lines, {first, last}, whole);
    require_on_this_page(two_lines, {first}, {});
    require_on_this_page(two_lines, {last}, {});
  }
}

}  // namespace pdf_links_test
