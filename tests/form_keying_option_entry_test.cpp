// The blank after a check box label (AssignOptions::option_entries), on
// hand-built pages. The reference keying does not have this step, so
// nothing here is compared with it: each case states the rule's answer,
// and that the page keeps its answer while the option is off. The pages
// are keyed with AssignOptions::passing_lines throughout, as the fold keys
// them: the note over the blank is a line passing over it.

#include <string>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::fk::Label;
using hand_page::key_of;
using hand_page::Page;
using hand_page::same_program;

const char kOther[] = "Other (see instructions)";
const char kNote[] = "A disregarded entity should instead check the box of its owner.";

// A check box option with a blank after its label, a note that ends over
// the blank, a short field with its own label at the end of the line, and
// under them a column of boxed fields that read their labels from above.
Page options_page(double blank_starts) {
  Page page;
  page.line(kNote, {86, 220, 440, 227});
  // The option's block holds its check box, as the page reader hands it on.
  page.line(kOther, {73, 230, 159, 238}, Label::kCheckboxUnselected);
  page.check_box({73, 230, 81, 238});
  page.field({blank_starts, 228, 446, 240});
  page.line("code (if any)", {458, 230, 496, 237});
  page.field({513, 228, 576, 240});
  page.line("Address (number, street, and apt. or suite no.)", {60, 278, 250, 285});
  page.field({58, 286, 388, 300});
  page.line("City, state, and ZIP code", {60, 302, 160, 309});
  page.field({58, 310, 388, 324});
  page.line("List account number(s) here (optional)", {60, 326, 200, 333});
  page.field({58, 334, 388, 348});
  return page;
}

void the_blank_after_an_option_is_its_entry() {
  const Page page = options_page(162.4);

  const auto with = page.keyed({.passing_lines = true, .option_entries = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, 0), std::string(kOther), "the check box by its label");
  require_equal(key_of(with, 1), std::string(kOther), "and the blank after the label with it");
  require_equal(key_of(with, 2), std::string("code (if any)"), "the next field by its own");
  require_equal(key_of(with, 3), std::string("Address (number, street, and apt. or suite no.)"),
                "the fields under them keep the labels over them");

  const auto without = page.keyed({.passing_lines = true});
  require_equal(key_of(without, 0), std::string(kOther), "the check box keeps its label");
  require_equal(key_of(without, 1), std::string(kNote),
                "with the option off the blank takes the note that ends over it, as the "
                "fields under it read from above");
}

void a_blank_far_from_the_label_is_not_its_entry() {
  // The blank starts more than two line heights after the label's end.
  const Page page = options_page(190.0);
  require(same_program(page.keyed({.passing_lines = true, .option_entries = true}),
                       page.keyed({.passing_lines = true})),
          "the page is keyed as it is without the option");
}

void a_label_that_is_no_option_keeps_its_cost() {
  // The same line without a check box: a plain label before a blank.
  Page page;
  page.line(kNote, {86, 220, 440, 227});
  page.line(kOther, {73, 230, 159, 238});
  page.field({162.4, 228, 446, 240});
  page.line("Address (number, street, and apt. or suite no.)", {60, 278, 250, 285});
  page.field({58, 286, 388, 300});
  require(same_program(page.keyed({.passing_lines = true, .option_entries = true}),
                       page.keyed({.passing_lines = true})),
          "the page is keyed as it is without the option");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-option-entry-test",
      "the blank right after a check box label is that option's entry",
      {the_blank_after_an_option_is_its_entry, a_blank_far_from_the_label_is_not_its_entry,
       a_label_that_is_no_option_keeps_its_cost});
}
