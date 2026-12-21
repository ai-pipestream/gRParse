// The text right after a check box is that box's label, not the prompt of
// other boxes (AssignOptions::option_labels), on hand-built pages. The
// reference keying has no such step, so nothing here is compared with it:
// each case states the rule's answer, and that the page keeps the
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

const std::string kItemizes = "Spouse itemizes on a separate return";
const std::string kBorn = "Were born before January 2, 1962";
const std::string kBlind = "Are blind";

// Two lines of a form: a numbered line with one box and its label, and
// under it a lead-in with two boxes, each with its label after it.
struct TwoLines {
  Page page;
  int itemizes = -1;
  int born = -1;
  int blind = -1;

  TwoLines() {
    page.line("12b", {91.9, 64.1, 105.7, 71});
    itemizes = page.check_box({115.2, 62, 123.2, 70});
    page.line(kItemizes, {127.6, 64, 260.8, 71});
    page.line("12d You:", {91.9, 76.1, 132.4, 83});
    born = page.check_box({153.2, 74, 161.2, 82});
    page.line(kBorn, {165.6, 76, 290, 83});
    blind = page.check_box({304.4, 74, 312.4, 82});
    page.line(kBlind, {316.8, 76, 350, 83});
  }
};

void the_label_after_a_box_is_not_the_prompt_of_the_row_under_it() {
  TwoLines lines;
  const auto with = lines.page.keyed({.option_labels = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, lines.itemizes), kItemizes, "the box by the label after it");
  require_equal(key_of(with, lines.born), kBorn, "the boxes under it by their own labels");
  require_equal(key_of(with, lines.blind), kBlind, "each its own");

  const auto without = lines.page.keyed({});
  require_equal(key_of(without, lines.itemizes), std::string("12b"),
                "with the option off the box is left with the number of its line");
}

void a_text_over_a_row_of_boxes_that_follows_no_box_stays_their_prompt() {
  // The same two boxes under a question that no box stands before.
  Page page;
  page.line("12d Check all that apply to you", {91.9, 64, 260.8, 71});
  const int born = page.check_box({153.2, 74, 161.2, 82});
  page.line(kBorn, {165.6, 76, 290, 83});
  const int blind = page.check_box({304.4, 74, 312.4, 82});
  page.line(kBlind, {316.8, 76, 350, 83});

  const auto with = page.keyed({.option_labels = true});
  require(hand_page::same_program(with, page.keyed({})), "the program is the same");
  require_equal(key_of(with, born), kBorn, "the boxes by their labels");
  require_equal(key_of(with, blind), kBlind, "each its own");
}

void a_text_far_after_a_box_is_not_held_to_be_its_label() {
  // The label of the first line set more than a line height after its box.
  TwoLines lines;
  lines.page.regions[1].box = {140, 64, 273.2, 71};
  lines.page.regions[1].cells[0].box = {140, 64, 273.2, 71};
  require(hand_page::same_program(lines.page.keyed({.option_labels = true}), lines.page.keyed({})),
          "the program is the same");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-option-labels-test",
      "the text right after a check box is its label, not the prompt of other boxes",
      {the_label_after_a_box_is_not_the_prompt_of_the_row_under_it,
       a_text_over_a_row_of_boxes_that_follows_no_box_stays_their_prompt,
       a_text_far_after_a_box_is_not_held_to_be_its_label});
}
