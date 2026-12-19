// A field that only touches the edge of a detected table
// (AssignOptions::table_edges), on hand-built pages. The reference keying
// has no such step, so nothing here is compared with it: each case states
// the rule's answer, and the reference's answer while the option is off.

#include <string>
#include <vector>

#include "../src/form_keying/assign.h"
#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

namespace fk = grparse::form_keying;
using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;

// A page with one detected table between y 420 and 505 (its head row and
// one row of a label and a blank cell), and under it a line of the form
// with its own label and field, the field `into` points into the table.
struct Page {
  std::vector<fk::Widget> widgets;
  std::vector<fk::Region> regions;
  fk::TableCells cells;

  explicit Page(double into) {
    fk::Region table;
    table.id = 0;
    table.label = fk::Label::kTable;
    table.box = {36, 420, 576, 505};
    regions.push_back(table);
    cells[0].push_back(fk::TableCell{fk::Box{180, 422, 220, 430}, 0, 1, 1, 2, "List A"});
    cells[0].push_back(fk::TableCell{fk::Box{38, 490, 110, 498}, 1, 2, 0, 1, "Expiration Date"});
    cells[0].push_back(fk::TableCell{fk::Box{130, 486, 263, 502}, 1, 2, 1, 2, ""});

    fk::Region label;
    label.id = 1;
    label.label = fk::Label::kText;
    label.box = {38, 510, 119, 517};
    label.cells.push_back(fk::TextCell{0, "Document Title 2 (if any)", label.box});
    regions.push_back(label);
    fk::Widget field;
    field.box = {127, 505 - into, 263, 522};
    widgets.push_back(field);
  }

  fk::Assignment keyed(bool table_edges) const {
    return fk::assign(widgets, regions, cells, {},
                      {.time_limit_seconds = 60.0, .column_heads = true,
                       .table_edges = table_edges});
  }
};

void a_field_touching_a_tables_edge_is_keyed_by_the_page() {
  // The field's top lies a fiftieth of a point above the table's bottom.
  const Page page(0.02);
  const fk::Assignment with = page.keyed(true);
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, 0), std::string("Document Title 2 (if any)"),
                "the label on the field's line names it");
  require(with.slots.empty(), "and the field sits in no cell of the table");

  require(!with.values[0].scope.table.has_value(), "it is a field of the page");

  const fk::Assignment without = page.keyed(false);
  require(without.values[0].scope.table == 0,
          "with the option off the field counts as in the table");
  require(key_of(without, 0) != "Document Title 2 (if any)",
          "and is not offered the label on its line");
}

void a_field_that_reaches_into_a_table_stays_in_it() {
  // The field reaches a point and a half into the table.
  const Page page(1.5);
  const fk::Assignment with = page.keyed(true);
  const fk::Assignment without = page.keyed(false);
  require_equal(key_of(with, 0), key_of(without, 0), "the same key either way");
  require(with.values[0].scope == without.values[0].scope && with.values[0].scope.table == 0,
          "the field is the table's");
}

void a_thin_field_inside_a_table_stays_in_it() {
  // A widget one point wide that lies wholly inside the table.
  Page page(0.02);
  page.widgets[0].box = {107, 486, 108, 502};
  const fk::Assignment with = page.keyed(true);
  require(with.values[0].scope.table == 0, "a box thinner than the edge is in the table it is in");
  require(with.values[0].scope == page.keyed(false).values[0].scope, "as with the option off");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-table-edges-test", "a field that touches a table's edge is not in the table",
      {a_field_touching_a_tables_edge_is_keyed_by_the_page,
       a_field_that_reaches_into_a_table_stays_in_it, a_thin_field_inside_a_table_stays_in_it});
}
