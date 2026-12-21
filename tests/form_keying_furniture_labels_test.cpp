// A label the layout took for page furniture (AssignOptions::
// furniture_labels), on hand-built pages. The reference keying has no such
// step, so nothing here is compared with it: each case states the rule's
// answer, and that the page keeps the reference's answer while the option
// is off.

#include <string>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;
using hand_page::Page;
namespace fk = grparse::form_keying;

const std::string kLabel = "Name (not your trade name)";
const std::string kHeading = "Part 2: Tell us about your deposit schedule.";

void a_page_header_right_over_a_field_names_it() {
  // The name line a form repeats at the head of a page, and the heading
  // of the part that starts under it.
  Page page;
  page.line(kLabel, {36, 50, 124, 56.1}, fk::Label::kPageHeader);
  const int name = page.field({36, 58, 287, 72});
  page.line(kHeading, {39, 75, 368, 82.9}, fk::Label::kSectionHeader);

  const auto with = page.keyed({.furniture_labels = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, name), kLabel, "the field by the label set over it");

  const auto without = page.keyed({});
  require_equal(key_of(without, name), kHeading,
                "with the option off the field takes the heading under it");
}

void furniture_that_is_not_over_a_field_in_its_cell_stays_weak() {
  {
    // A running title two lines over a field.
    Page page;
    page.line("Form 941 (Rev. 3-2025)", {36, 30, 130, 37}, fk::Label::kPageHeader);
    const int field = page.field({36, 58, 287, 72});
    const auto with = page.keyed({.furniture_labels = true});
    require(key_of(with, field).empty(), "a header set apart from the field is no label");
    require(hand_page::same_program(with, page.keyed({})), "and the program is the same");
  }
  {
    // A footer touching the last field of the page from below.
    Page page;
    const int field = page.field({36, 700, 287, 714});
    page.line("Page 2", {36, 716, 60, 723}, fk::Label::kPageFooter);
    const auto with = page.keyed({.furniture_labels = true});
    require(key_of(with, field).empty(), "a footer under a field is no label");
    require(hand_page::same_program(with, page.keyed({})), "and the program is the same");
  }
  {
    // A footnote right over a field.
    Page page;
    page.line("* See the instructions.", {36, 50, 124, 56.1}, fk::Label::kFootnote);
    const int field = page.field({36, 58, 287, 72});
    const auto with = page.keyed({.furniture_labels = true});
    require(key_of(with, field).empty(), "a footnote is no label");
  }
}

void a_header_in_the_fields_printed_cell_names_it_at_a_distance() {
  // A ruled line with the label under its upper rule and the field on its
  // lower rule.
  Page page;
  page.rule_across(36, 576, 48);
  page.rule_across(36, 576, 84);
  page.rule_down(36, 48, 84);
  page.rule_down(576, 48, 84);
  page.line(kLabel, {40, 50, 128, 56.1}, fk::Label::kPageHeader);
  const int name = page.field({37, 70, 575, 84});

  const auto with = page.keyed({.printed_cells = true, .furniture_labels = true});
  require_equal(key_of(with, name), kLabel, "the field by the label printed in its cell");
  require(key_of(page.keyed({.printed_cells = true}), name).empty(),
          "with the option off the field has no key");
}

void a_page_without_furniture_is_keyed_as_before() {
  Page page;
  page.line("Name", {36, 50, 60, 57});
  page.field({36, 58, 287, 72});
  page.line("Address", {36, 76, 70, 83});
  page.field({36, 84, 287, 98});
  require(hand_page::same_program(page.keyed({.furniture_labels = true}), page.keyed({})),
          "ordinary labels cost what they did");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-furniture-labels-test",
      "a page header set over a field in the field's cell is its label",
      {a_page_header_right_over_a_field_names_it,
       furniture_that_is_not_over_a_field_in_its_cell_stays_weak,
       a_header_in_the_fields_printed_cell_names_it_at_a_distance,
       a_page_without_furniture_is_keyed_as_before});
}
