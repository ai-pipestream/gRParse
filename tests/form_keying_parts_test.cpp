// The boxes of one value set side by side (AssignOptions::parts), on
// hand-built pages. The reference keying has no such step, so nothing here
// is compared with it: each case states the rule's answer, and that the
// page keeps the reference's answer while the option is off.

#include <string>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;
using hand_page::Page;
using hand_page::same_program;

void dollars_and_cents_share_the_label_of_their_line() {
  // Two amounts down a page, each in a wide box for the dollars and a
  // narrow one for the cents, a point between them.
  Page page;
  const std::string total = "6 Total taxes before adjustments";
  const std::string cents = "7 Adjustment for fractions of cents";
  page.line(total, {72, 517, 300, 524});
  const int total_dollars = page.field({446.4, 514, 547.2, 528});
  page.line(".", {549.5, 522, 551.5, 524});
  const int total_cents = page.field({554.4, 514, 575.2, 528});
  page.line(cents, {72, 536, 300, 543});
  const int cents_dollars = page.field({446.4, 533, 547.2, 547});
  page.line(".", {549.5, 541, 551.5, 543});
  const int cents_cents = page.field({554.4, 533, 575.2, 547});

  const auto with = page.keyed({.parts = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, total_dollars), total, "the dollars of the first line");
  require_equal(key_of(with, total_cents), total, "and its cents");
  require_equal(key_of(with, cents_dollars), cents, "the dollars of the second line");
  require_equal(key_of(with, cents_cents), cents, "and its cents");

  const auto without = page.keyed({});
  require(key_of(without, total_dollars).empty() != key_of(without, total_cents).empty(),
          "with the option off one box of the pair takes the label and the other has none");
}

void boxes_under_a_label_of_their_own_do_not_share_a_text_beside_them() {
  // A number in two boxes with its name printed over them, beside a
  // paragraph: the paragraph is not the name of the second box as well.
  Page page;
  page.line("Note: see the instructions for line 1.", {72, 426, 400, 433});
  page.line("Employer identification number", {418, 409, 520, 416});
  page.field({417.6, 420, 446.4, 444});
  page.line("-", {451, 430, 456, 432});
  page.field({460.8, 420, 561.6, 444});

  require(same_program(page.keyed({.parts = true}), page.keyed({})),
          "the page is keyed as it is without the option");
}

void boxes_far_apart_are_two_fields() {
  Page page;
  page.line("Wages", {72, 103, 110, 110});
  page.field({160, 100, 200, 114});
  page.field({260, 100, 330, 114});

  require(same_program(page.keyed({.parts = true}), page.keyed({})),
          "boxes farther apart than they are tall are keyed as without the option");
}

void a_check_box_is_no_part_of_an_amount() {
  Page page;
  page.line("Refund", {72, 103, 110, 110});
  page.field({160, 100, 260, 114});
  hand_page::fk::Widget box;
  box.box = {264, 103, 272, 111};
  box.text = "Off";
  box.button = true;
  page.widgets.push_back(box);

  require(same_program(page.keyed({.parts = true}), page.keyed({})),
          "a check box beside a text box is keyed as without the option");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-parts-test", "the boxes of one value share the label that names it",
      {dollars_and_cents_share_the_label_of_their_line,
       boxes_under_a_label_of_their_own_do_not_share_a_text_beside_them,
       boxes_far_apart_are_two_fields, a_check_box_is_no_part_of_an_amount});
}
