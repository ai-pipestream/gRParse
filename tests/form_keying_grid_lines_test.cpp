// The lines of a grid of like fields (AssignOptions::grid_lines,
// form_keying/grid_lines.h), on hand-built pages. The reference keying has
// no such step, so nothing here is compared with it: each case states the
// rule's answer, and that the page keeps the reference's answer while the
// option is off.

#include <algorithm>
#include <string>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;
using hand_page::Page;
namespace fk = grparse::form_keying;

// The hint of the field of a widget; empty when it has none.
std::string hint_of(const fk::Assignment& assignment, int widget) {
  for (const int index : assignment.selected) {
    const fk::Candidate& candidate = assignment.candidates[static_cast<size_t>(index)];
    if (candidate.kind == fk::Kind::kChoiceGroup || !candidate.hint.has_value()) continue;
    for (const int member : candidate.members) {
      if (assignment.values[static_cast<size_t>(member)].widget == widget) {
        return assignment.key_texts[static_cast<size_t>(*candidate.hint)].text;
      }
    }
  }
  return {};
}

// How many fields the assignment makes of the page's widgets.
size_t fields_of(const fk::Assignment& assignment) {
  return static_cast<size_t>(std::ranges::count_if(assignment.selected, [&](int index) {
    return assignment.candidates[static_cast<size_t>(index)].kind != fk::Kind::kChoiceGroup;
  }));
}

void the_first_row_is_named_like_the_rows_under_it() {
  // Two persons side by side, a head over each, and a label before each of
  // three rows. The heads touch the first row.
  Page page;
  page.line("Dependent 1", {176.8, 309.6, 219.2, 315.6});
  page.line("Dependent 2", {284.8, 309.6, 327.2, 315.6});
  const std::string rows[] = {"(1) First name", "(2) Last name", "(3) SSN"};
  int fields[3][2];
  for (int row = 0; row < 3; ++row) {
    const double top = 318.5 + 12 * row;
    page.line(rows[row], {93.6, top + 2.6, 136.5, top + 8.7});
    fields[row][0] = page.field({145, top, 251, top + 11});
    fields[row][1] = page.field({253, top, 359, top + 11});
  }

  const auto with = page.keyed({.grid_lines = true});
  const auto without = page.keyed({});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  for (int row = 0; row < 3; ++row) {
    for (int column = 0; column < 2; ++column) {
      const std::string head = column == 0 ? "Dependent 1" : "Dependent 2";
      require_equal(key_of(with, fields[row][column]), rows[row], "each field by its row");
      require_equal(hint_of(with, fields[row][column]), head, "with its column's head as hint");
    }
  }
  require_equal(fields_of(with), size_t{6}, "each field a field of its own");
  require_equal(key_of(without, fields[0][0]), std::string("Dependent 1"),
                "with the option off the first row is keyed by the heads");
  require_equal(hint_of(without, fields[0][0]), rows[0], "and hinted by its row");
  require_equal(key_of(without, fields[1][0]), rows[1], "and the rows under it by their rows");
  require(with.program.costs == without.program.costs && with.program.rows == without.program.rows,
          "the program is the same either way");
}

void a_field_named_by_its_row_already_keeps_its_key() {
  // The same grid with the blank after a label in that label's cell: the
  // first field of the first row takes the row's label in the solve, and
  // the row's other fields, keyed by their heads, carry that label as hint.
  // They are renamed on the word of the rows under them; the first field
  // is not renamed on theirs.
  Page page;
  page.line("Dependent 1", {176.8, 309.6, 219.2, 315.6});
  page.line("Dependent 2", {284.8, 309.6, 327.2, 315.6});
  const std::string rows[] = {"(1) First name", "(2) Last name", "(3) SSN"};
  int fields[3][2];
  for (int row = 0; row < 3; ++row) {
    const double top = 318.5 + 12 * row;
    page.line(rows[row], {93.6, top + 2.6, 136.5, top + 8.7});
    fields[row][0] = page.field({145, top, 251, top + 11});
    fields[row][1] = page.field({253, top, 359, top + 11});
  }

  const auto with = page.keyed({.grid_lines = true, .label_blanks = true});
  for (int row = 0; row < 3; ++row) {
    for (int column = 0; column < 2; ++column) {
      require_equal(key_of(with, fields[row][column]), rows[row], "each field by its row");
    }
  }
}

void an_amount_in_two_boxes_under_a_head_is_named_by_its_row() {
  // Two columns of amounts, each amount a box for the dollars and one for
  // the cents, a head over each column and a label before each row.
  Page page;
  page.line("Column 1", {243.5, 378.5, 282.1, 385.9});
  page.line("Column 2", {380.3, 378.5, 418.9, 385.9});
  const std::string rows[] = {"5a Taxable social security wages", "5b Taxable social security tips",
                              "5c Taxable Medicare wages"};
  int fields[3][4];
  for (int row = 0; row < 3; ++row) {
    const double top = 388 + 20 * row;
    page.line(rows[row], {45.7, top + 6.5, 190, top + 13.9});
    fields[row][0] = page.field({216, top, 280.8, top + 14});
    fields[row][1] = page.field({288, top, 308.9, top + 14});
    fields[row][2] = page.field({352.8, top, 417.6, top + 14});
    fields[row][3] = page.field({424.8, top, 445.6, top + 14});
  }

  const auto with = page.keyed({.parts = true, .grid_lines = true});
  const auto without = page.keyed({.parts = true});
  for (int row = 0; row < 3; ++row) {
    for (int box = 0; box < 4; ++box) {
      require_equal(key_of(with, fields[row][box]), rows[row], "each box by its row");
    }
  }
  require_equal(hint_of(with, fields[0][0]), std::string("Column 1"), "the head as hint");
  require_equal(hint_of(with, fields[0][1]), std::string("Column 1"),
                "also of the cents box the head was the key of");
  require_equal(hint_of(with, fields[0][2]), std::string("Column 2"), "each column its own");
  require_equal(fields_of(with), size_t{12}, "each box a field of its own");
  require_equal(key_of(without, fields[0][0]), std::string("Column 1"),
                "with the option off the first row is keyed by the heads");
  require_equal(key_of(without, fields[0][1]), std::string("Column 1"),
                "dollars and cents as one field");
  require_equal(fields_of(without), size_t{10}, "two fields of two boxes and eight of one");
}

void a_grid_named_by_its_heads_stays() {
  // Rows without a label of their own: the heads name every field.
  Page page;
  page.line("Name", {150, 309.6, 180, 315.6});
  page.line("Amount", {258, 309.6, 290, 315.6});
  for (int row = 0; row < 3; ++row) {
    const double top = 318.5 + 12 * row;
    page.field({145, top, 251, top + 11});
    page.field({253, top, 359, top + 11});
  }
  require(page.keyed({.grid_lines = true}).selected == page.keyed({}).selected,
          "a column keyed by its head throughout is left alone");
}

void a_single_row_under_heads_stays() {
  // One row: no other row says which axis names the fields.
  Page page;
  page.line("Dependent 1", {176.8, 309.6, 219.2, 315.6});
  page.line("Dependent 2", {284.8, 309.6, 327.2, 315.6});
  page.line("(1) First name", {93.6, 321.1, 136.5, 327.2});
  const int first = page.field({145, 318.5, 251, 329.5});
  page.field({253, 318.5, 359, 329.5});
  const auto with = page.keyed({.grid_lines = true});
  require(with.selected == page.keyed({}).selected, "a row alone keeps its keys");
  require_equal(key_of(with, first), std::string("Dependent 1"), "the head over the field");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-grid-lines-test", "the lines of a grid are named along one axis",
      {the_first_row_is_named_like_the_rows_under_it,
       a_field_named_by_its_row_already_keeps_its_key,
       an_amount_in_two_boxes_under_a_head_is_named_by_its_row, a_grid_named_by_its_heads_stays,
       a_single_row_under_heads_stays});
}
