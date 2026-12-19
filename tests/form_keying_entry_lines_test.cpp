// The lines of one entry (AssignOptions::entry_lines,
// form_keying/entry_lines.h), on hand-built pages. The reference keying has
// no such step, so nothing here is compared with it: each case states the
// rule's answer, and that the page keeps the reference's answer while the
// option is off.

#include <algorithm>
#include <string>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::key_of;
using hand_page::Page;
namespace fk = grparse::form_keying;

// How many fields the assignment makes of the page's widgets.
size_t fields_of(const fk::Assignment& assignment) {
  return static_cast<size_t>(std::ranges::count_if(assignment.selected, [&](int index) {
    return assignment.candidates[static_cast<size_t>(index)].kind != fk::Kind::kChoiceGroup;
  }));
}

void the_line_under_a_name_is_the_address() {
  // A label over a line for the name and a taller one for the address, and
  // a sentence printed under the address.
  Page page;
  const std::string label = "Taxpayer name and address";
  const std::string sentence = "hereby appoints the following representative(s):";
  page.line(label, {36, 136, 130, 143});
  const int name = page.field({36, 144, 337.6, 156});
  const int address = page.field({36, 156, 337.6, 180});
  page.line("Daytime telephone number", {340, 160, 420, 167});
  page.field({338.4, 168, 460.8, 180});
  page.line(sentence, {36, 184, 260, 191});

  const auto with = page.keyed({.entry_lines = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, name), label, "the first line by the label");
  require_equal(key_of(with, address), label, "the line under it too");
  require_equal(fields_of(with), size_t{3},
                "each line a field of its own, beside the telephone number");

  const auto without = page.keyed({});
  require_equal(key_of(without, address), sentence,
                "with the option off the address takes the sentence under it");
  require(with.program.costs == without.program.costs && with.program.rows == without.program.rows,
          "the program is the same either way");
}

void a_blank_runs_on_in_full_lines() {
  // An option with a blank for its entry, and two full lines under the
  // blank that start at the margin.
  Page page;
  const std::string label = "Other acts authorized:";
  const int option = page.check_box({64.8, 710, 72.8, 718});
  page.line(label, {76, 710, 154, 717}, fk::Label::kCheckboxUnselected);
  const int first = page.field({158.4, 708, 576, 720});
  const int second = page.field({64.8, 720, 576, 732});
  const int third = page.field({64.8, 732, 576, 744});

  const auto with = page.keyed({.option_entries = true, .entry_lines = true});
  require_equal(key_of(with, option), label, "the option by its label");
  require_equal(key_of(with, first), label, "the blank by the option it is the entry of");
  require_equal(key_of(with, second), label, "the line under the blank");
  require_equal(key_of(with, third), label, "and the line under that");

  const auto without = page.keyed({.option_entries = true});
  require_equal(key_of(without, first), label, "with the option off the blank is named");
  require(key_of(without, second).empty() && key_of(without, third).empty(),
          "and the lines under it have no key");
}

void a_line_with_text_of_its_own_is_no_continuation() {
  {
    // Amount boxes set one under the other, each with its label before it.
    Page page;
    page.line("1 Wages", {72, 103, 110, 110});
    page.field({480, 100, 576, 112});
    page.line("2 Tips", {72, 115, 100, 122});
    page.field({480, 112, 576, 124});
    const auto with = page.keyed({.entry_lines = true});
    const auto without = page.keyed({});
    require(with.selected == without.selected, "labelled lines stay fields of their own");
  }
  {
    // A text printed inside the lower field.
    Page page;
    page.line("Name", {36, 136, 60, 143});
    page.field({36, 144, 300, 156});
    page.line("Apt. no.", {40, 158, 70, 165});
    page.field({36, 156, 300, 180});
    const auto with = page.keyed({.entry_lines = true});
    require(with.selected == page.keyed({}).selected, "a field with text in it stays");
  }
}

void fields_that_are_not_set_as_lines_of_one_entry_stay() {
  const std::string label = "Name and address";
  const std::string note = "(Note: only two representatives receive notices.)";
  const auto page_with = [&](const fk::Box& lower, bool check_box = false) {
    Page page;
    page.line(label, {36, 136, 110, 143});
    page.field({36, 144, 300, 156});
    if (check_box) {
      page.check_box(lower);
    } else {
      page.field(lower);
    }
    page.line(note, {36, lower.b + 4, 260, lower.b + 11});
    return page;
  };
  for (const auto& [lower, check_box, what] :
       {std::tuple{fk::Box{36, 162, 300, 186}, false, "a field set apart from the one over it"},
        std::tuple{fk::Box{36, 156, 250, 180}, false, "a field that ends short of it"},
        std::tuple{fk::Box{60, 156, 300, 180}, false, "a field that starts inside it"},
        std::tuple{fk::Box{36, 156, 300, 180}, true, "a check box"}}) {
    const Page page = page_with(lower, check_box);
    require(page.keyed({.entry_lines = true}).selected == page.keyed({}).selected,
            std::string(what) + " is keyed as without the option");
  }

  // An entry whose first line has no key gives its lines none.
  Page bare;
  bare.field({36, 144, 300, 156});
  const int second = bare.field({36, 156, 300, 180});
  require(key_of(bare.keyed({.entry_lines = true}), second).empty(),
          "the line of an entry without a key has none");
}

void lines_that_share_a_head_already_stay_fields_of_their_own() {
  // Three like rows under one head: each is a field named by the head.
  Page page;
  const std::string head = "Description of matter";
  page.line(head, {40, 530, 140, 537});
  page.field({36, 540, 300, 564});
  page.field({36, 564, 300, 588});
  page.field({36, 588, 300, 612});

  const auto with = page.keyed({.entry_lines = true});
  const auto without = page.keyed({});
  require(with.selected == without.selected, "rows that share their head stay as they are");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-entry-lines-test", "the lines of one entry share the entry's label",
      {the_line_under_a_name_is_the_address, a_blank_runs_on_in_full_lines,
       a_line_with_text_of_its_own_is_no_continuation,
       fields_that_are_not_set_as_lines_of_one_entry_stay,
       lines_that_share_a_head_already_stay_fields_of_their_own});
}
