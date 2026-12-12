// The blank a label runs into (AssignOptions::label_blanks), on hand-built
// pages. The reference keying has no such step, so nothing here is compared
// with it: each case states the rule's answer, and that the page keeps the
// reference's answer while the option is off.

#include <string>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;
using hand_page::Page;
namespace fk = grparse::form_keying;

void a_blank_after_a_label_is_that_labels() {
  // Two numbered lines with their amount boxes at the end, and the page
  // number printed right over the first box.
  Page page;
  const std::string label = "11b Amount from line 11a (adjusted gross income) . . 11b";
  page.line("Page 2", {552.4, 25.1, 576, 33.7});
  page.line(label, {91.9, 40, 500.1, 47});
  const int amount = page.field({505, 36.5, 576, 47.5});
  page.line("12e Standard deduction or itemized deductions . . 12e", {91.9, 52, 500.1, 59});
  page.field({505, 48.5, 576, 59.5});

  const auto with = page.keyed({.label_blanks = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, amount), label, "the box by the label that runs into it");
  require_equal(key_of(page.keyed({}), amount), std::string("Page 2"),
                "with the option off the box takes the text touching it from above");
}

void each_label_names_the_blank_on_its_line() {
  // Four lines of a label and its blank, the blanks set one right under
  // the other, each starting where its label ends, and a note a line over
  // the first blank.
  Page page;
  const std::string note = "Check if to be sent copies of notices";
  page.line(note, {388.8, 190, 520, 197});
  page.line("CAF No.", {352.8, 208.6, 383.2, 215.6});
  const int caf = page.field({388.8, 204, 532.8, 216});
  page.line("PTIN", {352.8, 220.6, 370.4, 227.6});
  const int ptin = page.field({378, 216, 532.8, 228});
  page.line("Telephone No.", {352.8, 232.6, 405.1, 239.6});
  const int telephone = page.field({409, 228, 532.8, 240});
  page.line("Fax No.", {352.8, 244.6, 380.6, 251.6});
  const int fax = page.field({389, 240, 532.8, 252});

  const auto with = page.keyed({.label_blanks = true});
  require_equal(key_of(with, caf), std::string("CAF No."), "the first blank by its label");
  require_equal(key_of(with, ptin), std::string("PTIN"), "the second by its own");
  require_equal(key_of(with, telephone), std::string("Telephone No."), "the third");
  require_equal(key_of(with, fax), std::string("Fax No."), "and the fourth");

}

void a_blank_in_parts_is_named_with_its_first_box() {
  // A date in three boxes after its label, and a heading a line over the
  // boxes.
  Page page;
  const std::string heading = "Part IV Information on Your Vehicle. Complete this part only "
                              "if you are claiming car or truck expenses.";
  const std::string label = "43 When did you place your vehicle in service? (month/day/year)";
  page.line(heading, {38, 333, 480, 340});
  page.line(label, {41.5, 352, 365.6, 359});
  const int month = page.field({374.4, 348, 403.2, 359.5});
  page.line("/", {405.1, 350.6, 408.5, 358.3});
  const int day = page.field({410.4, 348, 439.2, 359.5});
  page.line("/", {441.1, 350.6, 444.5, 358.3});
  const int year = page.field({446.4, 348, 482.4, 359.5});

  const auto with = page.keyed({.parts = true, .label_blanks = true});
  for (const int box : {month, day, year}) {
    require_equal(key_of(with, box), label, "each box of the date by the label before it");
  }
  const auto without = page.keyed({.parts = true});
  for (const int box : {month, day, year}) {
    require_equal(key_of(without, box), heading,
                  "with the option off the boxes take the heading over them");
  }
}

void a_line_of_a_longer_label_is_no_whole_label() {
  // A label of two lines whose last line runs into the blank.
  Page page;
  fk::Region label;
  label.id = 0;
  label.label = fk::Label::kText;
  label.box = {36, 100, 300, 119};
  label.cells.push_back(fk::TextCell{
      0, "If the IRS sent you an Identity Protection PIN,", fk::Box{36, 100, 300, 107}});
  label.cells.push_back(fk::TextCell{1, "enter it here (see inst.)", fk::Box{36, 112, 150, 119}});
  page.regions.push_back(label);
  const int pin = page.field({156, 109, 240, 121});

  const auto with = page.keyed({.label_blanks = true});
  require_equal(key_of(with, pin),
                std::string("If the IRS sent you an Identity Protection PIN, enter it here "
                            "(see inst.)"),
                "the blank by the whole label, not by its last line");
  require(with.selected == page.keyed({}).selected, "as without the option");
}

void what_is_not_a_blank_after_a_label_is_keyed_as_before() {
  {
    // A blank farther after the label than two line heights.
    Page page;
    page.line("Name", {36, 100, 60, 107});
    page.field({120, 98, 300, 110});
    require(hand_page::same_program(page.keyed({.label_blanks = true}), page.keyed({})),
            "a blank set apart from the label costs what it did");
  }
  {
    // A check box after a label.
    Page page;
    page.line("Name", {36, 100, 60, 107});
    page.check_box({64, 99, 72, 107});
    require(hand_page::same_program(page.keyed({.label_blanks = true}), page.keyed({})),
            "a check box is no blank");
  }
  {
    // A label before a field's lower left corner, not on the field's line.
    Page page;
    page.line("Name", {36, 100, 60, 107});
    page.field({64, 72, 300, 102});
    require(hand_page::same_program(page.keyed({.label_blanks = true}), page.keyed({})),
            "a label off the blank's line costs what it did");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-label-blanks-test", "a blank right after a label on its line is that label's",
      {a_blank_after_a_label_is_that_labels, each_label_names_the_blank_on_its_line,
       a_blank_in_parts_is_named_with_its_first_box, a_line_of_a_longer_label_is_no_whole_label,
       what_is_not_a_blank_after_a_label_is_keyed_as_before});
}
