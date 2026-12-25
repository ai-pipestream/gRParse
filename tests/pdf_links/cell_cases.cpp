// Links on the cells of tables. A cell does not say how many lines it has.

#include "cases.h"

#include <string>
#include <utility>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "support/check.h"
#include "support/document_builder.h"
#include "support/linked_page.h"

namespace pdf_links_test {

namespace docv1 = ai::pipestream::document::v1;

using namespace grparse_test;
using namespace grparse_test::linked_page;

namespace {

// A table of one cell with a text in a box of so many lines.
docv1::TableData* add_one_cell(docv1::Document* document, const std::string& text, double lines) {
  Piece read = line(text);
  read.place.bottom = read.place.top + lines * kLine;
  return add_one_cell(document, read);
}

}  // namespace

void a_cell_is_linked_when_its_words_are_certain() {
  const std::string text = "see the map";
  docv1::Document document = page_as_read();
  const docv1::TableCell& one_line = add_one_cell(&document, text, 1)->table_cells(0);
  lend({{under(line(text), "map")}}, &document);
  require_links(one_line, {"map -> " + kFirst}, "a word of a cell of one line");

  document = page_as_read();
  const docv1::TableCell& several = add_one_cell(&document, text, 3)->table_cells(0);
  Place middle = line(text).place;
  middle.top += kLine;
  middle.bottom += kLine;
  lend({{middle}}, &document);
  require_links(several, {}, "one line of three, which can be any of the words");
  lend({{{middle.left, middle.top - kLine, middle.right, middle.bottom + kLine}}}, &document);
  require_links(several, {text + " -> " + kFirst}, "all of its lines");

  // Two lines, and links as high as it is from one line to the next. The box of
  // the cell begins and ends with the letters, and is no two links high.
  constexpr double kPitch = 1.15 * kLine;
  constexpr double kLetters = 0.7 * kLine;
  const Piece rivers = line("Report on rivers");
  const Piece lakes = line("Report on lakes", kTop + kPitch);
  for (const Place& over : {under(rivers, "rivers"), under(rivers, "Report"),
                            under(lakes, "lakes"), under(lakes, "Report")}) {
    document = page_as_read();
    const docv1::TableCell& two_lines =
        add_one_cell(&document, rivers.text + " " + lakes.text, (kPitch + kLetters) / kLine)
            ->table_cells(0);
    const double above = over.top - (kPitch - kLetters) / 2;
    lend({{{over.left, above, over.right, above + kPitch}}}, &document);
    require_links(two_lines, {}, "one line of two that are close to each other");
  }

  // One line, in a box with room above it or under a link that is a little off.
  for (const auto& [lines, lower] : {std::pair{1.5, 0.5}, {1.0, 0.3}, {1.0, -0.3}}) {
    document = page_as_read();
    const docv1::TableCell& padded = add_one_cell(&document, text, lines)->table_cells(0);
    Place off = under(line(text), "map");
    off.top += lower * kLine;
    off.bottom += lower * kLine;
    lend({{off}}, &document);
    require_links(padded, {"map -> " + kFirst}, "a cell with a link that is off its middle");
  }

  // A word broken over three lines has a link on each of them.
  const std::string address = "https://example.invalid/data";
  Place first = line(address).place;
  first.left += 20;
  Place last = first;
  last.left = kLeft;
  last.right = kLeft + 40;
  last.top += 2 * kLine;
  last.bottom += 2 * kLine;
  const auto links_of_address = [&](const std::vector<Link>& links) {
    document = page_as_read();
    const docv1::TableCell& cell = add_one_cell(&document, address, 3)->table_cells(0);
    lend(links, &document);
    return links_of(cell);
  };
  require(links_of_address({{first}, {last}}) == std::vector{address + " -> " + kFirst},
          "the word has the link of its lines");
  for (const std::vector<Link>& links :
       {std::vector<Link>{{first}}, {{last}}, {{first}, {last, kSecond}}}) {
    require(links_of_address(links).empty(), "nobody says on which part of the word a link is");
  }

  document = page_as_read(2);
  const docv1::TableCell& on_two_pages = add_one_cell(&document, text, 1)->table_cells(0);
  document.mutable_tables(0)->add_prov()->set_page_no(2);
  lend({{under(line(text), "map")}}, &document);
  require_links(on_two_pages, {}, "a cell of a table on two pages, which can be on either");
}

// The lines are as close to each other as they can be, and the link on a word is
// half as high again as the print. So it reaches over the middle of the cell.
void a_high_link_on_one_line_of_a_cell_is_not_on_the_others() {
  constexpr double kLetters = 0.72 * kLine;
  const auto require_none = [](const std::vector<std::string>& lines) {
    Piece read = line(lines.front());
    read.place.bottom = kTop + kLetters;
    std::vector<Place> places = {read.place};
    for (size_t at = 1; at < lines.size(); ++at) {
      const double top = kTop + static_cast<double>(at) * kLine;
      places.push_back({kLeft, top, kLeft + width_of(lines[at]), top + kLetters});
      read.text += " " + lines[at];
      read.place.right = std::max(read.place.right, places.back().right);
      read.place.bottom = places.back().bottom;
    }
    for (Place place : places) {
      const double middle = (place.top + place.bottom) / 2;
      place.top = middle - 0.75 * kLine;
      place.bottom = middle + 0.75 * kLine;
      docv1::Document document = page_as_read();
      const docv1::TableCell& cell = add_one_cell(&document, read)->table_cells(0);
      lend({{place}}, &document);
      require_links(cell, {}, "one of " + std::to_string(lines.size()) + " lines");
    }
  };
  require_none({"Report on rivers", "Report on lakes"});
  require_none({"Report on all the rivers", "see the map of it", "and"});
}

// Some readers give a cell the box that the lines of the table leave for it.
void a_cell_may_be_wider_than_its_words() {
  const std::string text = "Report on rivers and lakes in the north of the country";
  const Place words{kLeft + 20, kTop, kLeft + 180, kTop + 2 * kLine};
  for (const double room : {0.0, 20.0}) {
    const Piece read{text, {words.left - room, kTop, words.right + room, words.bottom}};
    docv1::Document document = page_as_read();
    const docv1::TableCell& cell = add_one_cell(&document, read)->table_cells(0);
    lend({{words}}, &document);
    require_links(cell, {text + " -> " + kFirst}, "one link around two lines");
  }

  // Another link is on a word in the middle of its first line. At the ends of the
  // lines there is only the one around both.
  docv1::Document document = page_as_read();
  const docv1::TableCell& cell = add_one_cell(&document, Piece{text, words})->table_cells(0);
  const double middle = (words.left + words.right) / 2;
  lend({{words}, {{middle - 15, kTop, middle + 15, kTop + kLine}, kSecond}}, &document);
  require_links(cell, {text + " -> " + kFirst}, "a link in the middle of the one around both");
}

// The number of a note stands raised behind a word, in smaller print, and has a
// link of its own. The two are as high as two lines of that print, but the word
// is not broken.
void a_raised_number_behind_a_lone_word_has_its_own_link() {
  for (const auto& [word, number] : {std::pair<std::string, std::string>{"Total", "1"},
                                     {"B", "1"},
                                     {"x", "12"},
                                     {"x", "123456789012"}}) {
    const double end = kLeft + width_of(word);
    const Piece both{word + number, {kLeft, kTop, end + 0.6 * width_of(number), kTop + kLine}};
    Place raised{end, kTop - 1, both.place.right + 1, kTop + 0.55 * kLine};
    const std::vector<std::string> expected = {number + " -> " + kFirst};
    for (const std::string which : {"a rectangle that reaches the middle", "one that does not"}) {
      require_lent(std::vector{both}, {{raised}}, expected, which + ", in a text");
      docv1::Document document = page_as_read();
      const docv1::TableCell& cell = add_one_cell(&document, both)->table_cells(0);
      lend({{raised}}, &document);
      require_links(cell, expected, which + ", in a cell");
      raised.bottom = kTop + 0.4 * kLine;
    }
  }
}

// The box of a line goes up to the top of a raised number in it, and then all of
// the number can be above the middle of the line. The rectangle of its link may
// be no higher than its ink.
void a_raised_number_may_be_above_the_middle_of_its_line() {
  constexpr double kRaise = kLine / 3;
  const auto require_on_number = [](const std::string& words, const std::string& number,
                                    double height) {
    Piece read = line(words + number);
    Place raised = under(read, number);
    raised.top -= kRaise;
    raised.bottom = raised.top + height;
    read.place.top -= kRaise;
    const std::vector<std::string> expected = {number + " -> " + kFirst};
    require_lent(std::vector{read}, {{raised}}, expected, "a number in a line by itself");
    const std::string other = "Wheat, barley and other seeds are in the table on the next page";
    docv1::Document document = page_as_read();
    const docv1::TextItemBase* above = add_read(&document, {line(other, kTop - 1.1 * kLine)});
    const docv1::TextItemBase* text = add_read(&document, {read});
    const docv1::TextItemBase* below = add_read(&document, {line(other, kTop + 1.1 * kLine)});
    const docv1::TableCell& cell = add_one_cell(&document, read)->table_cells(0);
    lend({{raised}}, &document);
    require_links(*text, expected, "a number in a line between others");
    require_links(*above, {}, "the line above it");
    require_links(*below, {}, "the line below it");
    if (words.find(' ') == std::string::npos) require_links(cell, expected, "in a cell");
  };
  for (const std::string words : {"Total", "Oats", "The harvest of the last year"}) {
    for (const std::string number : {"1", "12", "123456789012"}) {
      for (const double height : {0.55 * kLine, 0.4 * kLine}) {
        require_on_number(words, number, height);
      }
    }
  }
}

// A link that has the middle of a line inside is on that line alone. It can reach into
// the box of large letters under it as far as the link of a raised number does.
void a_link_on_a_line_is_not_on_the_large_letters_under_it() {
  docv1::Document document = page_as_read();
  const std::string words = "seeds of oats and wheat";
  const docv1::TextItemBase* small = add_read(&document, {line(words)});
  const Piece large{"SEEDS", {kLeft, kTop + 10, kLeft + width_of(words), kTop + 40}};
  const docv1::TextItemBase* under_it = add_read(&document, {large});
  lend({{{kLeft, kTop + 4, kLeft + width_of(words), kTop + 20}}}, &document);
  require_links(*small, {words + " -> " + kFirst}, "the line of the link");
  require_links(*under_it, {}, "the large letters under it");
}

// The box of the line above can go down as far as the number does. Another column
// has a line there, and large letters can lie behind it all. What is below says
// nothing about the line of the number.
void a_raised_number_is_in_the_nearest_line_under_it() {
  constexpr double kRaise = kLine / 3;
  Piece read = line("Oats12");
  Place raised = under(read, "12");
  raised.top -= kRaise;
  raised.bottom = raised.top + 0.4 * kLine;
  read.place.top -= kRaise;
  const double middle = (raised.left + raised.right) / 2;
  const std::string over = "seeds";
  const std::vector<Piece> others = {
      line(over, kTop - 0.9 * kLine, middle - width_of(over) / 2),
      line("Wheat", kTop - 0.5 * kLine, 320),
      {"DRAFT", {middle - 180, kTop - 4 * kLine, middle + 180, kTop + 6 * kLine}}};
  const Piece below = line("a map", kTop + 8 * kLine);
  for (size_t before = 0; before <= others.size(); ++before) {
    docv1::Document document = page_as_read();
    const docv1::TextItemBase* text = nullptr;
    std::vector<const docv1::TextItemBase*> around;
    for (size_t at = 0; at <= others.size(); ++at) {
      if (at == before) text = add_read(&document, {read});
      if (at < others.size()) around.push_back(add_read(&document, {others[at]}));
    }
    const docv1::TableCell& cell = add_one_cell(&document, below)->table_cells(0);
    lend({{raised}}, &document);
    require_links(*text, {"12 -> " + kFirst}, "the line of the number");
    for (const docv1::TextItemBase* other : around) require_links(*other, {}, "another line");
    require_links(cell, {}, "a cell below it");
  }

  // Nothing but a cell below it.
  docv1::Document document = page_as_read();
  const docv1::TextItemBase* text = add_read(&document, {read});
  add_one_cell(&document, below);
  lend({{raised}}, &document);
  require_links(*text, {"12 -> " + kFirst}, "a line at the top of the page");
}

// The grid of a table has a copy of a cell at every place the cell covers.
void every_copy_of_a_cell_has_its_links() {
  const std::string text = "see the map";
  docv1::Document document = page_as_read();
  docv1::TableData* data = add_one_cell(&document, text, 1);
  data->mutable_table_cells(0)->set_col_span(3);
  data->mutable_table_cells(0)->set_end_col_offset_idx(3);
  docv1::TableRow* row = data->mutable_grid(0);
  *row->mutable_cells(0) = data->table_cells(0);
  *row->add_cells() = data->table_cells(0);
  *row->add_cells() = *add_cell(data, nullptr, "a", false, 0, 2);
  *row->add_cells() = *add_cell(data, nullptr, text, false, 0, 3);
  docv1::InlineSpan* bold = row->mutable_cells(1)->add_spans();
  bold->mutable_range()->set_end(3);
  bold->mutable_formatting()->set_bold(true);
  lend({{under(line(text), "map")}}, &document);
  require_links(row->cells(0), {"map -> " + kFirst}, "the first place in the grid");
  require_links(row->cells(1), {"map -> " + kFirst}, "the second");
  require(row->cells(1).spans(0).formatting().bold(), "a copy keeps what it had");
  require_links(row->cells(2), {}, "a place that another cell has taken");
  require_links(row->cells(3), {}, "the cell beside it, which has no box");
}

}  // namespace pdf_links_test
