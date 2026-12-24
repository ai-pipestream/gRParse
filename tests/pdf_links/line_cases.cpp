// Links on words that go over lines, and on texts that come with all of their
// lines in one box.

#include "cases.h"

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

}  // namespace pdf_links_test
