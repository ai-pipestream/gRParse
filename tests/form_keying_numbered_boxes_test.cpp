// A blank that carries a line's number is named by the block that begins
// with that number (AssignOptions::numbered_boxes), on hand-built pages.
// The reference keying has no such step, so nothing here is compared with
// it: each case states the rule's answer, and that the page keeps the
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

const std::string kThirty = "30 Expenses for business use of your home. Attach Form 8829 unless "
                            "using the simplified method. See instructions.";
const std::string kThirtyEnd = "in the instructions to figure the amount to enter on line 30 .";
const std::string kThirtyOne = "31 Net profit or (loss). Subtract line 30 from line 29.";
const std::string kLoss = "• If a loss, you must go to line 32.";

// Two numbered lines of a schedule: one that runs on for a paragraph
// before its box, and one that ends in a braced list of two cases. Each
// box has the line's number printed before it.
struct Schedule {
  Page page;
  int thirty = -1;
  int thirty_one = -1;

  explicit Schedule(const std::string& first_words = "30 Expenses for business use of your home.") {
    fk::Region paragraph;
    paragraph.id = static_cast<int>(page.regions.size());
    paragraph.label = fk::Label::kText;
    paragraph.box = {41.5, 608, 460.8, 624};
    paragraph.cells.push_back(fk::TextCell{0, first_words + " Attach Form 8829 unless",
                                           fk::Box{41.5, 608, 460.8, 615}});
    paragraph.cells.push_back(fk::TextCell{1, "using the simplified method. See instructions.",
                                           fk::Box{64.8, 617, 227.6, 624}});
    page.regions.push_back(paragraph);
    page.line(kThirtyEnd, {64.8, 651, 278.2, 658});
    page.line(". 30", {456, 651, 483.2, 659});
    thirty = page.field({490.6, 648, 576, 659.5});
    page.line(kThirtyOne, {41.5, 664, 240.8, 671});
    page.line("• If a profit, enter on Schedule 1, line 3.", {64.8, 678, 401.4, 685});
    page.line(kLoss, {64.8, 700, 186, 707});
    page.line("} 31", {450.2, 667.2, 483.2, 708.5});
    thirty_one = page.field({490.6, 696, 576, 707.5});
  }
};

void a_box_under_its_line_is_named_by_the_line_its_number_begins() {
  const Schedule schedule;
  const auto with = schedule.page.keyed({.numbered_boxes = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, schedule.thirty), kThirty, "the paragraph's box by its first block");
  require_equal(key_of(with, schedule.thirty_one), kThirtyOne,
                "the box behind the brace by the line over the list");

  const auto without = schedule.page.keyed({});
  require_equal(key_of(without, schedule.thirty), kThirtyEnd,
                "with the option off the end of the paragraph");
  require_equal(key_of(without, schedule.thirty_one), kLoss, "and the last case of the list");
  require(with.program.costs == without.program.costs && with.program.rows == without.program.rows,
          "the program is the same");
}

void a_number_that_begins_no_line_names_nothing() {
  // The paragraph is not numbered.
  const Schedule schedule("Expenses for business use of your home.");
  const auto with = schedule.page.keyed({.numbered_boxes = true});
  require_equal(key_of(with, schedule.thirty), kThirtyEnd, "the box as it was");
  require_equal(key_of(with, schedule.thirty_one), kThirtyOne, "the other box by its line");
}

void a_number_that_begins_two_blocks_names_nothing() {
  Schedule schedule;
  schedule.page.line("30 Expenses, continued from the page before", {41.5, 590, 300, 597});
  const auto with = schedule.page.keyed({.numbered_boxes = true});
  require_equal(key_of(with, schedule.thirty), kThirtyEnd, "the box as it was");
}

void a_line_that_names_another_field_is_left_to_it() {
  // Line 31 has a blank of its own on its row.
  Schedule schedule;
  const int own = schedule.page.field({245, 662, 330, 672});
  const auto with = schedule.page.keyed({.numbered_boxes = true});
  require_equal(key_of(with, own), kThirtyOne, "the blank after the line by the line");
  require_equal(key_of(with, schedule.thirty_one), kLoss, "the box behind the brace as it was");
}

void a_check_box_keeps_its_label() {
  Page page;
  page.line("32 If you have a loss, check the box that describes your investment.",
            {41.5, 718, 409.3, 725});
  page.line("32", {468, 730, 478, 737});
  const int box = page.check_box({493.6, 729, 501.6, 737});
  page.line("All investment is at risk.", {505, 730, 576, 737});
  const auto with = page.keyed({.numbered_boxes = true});
  require_equal(key_of(with, box), key_of(page.keyed({}), box), "the box as it was");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-numbered-boxes-test",
      "a blank that carries a line's number is named by the block that begins with it",
      {a_box_under_its_line_is_named_by_the_line_its_number_begins,
       a_number_that_begins_no_line_names_nothing, a_number_that_begins_two_blocks_names_nothing,
       a_line_that_names_another_field_is_left_to_it, a_check_box_keeps_its_label});
}
