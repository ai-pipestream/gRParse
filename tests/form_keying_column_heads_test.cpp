// Keys from the head of a column for fields in table cells that print no
// text of their own (AssignOptions::column_heads), on hand-built pages. The
// reference keying has no such step, so nothing here is compared with it:
// each case states the rule's answer, and that the page keeps the
// reference's answer while the option is off.

#include <string>
#include <vector>

#include "../src/form_keying/assign.h"
#include "support/check.h"

namespace {

namespace fk = grparse::form_keying;
using grparse_test::require;
using grparse_test::require_equal;

constexpr int kTable = 0;

fk::Widget text_widget(const fk::Box& box) {
  fk::Widget widget;
  widget.box = box;
  return widget;
}

// A layout block of one printed line.
fk::Region line_block(int id, const std::string& text, const fk::Box& box) {
  fk::Region region;
  region.id = id;
  region.label = fk::Label::kText;
  region.box = box;
  region.cells.push_back(fk::TextCell{0, text, box});
  return region;
}

fk::Region table_region() {
  fk::Region region;
  region.id = kTable;
  region.label = fk::Label::kTable;
  region.box = {50, 100, 350, 220};
  return region;
}

// One page with a single table region (id 0) between x 50 and 350.
struct Page {
  std::vector<fk::Widget> widgets;
  std::vector<fk::Region> regions{table_region()};
  fk::TableCells cells;
  std::vector<fk::Box> rules;

  // A printed vertical rule at `x`, half a point thick.
  void rule(double x, double top, double bottom) {
    rules.push_back({x - 0.25, top, x + 0.25, bottom});
  }

  // A detected cell of one row and `columns` columns, 100 points a column
  // and 30 a row, its box inset by 2 points.
  void cell(const std::string& text, int row, int column, int columns = 1) {
    cells[kTable].push_back(
        fk::TableCell{fk::Box{52 + column * 100.0, 102 + row * 30.0,
                              48 + (column + columns) * 100.0, 128 + row * 30.0},
                      row, row + 1, column, column + columns, text});
  }

  // A text widget inside the cell at (row, column); returns its position.
  int field(int row, int column) {
    widgets.push_back(text_widget(
        {60 + column * 100.0, 106 + row * 30.0, 140 + column * 100.0, 124 + row * 30.0}));
    return static_cast<int>(widgets.size()) - 1;
  }

  // A text widget that fills the printed cell at (row, column), so it lies
  // in no detected cell and is placed by the row and column it overlaps.
  int wide_field(int row, int column) {
    widgets.push_back(text_widget(
        {50 + column * 100.0, 100 + row * 30.0, 150 + column * 100.0, 130 + row * 30.0}));
    return static_cast<int>(widgets.size()) - 1;
  }

  fk::Assignment keyed(bool column_heads = true, double time_limit_seconds = 60.0) const {
    return fk::assign(widgets, regions, cells, rules,
                      {.time_limit_seconds = time_limit_seconds, .column_heads = column_heads});
  }
};

// The key chosen for a widget; empty when it has none.
std::string key_of(const fk::Assignment& assignment, int widget) {
  for (const int index : assignment.selected) {
    const fk::Candidate& candidate = assignment.candidates[static_cast<size_t>(index)];
    if (candidate.kind == fk::Kind::kChoiceGroup) continue;
    for (const int member : candidate.members) {
      if (assignment.values[static_cast<size_t>(member)].widget == widget) {
        return assignment.key_texts[static_cast<size_t>(candidate.key)].text;
      }
    }
  }
  return {};
}

// A header row over two rows of empty cells.
Page header_over_blank_rows() {
  Page page;
  page.cell("Description of matter", 0, 0);
  page.cell("Tax  form\nnumber", 0, 1);
  page.cell("Year", 0, 2);
  for (int row = 1; row < 3; ++row) {
    for (int column = 0; column < 3; ++column) page.cell("", row, column);
  }
  return page;
}

void fields_in_blank_cells_take_the_head_of_their_column() {
  Page page = header_over_blank_rows();
  const int matter = page.field(1, 0);
  const int form = page.field(1, 1);
  const int later_form = page.field(2, 1);
  const int year = page.field(2, 2);

  const fk::Assignment assignment = page.keyed();
  require_equal(assignment.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(assignment, matter), std::string("Description of matter"),
                "the first column's head");
  require_equal(key_of(assignment, form), std::string("Tax form number"),
                "the head's text, single spaced");
  require_equal(key_of(assignment, later_form), std::string("Tax form number"),
                "a later row of the column takes the same head");
  require_equal(key_of(assignment, year), std::string("Year"), "the last column's head");

  int heads = 0;
  for (const fk::KeyText& key_text : assignment.key_texts) {
    heads += key_text.text == "Tax form number";
    require(key_text.scope == fk::Scope{kTable, std::nullopt}, "a head is a text of its table");
  }
  require_equal(heads, 1, "two fields of a column share one key text");
  const fk::TableSlot& slot = assignment.slots.at(3);
  require(slot.rows == std::pair(2, 3) && slot.columns == std::pair(2, 3) && !slot.key,
          "the field stays in its own cell, which still has no text to name it");

  const fk::Assignment without = page.keyed(false);
  for (const int widget : {matter, form, later_form, year}) {
    require_equal(key_of(without, widget), std::string(),
                  "with the option off a field in a blank cell has no key");
  }
  require(without.slots == assignment.slots, "and sits in the same cell either way");
}

void fields_placed_by_their_row_and_column_take_it_too() {
  // The rows are numbered and the cells to fill in were not detected at
  // all, as on a payment record.
  Page page;
  page.cell("Payment", 0, 0);
  page.cell("Date paid", 0, 1);
  page.cell("Amount", 0, 2);
  page.cell("1", 1, 0);
  page.cell("2", 2, 0);
  const int date = page.wide_field(1, 1);
  const int amount = page.wide_field(2, 2);

  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, date), std::string("Date paid"),
                "a field over a whole printed cell is keyed by its column");
  require_equal(key_of(assignment, amount), std::string("Amount"), "in every row");
  require(assignment.slots.at(1).rows == std::pair(2, 3) &&
              assignment.slots.at(1).columns == std::pair(2, 3),
          "and keeps the row and column it was placed in");
  require_equal(key_of(page.keyed(false), date), std::string(), "no key with the option off");
}

void text_of_the_fields_own_cell_comes_first() {
  Page page;
  page.cell("Item", 0, 0);
  page.cell("Amount", 0, 1);
  page.cell("Total", 1, 1);
  const int total = page.wide_field(1, 1);

  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, total), std::string("Total"),
                "lettered text in the field's own cell names it; the head is not asked");
  require(assignment.slots.at(0).key.has_value(), "the cell's text is the slot's key");
  require_equal(key_of(page.keyed(false), total), std::string("Total"),
                "as it does with the option off");
}

void the_head_is_the_nearest_lettered_cell_above() {
  Page page;
  page.cell("Documents", 0, 0, 2);
  page.cell("Year", 0, 2);
  page.cell("List B", 1, 1);
  page.cell("2026", 1, 2);
  page.cell("7", 2, 0);
  for (int column = 0; column < 3; ++column) page.cell("", 3, column);
  const int first = page.field(3, 0);
  const int second = page.field(3, 1);
  const int third = page.field(3, 2);

  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, first), std::string("Documents"),
                "a head that spans columns names each of them; a number below it does not");
  require_equal(key_of(assignment, second), std::string("List B"),
                "a lettered cell under the spanning head is nearer");
  require_equal(key_of(assignment, third), std::string("Year"),
                "a year printed in the column is passed over");
}

void a_field_with_no_lettered_cell_above_stays_without_a_key() {
  Page page;
  page.cell("", 0, 0);
  page.cell("2026", 0, 1);
  page.cell("Name", 0, 2);
  page.cell("", 1, 0);
  page.cell("", 1, 1);
  page.cell("Signature", 2, 2);
  const int top = page.field(0, 0);
  const int below = page.field(1, 0);
  const int numbered = page.field(1, 1);
  const int above_text = page.wide_field(1, 2);

  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, top), std::string(), "nothing lies above the first row");
  require_equal(key_of(assignment, below), std::string(), "an empty cell is no head");
  require_equal(key_of(assignment, numbered), std::string(), "nor is a number");
  require_equal(key_of(assignment, above_text), std::string("Name"),
                "text below the field is not its head; the cell above is");
}

void a_table_detected_across_its_printed_columns_gives_no_head() {
  // The table prints rules between its columns, from the head row down.
  Page page = header_over_blank_rows();
  page.rule(150, 100, 190);
  page.rule(250, 100, 190);
  const int form = page.field(1, 1);
  const int year = page.field(2, 2);
  require_equal(key_of(page.keyed(), form), std::string("Tax form number"),
                "cells that keep between the printed rules are heads");

  // The same table with its first head detected 50 points into the second
  // printed column: its text holds words of both.
  page.cells[kTable][0].box = fk::Box{52, 102, 200, 128};
  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, form), std::string(),
                "a rule runs through a head: the grid is not the printed one, no key");
  require_equal(key_of(assignment, year), std::string(),
                "nor in a column whose own head the rule spares");
  require(assignment.slots.contains(0) && assignment.slots.contains(1),
          "the fields keep their cells");

  // A head over two columns, above the rule that parts them, is one
  // printed cell.
  Page spanning;
  spanning.cell("Documents", 0, 0, 2);
  spanning.cell("", 1, 0);
  spanning.cell("", 1, 1);
  spanning.rule(150, 130, 160);
  const int second = spanning.field(1, 1);
  require_equal(key_of(spanning.keyed(), second), std::string("Documents"),
                "a rule that starts below a spanning head does not run through it");

  // A box that reaches a point past the rule is still the rule's cell.
  Page close = header_over_blank_rows();
  close.rule(150, 100, 190);
  close.cells[kTable][0].box = fk::Box{52, 102, 151.5, 128};
  const int matter = close.field(1, 0);
  require_equal(key_of(close.keyed(), matter), std::string("Description of matter"),
                "a rule at the cell's edge is its border");
}

void a_cell_with_printed_lines_is_left_to_the_page_search() {
  // The field's cell prints its own label as a layout line, so the search
  // over the page's text decides; the column's head is not offered.
  Page page = header_over_blank_rows();
  const int field = static_cast<int>(page.widgets.size());
  page.widgets.push_back(text_widget({84, 136, 146, 154}));
  page.regions.push_back(line_block(1, "Name", {54, 138, 80, 150}));
  const int blank = page.field(2, 0);

  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, field), std::string("Name"),
                "the label printed in the cell is the key");
  require_equal(key_of(assignment, blank), std::string("Description of matter"),
                "the blank cell under it still takes the head");
  for (const fk::Candidate& candidate : assignment.candidates) {
    if (candidate.kind != fk::Kind::kTableCell) continue;
    require(candidate.members != std::vector<int>{field},
            "no head was proposed for the field of the cell with a printed line");
  }
}

void heads_hold_on_a_page_the_search_gives_up_on() {
  Page page = header_over_blank_rows();
  const int year = page.field(1, 2);
  // Four labelled fields above the table: a page search the solver has to
  // run.
  const int outside = static_cast<int>(page.widgets.size());
  for (int at = 0; at < 4; ++at) {
    const double x = 40 + (at % 3) * 90.0;
    const double y = 40 + (at / 3) * 20.0;
    page.regions.push_back(
        line_block(at + 1, "Item " + std::to_string(at), {x, y + 2, x + 38, y + 12}));
    page.widgets.push_back(text_widget({x + 42, y, x + 84, y + 14}));
  }

  const fk::Assignment solved = page.keyed();
  require_equal(key_of(solved, outside), std::string("Item 0"), "the page search keys it");
  require_equal(key_of(solved, year), std::string("Year"), "beside the head in the table");

  const fk::Assignment abstained = page.keyed(true, 0.0);
  require(abstained.status != "optimal", "no time for the solver: " + abstained.status);
  require_equal(key_of(abstained, outside), std::string(), "the free-form key is given up");
  require_equal(key_of(abstained, year), std::string("Year"),
                "the head stays, as every table key does");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-column-heads-test", "fields in blank table cells are keyed by their column",
      {fields_in_blank_cells_take_the_head_of_their_column,
       fields_placed_by_their_row_and_column_take_it_too, text_of_the_fields_own_cell_comes_first,
       the_head_is_the_nearest_lettered_cell_above,
       a_field_with_no_lettered_cell_above_stays_without_a_key,
       a_table_detected_across_its_printed_columns_gives_no_head,
       a_cell_with_printed_lines_is_left_to_the_page_search,
       heads_hold_on_a_page_the_search_gives_up_on});
}
