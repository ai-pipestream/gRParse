// The label of a table row as the key of the fields in the row's blank
// cells (AssignOptions::row_labels), on hand-built pages. The reference
// keying has no such step, so nothing here is compared with it: each case
// states the rule's answer, and the answer of column_heads alone while the
// option is off.

#include <string>
#include <utility>
#include <vector>

#include "../src/form_keying/assign.h"
#include "../src/form_keying/plan.h"
#include "support/check.h"

namespace {

namespace fk = grparse::form_keying;
using grparse_test::require;
using grparse_test::require_equal;

constexpr int kTable = 0;

// One page with a single table region (id 0), 100 points a column and 30 a
// row from (50, 100).
struct Page {
  std::vector<fk::Widget> widgets;
  std::vector<fk::Region> regions;
  fk::TableCells cells;

  Page() {
    fk::Region table;
    table.id = kTable;
    table.label = fk::Label::kTable;
    table.box = {50, 100, 550, 250};
    regions.push_back(table);
  }

  // A detected cell from (row, column) over `rows` rows and `columns`
  // columns, its box inset by 2 points.
  void cell(const std::string& text, int row, int column, int columns = 1, int rows = 1) {
    cells[kTable].push_back(
        fk::TableCell{fk::Box{52 + column * 100.0, 102 + row * 30.0,
                              48 + (column + columns) * 100.0, 98 + (row + rows) * 30.0},
                      row, row + rows, column, column + columns, text});
  }

  // A text widget in the blank detected cell at (row, column); returns its
  // position.
  int field(int row, int column) {
    cell("", row, column);
    fk::Widget widget;
    widget.box = {60 + column * 100.0, 106 + row * 30.0, 140 + column * 100.0, 124 + row * 30.0};
    widgets.push_back(widget);
    return static_cast<int>(widgets.size()) - 1;
  }

  fk::Assignment keyed(bool row_labels = true) const {
    return fk::assign(widgets, regions, cells, {},
                      {.time_limit_seconds = 60.0, .column_heads = true, .row_labels = row_labels});
  }
};

// The chosen candidate of a widget; nullptr when it has no key.
const fk::Candidate* chosen(const fk::Assignment& assignment, int widget) {
  for (const int index : assignment.selected) {
    const fk::Candidate& candidate = assignment.candidates[static_cast<size_t>(index)];
    for (const int member : candidate.members) {
      if (assignment.values[static_cast<size_t>(member)].widget == widget) return &candidate;
    }
  }
  return nullptr;
}

std::string key_of(const fk::Assignment& assignment, int widget) {
  const fk::Candidate* candidate = chosen(assignment, widget);
  return candidate == nullptr ? std::string()
                              : assignment.key_texts[static_cast<size_t>(candidate->key)].text;
}

std::string hint_of(const fk::Assignment& assignment, int widget) {
  const fk::Candidate* candidate = chosen(assignment, widget);
  return candidate == nullptr || !candidate->hint.has_value()
             ? std::string()
             : assignment.key_texts[static_cast<size_t>(*candidate->hint)].text;
}

void a_field_in_a_blank_cell_is_named_by_the_label_of_its_row() {
  // Two lists of documents side by side, each row named at its start.
  Page page;
  page.cell("List A", 0, 1);
  page.cell("List B", 0, 2);
  page.cell("Document title", 1, 0);
  page.cell("Issuing  authority", 2, 0);
  const int title_a = page.field(1, 1);
  const int title_b = page.field(1, 2);
  const int authority_b = page.field(2, 2);

  const fk::Assignment assignment = page.keyed();
  require_equal(assignment.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(assignment, title_a), std::string("Document title"), "the row's label");
  require_equal(hint_of(assignment, title_a), std::string("List A"), "with its column's head");
  require_equal(key_of(assignment, title_b), std::string("Document title"),
                "the next field of the row has the same label");
  require_equal(hint_of(assignment, title_b), std::string("List B"), "and its own column's head");
  require_equal(key_of(assignment, authority_b), std::string("Issuing authority"),
                "the label's text, single spaced");
  const fk::TableSlot& slot = assignment.slots.at(1);
  require(slot.rows == std::pair(1, 2) && slot.columns == std::pair(2, 3) && !slot.key,
          "the field stays in its own cell");

  // The plan keeps the head as the field's hint, also in a table cell.
  const fk::Plan plan = fk::plan(assignment, page.regions);
  int hinted = 0;
  for (const fk::Unit& unit : plan.units) {
    if (unit.hint < 0) continue;
    ++hinted;
    require(assignment.key_texts[static_cast<size_t>(unit.hint)].text.starts_with("List "),
            "a field's hint is the head of its column");
    require(!unit.consumes, "and neither text leaves its cell");
  }
  require_equal(hinted, 3, "every field of the table carries its hint");

  const fk::Assignment without = page.keyed(false);
  require_equal(key_of(without, title_a), std::string("List A"),
                "with the option off the head of the column is the key");
  require_equal(hint_of(without, title_a), std::string(), "and there is no hint");
  require(without.slots == assignment.slots, "in the same cells either way");
}

void a_row_that_begins_with_a_number_keeps_the_head_of_its_column() {
  Page page;
  page.cell("Payment", 0, 0);
  page.cell("Date paid", 0, 1);
  page.cell("1", 1, 0);
  page.cell("4/15/2026", 2, 0);
  const int first = page.field(1, 1);
  const int second = page.field(2, 1);

  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, first), std::string("Date paid"),
                "a number is not a label: the column names the field");
  require_equal(hint_of(assignment, first), std::string(), "without a hint");
  require_equal(key_of(assignment, second), std::string("Date paid"), "nor is a date");
}

void a_label_without_a_column_head_is_the_key_alone() {
  Page page;
  page.cell("Total", 1, 0);
  const int total = page.field(1, 1);

  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, total), std::string("Total"), "the row's label");
  require_equal(hint_of(assignment, total), std::string(), "nothing is printed over the column");
  require_equal(key_of(page.keyed(false), total), std::string(),
                "with the option off the field has no key");
}

void a_label_names_every_blank_cell_after_it() {
  // The label runs over two columns; a field stands in each column after.
  Page page;
  page.cell("Paid", 0, 2);
  page.cell("Credited", 0, 3);
  page.cell("Total . . . .", 1, 0, 2);
  const int paid = page.field(1, 2);
  const int credited = page.field(1, 3);

  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, paid), std::string("Total . . . ."), "the first field");
  require_equal(hint_of(assignment, paid), std::string("Paid"), "by its column");
  require_equal(key_of(assignment, credited), std::string("Total . . . ."), "and the second");
  require_equal(hint_of(assignment, credited), std::string("Credited"), "by its own");
}

void a_cell_that_reaches_into_other_rows_is_no_rows_label() {
  // A word set between two groups of columns, over both rows.
  Page page;
  page.cell("List A", 0, 1);
  page.cell("List B", 0, 3);
  page.cell("Document title", 1, 0);
  page.cell("Issuing authority", 2, 0);
  page.cell("OR", 1, 2, 1, 2);
  const int title = page.field(1, 3);
  const int authority = page.field(2, 3);

  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, title), std::string("Document title"),
                "the word between the groups does not hide the row's label");
  require_equal(key_of(assignment, authority), std::string("Issuing authority"),
                "in either row");
  require_equal(hint_of(assignment, authority), std::string("List B"), "the head is the hint");

  // The same word as the only text before a field names no row.
  Page alone;
  alone.cell("List B", 0, 1);
  alone.cell("OR", 1, 0, 1, 2);
  const int field = alone.field(1, 1);
  require_equal(key_of(alone.keyed(), field), std::string("List B"),
                "a cell over two rows is the label of neither: the column names the field");
}

void a_row_of_labelled_entries_has_no_label_of_its_own() {
  Page page;
  page.cell("Details", 0, 2);
  page.cell("Name", 1, 0);
  page.cell("Number", 1, 1);
  const int details = page.field(1, 2);

  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, details), std::string("Details"),
                "two texts before the field are entries of the row, not its label");
  require_equal(hint_of(assignment, details), std::string(), "so there is no hint");
}

void text_after_the_field_is_not_its_label() {
  Page page;
  page.cell("Amount", 0, 0);
  const int amount = page.field(1, 0);
  page.cell("dollars", 1, 1);

  const fk::Assignment assignment = page.keyed();
  require_equal(key_of(assignment, amount), std::string("Amount"),
                "a text that follows the field in its row does not name it");
  require_equal(hint_of(assignment, amount), std::string(), "and is no hint");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-row-labels-test", "fields in blank table cells are named by their row's label",
      {a_field_in_a_blank_cell_is_named_by_the_label_of_its_row,
       a_row_that_begins_with_a_number_keeps_the_head_of_its_column,
       a_label_without_a_column_head_is_the_key_alone, a_label_names_every_blank_cell_after_it,
       a_cell_that_reaches_into_other_rows_is_no_rows_label,
       a_row_of_labelled_entries_has_no_label_of_its_own, text_after_the_field_is_not_its_label});
}
