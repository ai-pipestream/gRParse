// A label and a field in one printed cell (AssignOptions::printed_cells,
// form_keying/printed_cells.h), on hand-built pages. The reference keying
// has no such step, so nothing here is compared with it: each case states
// the rule's answer, and that the page keeps the reference's answer while
// the option is off.

#include <string>

#include "form_keying/hand_page.h"
#include "form_keying/printed_cells.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;
using hand_page::Page;
using hand_page::same_program;
namespace fk = grparse::form_keying;

void a_label_under_the_top_rule_names_the_field_on_the_lower_rule() {
  // Two ruled lines of a form, each with its label under the upper rule
  // and its field on the lower one. The label of the second line is nearer
  // to the first field than that field's own label.
  Page page;
  page.rule_across(57, 576, 96);
  page.rule_across(57, 576, 132);
  page.rule_across(57, 576, 156);
  page.rule_down(57.6, 96, 348);
  const std::string name = "1 Name of entity/individual. An entry is required.";
  const std::string business = "2 Business name, if different from above.";
  const std::string next = "3a Check the appropriate box for federal tax classification.";
  page.line(name, {62, 99, 400, 106});
  const int first = page.field({58.6, 118, 576, 132});
  page.line(business, {62, 134.5, 300, 141.5});
  const int second = page.field({58.6, 142, 576, 156});
  page.line(next, {62, 159, 420, 166});

  const auto with = page.keyed({.printed_cells = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, first), name, "the first field by the label of its line");
  require_equal(key_of(with, second), business, "the second by its own");

  const auto without = page.keyed({});
  require_equal(key_of(without, first), business,
                "with the option off the nearer label under the rule names the first field");
  require_equal(key_of(without, second), next, "and the label of the third line the second");
}

void the_head_of_a_divided_cell_names_every_box_under_it() {
  // A cell with its head in a tier of its own and under it three boxes of
  // unlike widths with dashes between, a word under the first box and a
  // paragraph left of them.
  Page page;
  page.rule_across(417.6, 576, 360);
  page.rule_across(417.6, 576, 370);
  page.rule_down(417.6, 360, 396);
  page.rule_down(576, 360, 396);
  page.rule_across(417.6, 460.8, 396);
  page.rule_across(475.2, 504, 396);
  page.rule_across(518.4, 576, 396);
  const std::string head = "Social security number";
  page.line("Enter your TIN in the appropriate box.", {40, 380, 400, 387});
  page.line(head, {420, 362, 500, 368});
  const int first = page.field({417.6, 372, 460.8, 396});
  page.line("–", {465, 381, 470, 386});
  const int second = page.field({475.2, 372, 504, 396});
  page.line("–", {508, 381, 513, 386});
  const int third = page.field({518.4, 372, 576, 396});
  page.line("or", {420, 399, 428, 405});

  const auto with = page.keyed({.printed_cells = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, first), head, "the first box by the head");
  require_equal(key_of(with, second), head, "the second");
  require_equal(key_of(with, third), head, "and the third, which the head does not stand over");

  const auto without = page.keyed({});
  require(key_of(without, first) != head || key_of(without, second) != head ||
              key_of(without, third) != head,
          "with the option off the head does not name all three");
}

void a_label_between_two_rows_of_boxes_stays_where_it_was() {
  // Boxes drawn each with its own outline, their labels printed under
  // them, inside a frame: the label under one box is over the next and no
  // rule but that box's own outline is between them.
  Page page;
  page.rule_down(36, 60, 228);
  page.rule_down(396, 60, 228);
  const auto outlined = [&](const fk::Box& box) {
    page.rule_across(box.l, box.r, box.t);
    page.rule_across(box.l, box.r, box.b);
    page.rule_down(box.l, box.t, box.b);
    page.rule_down(box.r, box.t, box.b);
    return page.field(box);
  };
  outlined({79.2, 138, 388.8, 156});
  page.line("Number and street", {82, 158, 160, 164});
  outlined({79.2, 168, 266.4, 186});
  page.line("City", {82, 188, 100, 194});
  outlined({316.8, 168, 388.8, 186});
  page.line("ZIP code", {320, 188, 355, 194});
  outlined({79.2, 198, 223.2, 216});
  page.line("Foreign country name", {82, 218, 160, 224});

  require(same_program(page.keyed({.printed_cells = true}), page.keyed({})),
          "the page is keyed as it is without the option");
}

void a_cell_with_fields_on_two_lines_is_no_field_s_own() {
  // A ruled row of a form with a line of check boxes and under it a line
  // of entries: the label of an entry stands under a check box.
  Page page;
  page.rule_across(36, 576, 606);
  page.rule_across(36, 576, 636);
  page.line("Do you want to allow another person to discuss this return?", {110, 609, 400, 616});
  page.check_box({432, 607.7, 440, 615.7});
  page.line("Yes. Complete below.", {444, 609, 520, 616});
  page.line("Phone no.", {300, 621, 335, 628});
  page.field({340, 618, 420, 632});
  page.line("Personal identification number (PIN)", {424, 621, 500, 633});
  page.field({504, 618, 576, 632});

  require(same_program(page.keyed({.printed_cells = true}), page.keyed({})),
          "the page is keyed as it is without the option");
}

void a_line_passing_over_a_field_in_an_open_cell_is_not_its_label() {
  Page page;
  page.rule_across(36, 576, 100);
  page.rule_across(36, 576, 140);
  page.line("Confirmation number. You will receive a confirmation number when you pay online.",
            {40, 103, 500, 110});
  page.line("Enter confirmation number here:", {300, 125, 420, 132});
  page.field({425, 122, 560, 136});

  require(same_program(page.keyed({.passing_lines = true, .printed_cells = true}),
                       page.keyed({.passing_lines = true})),
          "the page is keyed as it is without the option");
}

void a_printed_cell_is_what_the_rules_close() {
  const fk::Box label{184, 327, 250, 333};
  const fk::Box value{180.6, 336.6, 263.4, 347.8};
  {
    // No rule under the field.
    const fk::Box rules[] = {{180, 324, 264, 324}};
    require(!fk::PrintedCells(rules).around(label, value).has_value(),
            "a field with no rule under it is in no cell");
  }
  {
    // Open on both sides: the cell ends where its rules do.
    const fk::Box rules[] = {{100, 324, 400, 324}, {150, 348, 500, 348}};
    const auto cell = fk::PrintedCells(rules).around(label, value);
    require(cell.has_value() && !cell->closed && !cell->divided, "an open cell is found");
    require(cell->box == fk::Box{150, 324, 400, 348}, "between its rules, as far as both run");
  }
  // A closed cell whose sides are drawn in two pieces, divided once from
  // side to side by the top of the field's box.
  const fk::Box closed[] = {{180, 324, 264, 324}, {180, 336, 264, 336}, {36, 348, 576, 348},
                            {180, 324, 180, 336}, {180, 336, 180, 348}, {264, 324, 264, 336},
                            {264, 336, 264, 348}};
  {
    const auto cell = fk::PrintedCells(closed).around(label, value);
    require(cell.has_value() && cell->closed && cell->divided, "a divided closed cell is found");
    require(cell->box == fk::Box{180, 324, 264, 348}, "inside its four rules");
    require(!fk::PrintedCells(closed).around({300, 327, 360, 333}, value).has_value(),
            "a text beside the cell is not in it");
  }
  {
    // The rule between them does not reach the cell's sides.
    const fk::Box rules[] = {{180, 324, 264, 324}, {190, 336, 250, 336}, {180, 348, 264, 348},
                             {180, 324, 180, 348}, {264, 324, 264, 348}};
    require(!fk::PrintedCells(rules).around(label, value).has_value(),
            "a rule between them that is not the cell's division parts them");
  }
  {
    // The same division in a cell open on a side.
    const fk::Box rules[] = {{180, 324, 264, 324}, {180, 336, 264, 336}, {180, 348, 264, 348},
                             {180, 324, 180, 348}};
    require(!fk::PrintedCells(rules).around(label, value).has_value(),
            "a rule between them in an open cell parts them");
  }
  {
    // Two divisions.
    const fk::Box rules[] = {{180, 310, 264, 310}, {180, 324, 264, 324}, {180, 336, 264, 336},
                             {180, 348, 264, 348}, {180, 310, 180, 348}, {264, 310, 264, 348}};
    require(!fk::PrintedCells(rules).around({184, 313, 250, 319}, value).has_value(),
            "two rules between them part them");
  }

  {
    const auto cell = fk::PrintedCells(closed).around(label, value);
    fk::PrintedCell other = *cell;
    other.box.b += 1.5;
    require(fk::same_cell(*cell, other), "a cell whose rule was drawn a hair lower is the same");
    other.box.r += 20;
    require(!fk::same_cell(*cell, other), "a wider one is another");
  }

  fk::Value on_the_line;
  on_the_line.box = {200, 337, 230, 347};
  fk::Value under;
  under.box = {200, 352, 230, 362};
  const fk::Value both[] = {on_the_line, under};
  require(fk::one_line_of_fields({180, 324, 264, 348}, value, both),
          "a field outside the cell does not count");
  require(!fk::one_line_of_fields({180, 324, 264, 370}, value, both),
          "a field of another line in the cell does");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-printed-cells-test",
      "a label and a field in one printed cell belong together",
      {a_label_under_the_top_rule_names_the_field_on_the_lower_rule,
       the_head_of_a_divided_cell_names_every_box_under_it,
       a_label_between_two_rows_of_boxes_stays_where_it_was,
       a_cell_with_fields_on_two_lines_is_no_field_s_own,
       a_line_passing_over_a_field_in_an_open_cell_is_not_its_label,
       a_printed_cell_is_what_the_rules_close});
}
