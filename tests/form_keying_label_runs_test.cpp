// Several blanks after one label on a line (AssignOptions::label_runs), on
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

const std::string kLabel = "Designee's name and phone number";

// A question over the whole line, and under it a label with two blanks of
// different widths after it.
Page name_and_phone() {
  Page page;
  page.line("Do you want to allow another person to discuss this return with us? See the "
            "instructions for details.",
            {60, 394, 560, 401});
  page.line(kLabel, {76, 412, 216, 419});
  return page;
}

void the_blanks_after_one_label_share_it() {
  Page page = name_and_phone();
  const int name = page.field({222, 408, 440, 422});
  const int phone = page.field({460.8, 408, 568.8, 422});

  const auto with = page.keyed({.label_runs = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, name), kLabel, "the first blank by the label before it");
  require_equal(key_of(with, phone), kLabel, "and the second, of another width, by the same");

  const auto without = page.keyed({});
  require(key_of(without, name) != kLabel || key_of(without, phone) != kLabel,
          "with the option off two blanks of different widths cannot share a label");
}

void a_line_names_its_write_in_blank_and_its_amount() {
  // A numbered line with a blank to write in, then leader dots, the line's
  // number again and the amount box.
  Page page;
  const std::string line = "16 Tax (see instructions). Enter any other form:";
  page.line(line, {91.9, 172, 420, 179});
  const int write_in = page.field({424.8, 168, 475.2, 179.5});
  page.line(". . 16", {480, 172, 500, 179});
  const int amount = page.field({505, 168.5, 576, 179.5});

  const auto with = page.keyed({.label_runs = true});
  require_equal(key_of(with, write_in), line, "the blank in the line");
  require_equal(key_of(with, amount), line,
                "and the amount at its end: dots and a number between them are no text");
  require(key_of(page.keyed({}), amount) != line, "with the option off the amount goes without");
}

void text_between_two_blanks_parts_them() {
  Page page = name_and_phone();
  page.field({222, 408, 400, 422});
  page.line("Phone", {410, 412, 440, 419});
  page.field({460.8, 408, 568.8, 422});
  require(hand_page::same_program(page.keyed({.label_runs = true}), page.keyed({})),
          "a blank after a word of its own does not read the label before the first blank");
}

void a_blank_with_a_caption_over_it_keeps_out() {
  Page page;
  page.line(kLabel, {76, 412, 216, 419});
  page.field({222, 408, 440, 422});
  page.line("Daytime phone", {462, 399, 530, 406});
  const int phone = page.field({460.8, 408, 568.8, 422});

  const auto with = page.keyed({.label_runs = true});
  require_equal(key_of(with, phone), std::string("Daytime phone"),
                "a blank under its own caption is named by the caption");
  require(hand_page::same_program(with, page.keyed({})), "and the program is the reference's");
}

void a_line_printed_farther_over_a_box_is_no_caption() {
  // Two boxes of an identification number after their label, and a line of
  // the form's head more than a line height over the second box.
  Page page;
  const std::string label = "Employer identification number (EIN)";
  page.line("Department of the Treasury", {215, 50, 330, 57.5});
  page.line(label, {40, 75, 148, 82});
  const int first = page.field({153.3, 66, 197.5, 84});
  page.line("\xE2\x80\x94", {202, 70, 210, 77});
  const int second = page.field({215.8, 66, 387.9, 84});

  const auto with = page.keyed({.label_runs = true});
  require_equal(key_of(with, first), label, "the first box by the label");
  require_equal(key_of(with, second), label, "and the second, past the dash, by the same");
  require(key_of(page.keyed({}), second) != label, "which it cannot share with the option off");
}

void a_tall_box_is_not_on_the_line_of_a_small_one() {
  // A box of several lines beside a line with a label and its blank.
  Page page;
  page.line(kLabel, {76, 412, 216, 419});
  page.field({222, 408, 260, 422});
  page.field({266.7, 380, 575.7, 496});
  require(hand_page::same_program(page.keyed({.label_runs = true}), page.keyed({})),
          "a box much taller than the blank does not read the blank's label with it");
}

void blanks_on_different_lines_do_not_share() {
  Page page;
  page.line(kLabel, {76, 412, 216, 419});
  page.field({222, 408, 440, 422});
  page.field({460.8, 426, 568.8, 440});
  require(hand_page::same_program(page.keyed({.label_runs = true}), page.keyed({})),
          "a blank on the next line is not of the label's line");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-label-runs-test", "the blanks after one label on its line share the label",
      {the_blanks_after_one_label_share_it, a_line_names_its_write_in_blank_and_its_amount,
       text_between_two_blanks_parts_them, a_blank_with_a_caption_over_it_keeps_out,
       a_line_printed_farther_over_a_box_is_no_caption,
       a_tall_box_is_not_on_the_line_of_a_small_one, blanks_on_different_lines_do_not_share});
}
