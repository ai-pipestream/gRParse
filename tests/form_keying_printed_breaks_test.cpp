// A printed rule between two lines of a key (AssignOptions::printed_breaks),
// on hand-built pages. The reference keying has no such step, so nothing
// here is compared with it: each case states the rule's answer, and that
// the page keeps the reference's answer while the option is off.

#include <string>
#include <tuple>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;
using hand_page::Page;
namespace fk = grparse::form_keying;

const std::string kNote =
    "Complete this section only if you want to authorize the named individual.";
const std::string kLabel = "Designee's name";

// A note over a section, the label of the section's first field right under
// the note, and the field under its label.
struct Section {
  Page page;
  int field = -1;
};

Section section() {
  Section made;
  made.page.line(kNote, {90.4, 651, 575.3, 658});
  made.page.line(kLabel, {90.4, 662, 152, 669});
  made.field = made.page.field({87.4, 670, 431.2, 684});
  return made;
}

void a_rule_between_a_note_and_a_label_keeps_them_two_keys() {
  Section ruled = section();
  ruled.page.rule_across(86.2, 576.2, 660);
  ruled.page.rule_across(86.2, 576.2, 684);

  const auto with = ruled.page.keyed({.printed_breaks = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, ruled.field), kLabel, "the field by the label under the rule");

  const auto without = ruled.page.keyed({});
  require_equal(key_of(without, ruled.field), kNote + " " + kLabel,
                "with the option off the note and the label are one key");
}

void lines_without_a_rule_between_them_stay_one_key() {
  const Section plain = section();
  const auto with = plain.page.keyed({.printed_breaks = true});
  require_equal(key_of(with, plain.field), kNote + " " + kLabel,
                "two lines set under one another are one key");
  require(hand_page::same_program(with, plain.page.keyed({})),
          "a page without rules is keyed as without the option");
}

void a_rule_that_does_not_part_both_lines_breaks_nothing() {
  for (const auto& [left, right, y, what] :
       {std::tuple{86.2, 300.0, 660.0, "a rule that ends under the upper line"},
        std::tuple{200.0, 576.2, 660.0, "a rule that starts after the lower line"},
        std::tuple{86.2, 576.2, 649.0, "a rule over the upper line"},
        std::tuple{86.2, 576.2, 684.0, "a rule under the field"}}) {
    Section ruled = section();
    ruled.page.rule_across(left, right, y);
    require_equal(key_of(ruled.page.keyed({.printed_breaks = true}), ruled.field),
                  kNote + " " + kLabel, std::string(what) + " leaves the key whole");
  }
  // An upright rule beside the lines is no break either.
  Section ruled = section();
  ruled.page.rule_down(86.4, 648, 708);
  require_equal(key_of(ruled.page.keyed({.printed_breaks = true}), ruled.field),
                kNote + " " + kLabel, "an upright rule leaves the key whole");
}

void a_rule_in_pieces_that_touch_is_one_rule() {
  Section ruled = section();
  ruled.page.rule_across(86.2, 300, 660);
  ruled.page.rule_across(300, 576.2, 660);
  require_equal(key_of(ruled.page.keyed({.printed_breaks = true}), ruled.field), kLabel,
                "the pieces of one rule part the lines together");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-printed-breaks-test",
      "a printed rule between two lines keeps them two keys",
      {a_rule_between_a_note_and_a_label_keeps_them_two_keys,
       lines_without_a_rule_between_them_stay_one_key,
       a_rule_that_does_not_part_both_lines_breaks_nothing,
       a_rule_in_pieces_that_touch_is_one_rule});
}
