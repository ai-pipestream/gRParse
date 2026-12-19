// Which text is in a field's own printed cell, and which of two far labels
// is the nearer (AssignOptions::passing_lines, AssignOptions::nearer_keys),
// on hand-built pages. The reference keying has neither step, so nothing
// here is compared with it: each case states the rule's answer, and that
// the page keeps the reference's answer while the option is off.

#include <string>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;
using hand_page::Page;
using hand_page::same_program;

void a_blank_in_running_text_is_named_by_the_words_before_it() {
  // Three lines of running text, a blank at the end of the second and of
  // the third. Each blank is touched from above by the line before its
  // own.
  Page page;
  const std::string first = "Enter the total square footage of (a) your home:";
  const std::string second = "(b) the part of your home used for business:";
  const std::string above = "Attach Form 8829 unless using the simplified method. See instructions.";
  page.line(above, {72, 614, 560, 621});
  page.line(first, {72, 627, 345, 634});
  const int home = page.field({352.8, 624, 439.2, 636});
  page.line(second, {72, 639, 218, 646});
  const int business = page.field({223.2, 636, 316.8, 648});

  const auto with = page.keyed({.passing_lines = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, home), first, "the first blank by its line");
  require_equal(key_of(with, business), second,
                "the second blank by the words before it, not by the line passing over it");

  const auto without = page.keyed({});
  require_equal(key_of(without, home), above,
                "with the option off the line above each blank is its own cell: the first");
  require_equal(key_of(without, business), first, "and the second");
}

void a_label_over_its_box_is_the_cell_s_own_either_way() {
  // Boxed fields with the label in the top-left corner, and one whose label
  // starts a little left of it.
  Page page;
  page.line("First name", {72, 100, 112, 107});
  page.field({72, 108, 300, 122});
  page.line("Last name", {310, 100, 348, 107});
  page.field({310, 108, 540, 122});
  page.line("City or town", {60, 130, 110, 137});
  page.field({72, 138, 300, 152});

  require(same_program(page.keyed({.passing_lines = true}), page.keyed({})),
          "the page is keyed as it is without the option");
}

void the_nearer_of_two_far_labels_names_the_field() {
  // A note in the margin, half a line higher than the line it stands
  // beside, and the line's own label: both left of the amount box and both
  // farther from it than the distance cost counts.
  Page page;
  const std::string label = "20 Amount from Schedule 3, line 8";
  page.line("If you checked a box", {40, 214, 100, 220});
  page.line(label, {110, 219, 300, 226});
  const int amount = page.field({505, 216.5, 576, 227.5});

  const auto with = page.keyed({.nearer_keys = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, amount), label, "the line's own label");

  // Off, the two cost the same and the choice is the solver's.
  const auto without = page.keyed({});
  double note_cost = -1.0;
  double label_cost = -1.0;
  for (const auto& candidate : without.candidates) {
    const std::string& text = without.key_texts[static_cast<size_t>(candidate.key)].text;
    if (candidate.members.size() != 1) continue;
    (text == label ? label_cost : note_cost) = candidate.cost();
  }
  require(note_cost >= 0.0 && note_cost == label_cost,
          "with the option off the note and the label cost the same");
}

void labels_within_reach_cost_what_they_did() {
  Page page;
  page.line("Wages", {72, 103, 110, 110});
  page.field({120, 100, 220, 114});
  page.line("Tips", {72, 123, 100, 130});
  page.field({120, 120, 220, 134});

  require(same_program(page.keyed({.nearer_keys = true}), page.keyed({})),
          "the page is keyed as it is without the option");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-own-cell-test",
      "a line passing over a field is not its label, and the nearer of two far labels is",
      {a_blank_in_running_text_is_named_by_the_words_before_it,
       a_label_over_its_box_is_the_cell_s_own_either_way,
       the_nearer_of_two_far_labels_names_the_field, labels_within_reach_cost_what_they_did});
}
