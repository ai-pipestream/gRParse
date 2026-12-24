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

// A table of one cell.
docv1::TableData* add_one_cell(docv1::Document* document, const Piece& read) {
  docv1::TableItem* table = add_table(document, "#/body");
  table->add_prov()->set_page_no(1);
  docv1::TableData* data = table->mutable_data();
  docv1::TableCell* cell = add_cell(data, nullptr, read.text, false, 0, 0);
  set_place(read.place, cell->mutable_bbox());
  *data->add_grid()->add_cells() = *cell;
  return data;
}

// The same with a text in a box of so many lines.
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
    std::vector<std::string> expected = {number + " -> " + kFirst};
    for (const std::string which : {"a rectangle that reaches the middle", "one that does not"}) {
      require_lent(std::vector{both}, {{raised}}, expected, which + ", in a text");
      docv1::Document document = page_as_read();
      const docv1::TableCell& cell = add_one_cell(&document, both)->table_cells(0);
      lend({{raised}}, &document);
      require_links(cell, expected, which + ", in a cell");
      raised.bottom = kTop + 0.4 * kLine;
      expected.clear();
    }
  }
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
