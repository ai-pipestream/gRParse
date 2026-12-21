// The first line of a label set around its blank is part of the label
// (AssignOptions::first_lines), on hand-built pages. The reference keying
// has no such step, so nothing here is compared with it: each case states
// the rule's answer, and that the program is the same with the option on
// and off.

#include <string>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;
using hand_page::Page;
namespace fk = grparse::form_keying;

const std::string kFirst = "Amount of estimated tax you are paying";
const std::string kRest = "by check or money order.";
const std::string kWhole = kFirst + " " + kRest;

// The corner of a payment voucher: a printed cell with the label's first
// line across it, two short lines under that, and the framed amount to
// the right of the short lines.
struct Voucher {
  Page page;
  int amount = -1;

  explicit Voucher(const fk::Box& first = {430, 578.5, 552, 585.5},
                   fk::Label label = fk::Label::kText) {
    page.line(kFirst, first, label);
    fk::Region rest;
    rest.id = static_cast<int>(page.regions.size());
    rest.label = fk::Label::kText;
    rest.box = {430, 588.5, 469, 605.5};
    rest.cells.push_back(fk::TextCell{0, "by check or", fk::Box{430, 588.5, 465, 595.5}});
    rest.cells.push_back(fk::TextCell{1, "money order.", fk::Box{430, 598.5, 469, 605.5}});
    page.regions.push_back(rest);
    amount = page.field({482.4, 600, 574, 612});
    // The cell, open to the right over the amount's frame.
    page.rule_across(417.1, 576.2, 576);
    page.rule_across(79, 576.2, 612);
    page.rule_down(417.6, 563.8, 612.5);
    // The frame of the amount.
    page.rule_across(482.4, 576, 588);
    page.rule_down(482.4, 588, 612);
    page.rule_down(576, 588, 612);
  }

  std::string key(const fk::AssignOptions& options) const {
    const auto keyed = page.keyed(options);
    require_equal(keyed.status, std::string("optimal"), "the page is keyed");
    return key_of(keyed, amount);
  }
};

void a_label_set_around_its_blank_is_one_key() {
  const Voucher voucher;
  require_equal(voucher.key({.first_lines = true}), kWhole, "the line over the blank and the key");
  require_equal(voucher.key({}), kRest, "with the option off the lines beside the blank alone");
  const auto with = voucher.page.keyed({.first_lines = true});
  const auto without = voucher.page.keyed({});
  require(with.program.costs == without.program.costs && with.program.rows == without.program.rows,
          "the program is the same");
}

void a_line_that_stops_before_the_blank_is_no_first_line() {
  // The line over the key is no longer than the key's own lines.
  const Voucher voucher({430, 578.5, 478, 585.5});
  require_equal(voucher.key({.first_lines = true}), kRest, "the key as it was");
}

void a_rule_from_side_to_side_under_the_line_parts_it_from_the_blank() {
  // The line is in the cell above: the cell's border runs under it.
  Voucher voucher;
  voucher.page.rule_across(417.1, 576.2, 587);
  require_equal(voucher.key({.first_lines = true}), kRest, "the key as it was");
}

void a_text_between_the_line_and_the_blank_keeps_them_apart() {
  // The blank has a head of its own under the line.
  Voucher voucher;
  voucher.page.line("Dollars", {500, 589.5, 530, 596.5});
  const std::string key = voucher.key({.first_lines = true});
  require(key != kWhole, "the line is not put before the key");
  require_equal(key, voucher.key({}), "the key as it was");
}

void a_heading_over_the_key_is_no_first_line() {
  const Voucher voucher({430, 578.5, 552, 585.5}, fk::Label::kSectionHeader);
  require_equal(voucher.key({.first_lines = true}), voucher.key({}), "the key as it was");
}

void a_line_that_names_another_field_is_no_first_line() {
  // A blank on the line's own row, after the line, is named by it.
  Voucher voucher({430, 578.5, 520, 585.5});
  // The cell is as wide as the page here; the line's blank ends it.
  const int other = voucher.page.field({524, 576.5, 574, 587.5});
  const auto keyed = voucher.page.keyed({.first_lines = true});
  require_equal(key_of(keyed, other), kFirst, "the blank after the line by the line");
  require_equal(key_of(keyed, voucher.amount), kRest, "the amount by its own lines");
}

void a_line_with_a_box_of_its_own_is_no_first_line() {
  // A check box after the line, on its row, which the line does not key.
  Voucher voucher({430, 578.5, 552, 585.5});
  voucher.page.check_box({556, 577.5, 564, 585.5});
  voucher.page.line("Yes", {566, 578.5, 574, 585.5});
  require_equal(voucher.key({.first_lines = true}), kRest, "the amount by its own lines");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-first-lines-test",
      "the first line of a label set around its blank is part of the label",
      {a_label_set_around_its_blank_is_one_key,
       a_line_that_stops_before_the_blank_is_no_first_line,
       a_rule_from_side_to_side_under_the_line_parts_it_from_the_blank,
       a_text_between_the_line_and_the_blank_keeps_them_apart,
       a_heading_over_the_key_is_no_first_line,
       a_line_that_names_another_field_is_no_first_line,
       a_line_with_a_box_of_its_own_is_no_first_line});
}
