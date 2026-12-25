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

// The first letters of a long address, so many that they take this room.
std::string address_of(double width) {
  const std::string address =
      "https://example.invalid/reports/2024/the-state-of-our-rivers-and-lakes-in-the-north-and-"
      "in-the-south/tables-and-maps-of-all-the-places-that-were-visited-in-the-last-ten-years.html";
  std::string start;
  while (width_of(start) < width) start = address.substr(0, start.size() + 1);
  return start;
}

// The lines of a box, all of one height.
std::vector<Place> lines_of(const Place& box, int count) {
  const double high = (box.bottom - box.top) / count;
  std::vector<Place> lines;
  for (int at = 0; at < count; ++at) {
    lines.push_back({box.left, box.top + at * high, box.right, box.top + (at + 1) * high});
  }
  return lines;
}

std::vector<Link> links_to(const std::string& target, const std::vector<Place>& places) {
  std::vector<Link> links;
  for (const Place& place : places) links.push_back({place, target});
  return links;
}

// Checks a text by itself and a table cell that says the same.
void require_in_both(const Piece& read, const std::vector<Link>& links,
                     const std::vector<std::string>& expected, const std::string& what) {
  require_lent(std::vector{read}, links, expected, what + ", in a text");
  docv1::Document document = page_as_read();
  const docv1::TableCell& cell = add_one_cell(&document, read)->table_cells(0);
  lend(links, &document);
  require_links(cell, expected, what + ", in a cell");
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
      // A single narrow letter is left for the last line, or for the first.
      {{0, 1}, {0, 0.012}},
      {{0, 1}, {0.4, 0.412}},
      {{0.988, 1}, {0, 1}, {0, 0.5}},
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
    read.text = address_of(width);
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
    // Some go on to the margin of the page, whatever the line has.
    std::vector<Link> to_the_margin = links;
    for (Link& link : to_the_margin) {
      link.place.left = kLeft - 10;
      link.place.right = kPointsWide - 10;
    }
    require_lent(std::vector{read}, to_the_margin, whole, "a wide link on each line" + what);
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

// What stands around an address can reach into its box, which is often read a
// little too wide. The links there are not on the address, whether that has some
// of its own or none.
void links_around_an_address_are_not_on_it() {
  constexpr double kRight = kLeft + 120;
  for (int lines = 2; lines <= 5; ++lines) {
    const double bottom = kTop + lines * kLine;
    const Place print{kLeft, kTop, kRight, bottom};
    std::vector<Place> printed = lines_of(print, lines);
    const double end = kRight - 48;
    printed.back().right = end;
    const std::string address = address_of((lines - 0.4) * (kRight - kLeft));
    const std::vector<std::string> whole = {address + " -> " + kFirst};

    // A link is often drawn a little wider than its words.
    const Place to_its_right{kRight - 2, kTop, kRight + 120, bottom};
    const Place to_its_left{kLeft - 60, kTop, kLeft + 2, bottom};
    // As high as the lines above and below it, and six tenths of a line into it.
    const auto above_and_below = [bottom](double left, double right) {
      return std::vector<Place>{{left, kTop - 1.6 * kLine, right, kTop + 0.6 * kLine},
                                {left, bottom - 0.6 * kLine, right, bottom + 1.6 * kLine}};
    };
    // A mark or a number stands by itself behind each line, or in front of it.
    const std::vector<Place> behind = lines_of({kRight - 2, kTop, kRight + 10, bottom}, lines);
    std::vector<Place> at_both_ends = lines_of({kLeft - 10, kTop, kLeft + 2, bottom}, lines);
    at_both_ends.insert(at_both_ends.end(), behind.begin(), behind.end());
    std::vector<std::pair<std::string, std::vector<Place>>> around = {
        {"a mark behind each line", lines_of({kRight - 2, kTop, kRight + 6, bottom}, lines)},
        {"a number behind each line", behind},
        {"a number at both ends of each line", at_both_ends},
        {"the text to its right", {to_its_right}},
        {"the lines of the text to its right", lines_of(to_its_right, lines)},
        {"the text to its left", {to_its_left}},
        {"the lines of the text to its left", lines_of(to_its_left, lines)},
        {"the lines above and below it", above_and_below(kLeft, kRight)},
        {"a word of each of those", above_and_below(kLeft + 50, kLeft + 80)},
        {"a picture under its left third", {{kLeft - 40, kTop - 30, kLeft + 40, bottom + 30}}},
        {"a picture under its right third", {{kRight - 40, kTop - 30, kRight + 90, bottom + 30}}}};
    std::vector<Place> all;
    for (const auto& [what, places] : around) all.insert(all.end(), places.begin(), places.end());
    around.push_back({"all of these", all});
    around.push_back({"the number of one note behind two of its lines",
                      {{kRight - 6, kTop, kRight + 2, kTop + 0.6 * kLine},
                       {end, bottom - kLine, end + 8, bottom - 0.4 * kLine}}});
    around.push_back({"the number of one note in front of two of its lines",
                      {{kLeft - 2, kTop, kLeft + 6, kTop + 0.6 * kLine},
                       {kLeft - 2, bottom - kLine, kLeft + 6, bottom - 0.4 * kLine}}});
    for (const double too_wide : {0.0, 1.5, 5.0}) {
      const Piece read{address, {kLeft - too_wide, kTop, kRight + too_wide, bottom}};
      const std::string of = " of " + std::to_string(lines) + " lines";
      for (const auto& [what, places] : around) {
        const std::vector<Link> others = links_to(kSecond, places);
        require_in_both(read, others, {}, "only " + what + of);
        for (std::vector<Link> links : {links_to(kFirst, {print}), links_to(kFirst, printed)}) {
          links.insert(links.begin(), others.begin(), others.end());
          require_in_both(read, links, whole, "links of its own and " + what + of);
        }
      }
      const double middle = (kLeft + kRight) / 2;
      require_in_both(read, {{{middle - 6, kTop - 30, middle + 6, bottom + 30}}}, {},
                      "a narrow link over all" + of);
      require_in_both(read,
                      {{{kRight - 18, kTop, kRight + 3, kTop + 0.6 * kLine}},
                       {{end, bottom - kLine, end + 18, bottom - 0.4 * kLine}}},
                      {}, "only a list of notes behind two" + of);
      std::vector<Link> on_a_wide_one = links_to(kFirst, lines_of(print, lines));
      on_a_wide_one.push_back(
          {{kLeft - 9, bottom - 1.3 * kLine, kRight + 9, bottom + 0.3 * kLine}, kSecond});
      require_in_both(read, on_a_wide_one, whole, "a wider link behind the last" + of);

      // One around it and more is behind its own, and is its link when it has none.
      const Link larger{{kLeft - 40, kTop - 30, kRight + 90, bottom + 30}, kSecond};
      require_in_both(read, {larger}, {address + " -> " + kSecond}, "a larger link" + of);
      for (std::vector<Link> links : {links_to(kFirst, {print}), links_to(kFirst, printed)}) {
        links.insert(links.begin(), larger);
        require_in_both(read, links, whole, "links of its own in front of a larger one" + of);
      }
    }
  }
  // In a narrow column the number of a note takes more of its line.
  const Piece narrow{address_of(80), {kLeft, kTop, kLeft + 50, kTop + 2 * kLine}};
  std::vector<Link> links = {{{kLeft + 40, kTop, kLeft + 50, kTop + 0.6 * kLine}, kSecond}};
  for (const Place& line : lines_of(narrow.place, 2)) links.push_back({line});
  require_in_both(narrow, links, {narrow.text + " -> " + kFirst},
                  "the number of a note on a narrow address");
}

// A writer can cut the link of an address in pieces, one for each letter, and
// there can be slivers of other links on its lines. However many they are, what
// they cover together counts.
void the_link_of_an_address_can_come_in_pieces() {
  constexpr double kWide = 120;
  for (int lines = 2; lines <= 5; ++lines) {
    const Piece read{address_of((lines - 0.4) * kWide),
                     {kLeft, kTop, kLeft + kWide, kTop + lines * kLine}};
    const std::vector<std::string> whole = {read.text + " -> " + kFirst};
    const std::string on_each = " on each of " + std::to_string(lines) + " lines";
    const std::vector<Place> printed = lines_of(read.place, lines);
    const auto in_parts = [&printed](int parts, double wide, const std::string& to) {
      std::vector<Link> links;
      for (const Place& line : printed) {
        for (int at = 0; at < parts; ++at) {
          const double left = kLeft + kWide * at / parts;
          links.push_back({{left, line.top, left + wide, line.bottom}, to});
        }
      }
      return links;
    };
    for (const int parts : {48, 300}) {
      require_in_both(read, in_parts(parts, kWide / parts, kFirst), whole,
                      std::to_string(parts) + " pieces of its link" + on_each);
    }
    const auto with_slivers = [&](int slivers, double wide) {
      std::vector<Link> links = in_parts(slivers, wide, kSecond);
      for (const Place& line : printed) links.push_back({line});
      return links;
    };
    for (const auto& [slivers, wide] : {std::pair{8, 0.4}, {64, 0.1}, {64, 0.2}, {300, 0.04}}) {
      require_in_both(read, with_slivers(slivers, wide), whole,
                      std::to_string(slivers) + " slivers of another link" + on_each);
    }
    require_in_both(read, with_slivers(64, 0.4), {}, "slivers that have a fifth" + on_each);
    // The smaller of two links lies on top. A fifth of the word has to be left of the
    // other, and here it is 26 or 21 points of 120.
    for (const auto& [right, expected] : {std::pair{80, whole}, {75, {}}}) {
      std::vector<Link> links;
      for (const Place& line : printed) {
        links.push_back({{kLeft + 40, line.top, kLeft + 54, line.bottom}, kSecond});
        links.push_back({{kLeft + 45, line.top, kLeft + right, line.bottom}});
      }
      require_in_both(read, links, expected,
                      "a link up to " + std::to_string(right) + " under another" + on_each);
    }
  }
}

namespace {

// A page with addresses in four columns, a link on each of their lines, and a word that
// has one as well.
struct PageOfAddresses {
  static constexpr double kWide = 120;
  static constexpr int kLines = 5;

  explicit PageOfAddresses(int count) : document(page_as_read()) {
    links = {{word.place}};
    words = add_read(&document, {word});
    for (int at = 0; at < count; ++at) {
      const double left = kLeft + 125.0 * (at % 4);
      const double top = kTop + 65.0 * (at / 4);
      const Piece read{address, {left, top, left + kWide, top + kLines * kLine}};
      addresses.push_back(add_read(&document, {read}));
      for (const Place& line : lines_of(read.place, kLines)) {
        lines.push_back(line);
        links.push_back({line});
      }
    }
  }

  // Lends the links, and checks that the word has its own and the addresses have
  // theirs or none.
  void lend_and_check(bool has_link, const std::string& under) {
    lend(links, &document);
    require_links(*words, {word.text + " -> " + kFirst}, "a word" + under);
    std::vector<std::string> expected;
    if (has_link) expected.push_back(address + " -> " + kFirst);
    for (const docv1::TextItemBase* read : addresses) {
      require_links(*read, expected, "one of the addresses" + under);
    }
  }

  const std::string address = address_of((kLines - 0.4) * kWide);
  const Piece word{"Contents", {kLeft, 40, kLeft + 45, 40 + kLine}};
  docv1::Document document;
  const docv1::TextItemBase* words = nullptr;
  std::vector<const docv1::TextItemBase*> addresses;
  std::vector<Place> lines;
  std::vector<Link> links;
};

}  // namespace

// The addresses of a page count every link on their lines. Only links that lie on very
// many lines make that slow: more than a million in all, and eight more for each link of
// the page. The addresses have no link then, and no wrong one. The words of the page have
// theirs.
void a_page_with_a_million_links_on_its_addresses_gives_them_none() {
  // How many slivers of other links are on each line, and how many links on all.
  struct Case {
    int slivers;
    int over_all;
    bool has_link;
  };
  for (const auto& [slivers, over_all, has_link] :
       {Case{0, 2'000, true}, Case{0, 5'000, false}, Case{2'500, 0, true}}) {
    PageOfAddresses page(40);
    for (const Place& line : page.lines) {
      for (int sliver = 0; sliver < slivers; ++sliver) {
        const double from = line.left + (line.right - line.left) * sliver / slivers;
        const double to = from + 0.004;
        page.links.push_back(
            {{from, line.top - kLine / 2, to, line.bottom + kLine / 2}, kSecond});
      }
    }
    page.links.insert(page.links.end(), over_all, {{1, 1, 611, 791}, kSecond});
    page.lend_and_check(has_link, ", with " + std::to_string(slivers) +
                                      " slivers on each line and " + std::to_string(over_all) +
                                      " links over all");
  }
}

// The largest link of a page comes last and counts like those before it. So where it is
// the one too many, it makes no difference that a still larger one follows, on a part of
// the page without addresses.
void the_last_link_of_a_page_counts_like_the_others() {
  const auto have_links = [](int over_all, bool one_follows) {
    PageOfAddresses page(20);
    page.links.insert(page.links.end(), over_all, {{1, 90, 611, 430}, kSecond});
    if (one_follows) page.links.push_back({{1, 431, 611, 791}, kSecond});
    lend(page.links, &page.document);
    return !links_of(*page.addresses.front()).empty();
  };
  constexpr int kFew = 7'500;
  constexpr int kMany = 7'600;
  require(have_links(kFew, false), "few links leave an address its own");
  require(!have_links(kMany, false), "many links leave an address none");
  // The first number of links that is too many.
  int most = kMany;
  for (int less = kFew; most - less > 1;) {
    const int middle = less + (most - less) / 2;
    (have_links(middle, false) ? less : most) = middle;
  }
  for (const int over_all : {most - 1, most}) {
    require(have_links(over_all, true) == have_links(over_all, false),
            "one more link beside the addresses changes nothing for them at " +
                std::to_string(over_all));
  }
}

// Links that lead to two places are on an address, and nobody says which of its
// letters have which.
void an_address_with_two_targets_has_no_link() {
  constexpr double kRight = kLeft + 180;
  constexpr double kMiddle = kLeft + 90;
  for (int lines = 2; lines <= 4; ++lines) {
    const Piece read{address_of((lines - 0.4) * (kRight - kLeft)),
                     {kLeft, kTop, kRight, kTop + lines * kLine}};
    const std::vector<Link> on_each = links_to(kFirst, lines_of(read.place, lines));
    const std::string over = " over " + std::to_string(lines) + " lines";

    // The second is on a word or two, which is more than the number of a note.
    for (const int part : {70, 36}) {
      const double behind = kRight - part;
      const std::string how = over + ", the second " + std::to_string(part) + " wide";
      std::vector<Link> links = on_each;
      links.front().place.right = behind;
      links.push_back({{behind, kTop, kRight, kTop + kLine}, kSecond});
      require_in_both(read, links, {}, "two links on the first line" + how);
      links = on_each;
      links.back().place.right = behind;
      links.push_back({{behind, read.place.bottom - kLine, kRight, read.place.bottom}, kSecond});
      require_in_both(read, links, {}, "two links on the last line" + how);
    }
    require_in_both(read,
                    {{{kLeft, kTop, kMiddle, read.place.bottom}},
                     {{kMiddle, kTop, kRight, read.place.bottom}, kSecond}},
                    {}, "two links side by side" + over);
    // On each line the second has more than what stands beside an address has there,
    // behind the first or at both ends of it.
    for (const auto& [before, behind] : {std::pair{0, 36}, {0, 24}, {18, 18}}) {
      std::vector<Link> links = on_each;
      for (const Link& line : on_each) {
        const auto [left, top, right, bottom] = line.place;
        if (before > 0) links.push_back({{left, top, left + before, bottom}, kSecond});
        links.push_back({{right - behind, top, right, bottom}, kSecond});
      }
      require_in_both(read, links, {},
                      "a second link on each line" + over + ", " + std::to_string(before) +
                          " and " + std::to_string(behind) + " wide");
    }
    for (size_t other = 0; other < on_each.size(); ++other) {
      std::vector<Link> links = on_each;
      links[other].to = kSecond;
      require_in_both(read, links, {}, "one line that leads elsewhere" + over);
    }
  }
}

// A narrow column leaves two letters of a word to a line, and a box can be read
// without a width. The word does not have more lines for it than letters.
void a_word_in_a_narrow_column_is_on_all_its_lines() {
  constexpr double kBottom = kTop + 4 * kLine;
  const std::string word = "rainfall";
  const std::vector<std::string> whole = {word + " -> " + kFirst};
  const Piece read{word, {kLeft, kTop, kLeft + 10, kBottom}};
  const std::vector<Place> lines = lines_of(read.place, 4);
  require_in_both(read, links_to(kFirst, lines), whole, "a link on each line of a word");
  require_in_both(read, links_to(kFirst, {lines[1], lines[2]}), {},
                  "a link on the lines between the first and the last");
  for (const double wide : {0.0, 1e-12}) {
    require_in_both({word, {kLeft, kTop, kLeft + wide, kBottom}},
                    {{{kLeft - 5, kTop, kLeft + 5, kBottom}}}, whole,
                    "a link around a box without a width");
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
