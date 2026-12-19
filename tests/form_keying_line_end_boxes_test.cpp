// The lone check box that ends a numbered line is named by the line
// (AssignOptions::line_end_boxes), on hand-built pages. The reference
// keying has no such step, so nothing here is compared with it: each case
// states the rule's answer, and that the page keeps the reference's answer
// while the option is off.

#include <string>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;
using hand_page::Page;
namespace fk = grparse::form_keying;

const std::string kLine = "4 If no wages, tips, and other compensation are subject to tax";
const std::string kCheck = "Check here and go to line 6.";

// A numbered line with a check box after it and the words "Check here"
// after the box. The label of the box is in a check box block, as the
// layout gives it.
struct Line {
  Page page;
  int box = -1;

  explicit Line(const std::string& text = kLine) {
    page.line(text, {45.7, 362.5, 420, 370});
    box = page.check_box({446.4, 358.5, 456.4, 368.5});
    page.line(kCheck, {460.8, 362.5, 574.1, 370}, fk::Label::kCheckboxUnselected);
  }

  std::string key(const fk::AssignOptions& options) const {
    const auto keyed = page.keyed(options);
    require_equal(keyed.status, std::string("optimal"), "the page is keyed");
    return key_of(keyed, box);
  }
};

void the_box_that_ends_a_numbered_line_is_named_by_the_line() {
  const Line line;
  require_equal(line.key({.line_end_boxes = true}), kLine, "the box by its line");
  require_equal(line.key({}), kCheck, "with the option off the words after the box");
  const auto with = line.page.keyed({.line_end_boxes = true});
  const auto without = line.page.keyed({});
  require(with.program.costs == without.program.costs && with.program.rows == without.program.rows,
          "the program is the same");
}

void a_box_after_a_line_without_a_number_keeps_its_label() {
  const Line line("Check if: you are self-employed or a partner in a firm");
  require_equal(line.key({.line_end_boxes = true}), kCheck, "the box as it was");
}

void a_box_among_options_on_its_row_keeps_its_label() {
  // A second box with its label on the same row: two answers to the line.
  Line line;
  line.page.regions.back().box = {460.8, 362.5, 500, 370};
  line.page.regions.back().cells[0].box = {460.8, 362.5, 500, 370};
  const int other = line.page.check_box({510, 358.5, 520, 368.5});
  line.page.line("No", {524.4, 362.5, 540, 370}, fk::Label::kCheckboxUnselected);
  const auto with = line.page.keyed({.line_end_boxes = true});
  require_equal(key_of(with, line.box), kCheck, "the first box by its own words");
  require_equal(key_of(with, other), std::string("No"), "the second by its own");
}

void a_box_over_a_list_of_options_keeps_its_label() {
  // The first option of a list shares its row with the numbered question;
  // the others stand right under it.
  Line line("10 Reason for applying (check only one box)");
  const int under = line.page.check_box({446.4, 370.5, 456.4, 380.5});
  line.page.line("Purchased going business", {460.8, 374.5, 574.1, 382},
                 fk::Label::kCheckboxUnselected);
  const auto with = line.page.keyed({.line_end_boxes = true});
  require_equal(key_of(with, line.box), kCheck, "the first option by its own words");
  require_equal(key_of(with, under), std::string("Purchased going business"),
                "the option under it by its own");
}

void a_field_between_the_line_and_the_box_keeps_them_apart() {
  // The line has an amount of its own before the box.
  Line line;
  line.page.regions.front().box = {45.7, 362.5, 300, 370};
  line.page.regions.front().cells[0].box = {45.7, 362.5, 300, 370};
  const int amount = line.page.field({310, 358.5, 420, 369.5});
  const auto with = line.page.keyed({.line_end_boxes = true});
  require_equal(key_of(with, amount), kLine, "the amount by the line");
  require_equal(key_of(with, line.box), kCheck, "the box as it was");
}

void an_upright_rule_between_the_line_and_the_box_keeps_them_apart() {
  // The box and its words are in the next printed cell of the row.
  Line line;
  line.page.rule_down(432, 350, 380);
  require_equal(line.key({.line_end_boxes = true}), kCheck, "the box as it was");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-line-end-boxes-test",
      "the lone check box that ends a numbered line is named by the line",
      {the_box_that_ends_a_numbered_line_is_named_by_the_line,
       a_box_after_a_line_without_a_number_keeps_its_label,
       a_box_among_options_on_its_row_keeps_its_label,
       a_box_over_a_list_of_options_keeps_its_label,
       a_field_between_the_line_and_the_box_keeps_them_apart,
       an_upright_rule_between_the_line_and_the_box_keeps_them_apart});
}
