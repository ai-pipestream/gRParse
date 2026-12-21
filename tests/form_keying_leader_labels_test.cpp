// A line the layout took for page furniture and a leader of dots ties to
// its box (AssignOptions::leader_labels), on hand-built pages. The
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

const std::string kLine = "48 Total other expenses. Enter here and on line 27b";

// The last line of a page: its text, which the layout took for the page's
// footer, and the box at the end of the line.
struct LastLine {
  Page page;
  int amount = -1;

  LastLine() {
    page.line(kLine, {41.5, 736, 243.5, 743}, fk::Label::kPageFooter);
    amount = page.field({490.6, 732.5, 576, 743.5});
    page.line("Schedule C (Form 1040) 2026", {470, 749, 576, 756}, fk::Label::kPageFooter);
  }

  // Dots set 12 points apart from `from` to `to`.
  void dots(double from, double to) {
    for (double x = from; x <= to; x += 12) page.line(".", {x, 736.1, x + 2.2, 743});
  }
};

void the_last_line_of_a_page_names_the_box_its_leader_runs_to() {
  LastLine last;
  last.dots(252, 444);
  last.page.line(". 48", {456, 736, 483.2, 743});

  const auto with = last.page.keyed({.leader_labels = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, last.amount), kLine, "the box by the line the leader ends");

  require(key_of(last.page.keyed({}), last.amount).empty(),
          "with the option off the box has no key");
}

void a_leader_in_one_piece_ties_as_well() {
  LastLine last;
  last.page.line(". . . . . . . . . . . . . . . . . 48", {252, 736, 483.2, 743});
  require_equal(key_of(last.page.keyed({.leader_labels = true}), last.amount), kLine,
                "the box by the line the leader ends");
}

void furniture_without_a_leader_to_the_field_stays_weak() {
  {
    // The line and the box with nothing printed between them.
    LastLine last;
    const auto with = last.page.keyed({.leader_labels = true});
    require(key_of(with, last.amount).empty(), "a footer beside a field is no label");
    require(hand_page::same_program(with, last.page.keyed({})), "and the program is the same");
  }
  {
    // Dots that stop half way to the box.
    LastLine last;
    last.dots(252, 348);
    const auto with = last.page.keyed({.leader_labels = true});
    require(key_of(with, last.amount).empty(), "a leader that ends far before the box ties nothing");
    require(hand_page::same_program(with, last.page.keyed({})), "and the program is the same");
  }
  {
    // Dots that start far after the text.
    LastLine last;
    last.dots(396, 480);
    const auto with = last.page.keyed({.leader_labels = true});
    require(key_of(with, last.amount).empty(), "a leader that starts far after the text ties nothing");
  }
  {
    // One full stop, and the number of the line.
    LastLine last;
    last.page.line(". 48", {456, 736, 483.2, 743});
    const auto with = last.page.keyed({.leader_labels = true});
    require(key_of(with, last.amount).empty(), "one dot is no leader");
  }
  {
    // A leader on the line over the footer's.
    LastLine last;
    for (double x = 252; x <= 480; x += 12) last.page.line(".", {x, 724.1, x + 2.2, 731});
    const auto with = last.page.keyed({.leader_labels = true});
    require(key_of(with, last.amount).empty(), "a leader of another line ties nothing");
  }
}

void a_footnote_is_no_label_with_a_leader_either() {
  Page page;
  page.line("* See the instructions for line 48", {41.5, 736, 243.5, 743}, fk::Label::kFootnote);
  for (double x = 252; x <= 480; x += 12) page.line(".", {x, 736.1, x + 2.2, 743});
  const int field = page.field({490.6, 732.5, 576, 743.5});
  require(key_of(page.keyed({.leader_labels = true}), field).empty(), "a footnote is no label");
}

void a_page_without_furniture_is_keyed_as_before() {
  Page page;
  page.line("1 Gross receipts or sales", {41.5, 100, 160, 107});
  for (double x = 168; x <= 444; x += 12) page.line(".", {x, 100.1, x + 2.2, 107});
  page.line(". 1", {456, 100, 483.2, 107});
  page.field({490.6, 96.5, 576, 107.5});
  page.line("2 Returns and allowances", {41.5, 112, 160, 119});
  page.field({490.6, 108.5, 576, 119.5});
  require(hand_page::same_program(page.keyed({.leader_labels = true}), page.keyed({})),
          "ordinary labels cost what they did");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-leader-labels-test",
      "a line a dot leader ties to its box is the box's label, whatever the layout took it for",
      {the_last_line_of_a_page_names_the_box_its_leader_runs_to, a_leader_in_one_piece_ties_as_well,
       furniture_without_a_leader_to_the_field_stays_weak,
       a_footnote_is_no_label_with_a_leader_either, a_page_without_furniture_is_keyed_as_before});
}
