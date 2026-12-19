// A text printed across several fields of one line
// (AssignOptions::printed_across), on hand-built pages. The reference keying
// has no such step, so nothing here is compared with it: each case states
// the rule's answer, and that the page keeps the reference's answer while
// the option is off.

#include <algorithm>
#include <string>
#include <vector>

#include "../src/form_keying/assign.h"
#include "../src/form_keying/candidates.h"
#include "support/check.h"

namespace {

namespace fk = grparse::form_keying;
using grparse_test::require;
using grparse_test::require_equal;

struct Page {
  std::vector<fk::Widget> widgets;
  std::vector<fk::Region> regions;

  // A layout block of printed lines, one cell each.
  void block(const std::vector<std::pair<std::string, fk::Box>>& lines) {
    fk::Region region;
    region.id = static_cast<int>(regions.size());
    region.label = fk::Label::kText;
    region.box = lines.front().second;
    for (const auto& [text, box] : lines) {
      region.cells.push_back(fk::TextCell{static_cast<int>(region.cells.size()), text, box});
      region.box = {std::min(region.box.l, box.l), std::min(region.box.t, box.t),
                    std::max(region.box.r, box.r), std::max(region.box.b, box.b)};
    }
    regions.push_back(region);
  }

  // A text widget with the words printed inside it; returns its position.
  int field(const fk::Box& at, const std::vector<fk::Box>& printed = {}) {
    fk::Widget widget;
    widget.box = at;
    widget.printed = printed;
    widgets.push_back(widget);
    return static_cast<int>(widgets.size()) - 1;
  }

  fk::Assignment keyed(bool printed_across) const {
    return fk::assign(widgets, regions, {}, {},
                      {.time_limit_seconds = 60.0, .printed_across = printed_across});
  }
};

// The key chosen for a widget; empty when it has none.
std::string key_of(const fk::Assignment& assignment, int widget) {
  for (const int index : assignment.selected) {
    const fk::Candidate& candidate = assignment.candidates[static_cast<size_t>(index)];
    if (candidate.kind == fk::Kind::kChoiceGroup) continue;
    for (const int member : candidate.members) {
      if (assignment.values[static_cast<size_t>(member)].widget == widget) {
        return assignment.key_texts[static_cast<size_t>(candidate.key)].text;
      }
    }
  }
  return {};
}

void a_text_is_printed_in_a_field_that_holds_one_of_its_words() {
  fk::Value field;
  field.box = {460.8, 60.5, 482.4, 71.5};
  require(!fk::printed_in({385.2, 64.0, 480.2, 70.1}, field),
          "a field without a word inside holds no text, whatever crosses it");
  field.printed = {{462.1, 64.0, 480.2, 70.1}};
  require(fk::printed_in({385.2, 64.0, 480.2, 70.1}, field), "the text the word is the end of");
  require(fk::printed_in({300, 62, 560, 72}, field), "a text the word is in the middle of");
  require(!fk::printed_in({385.2, 64.0, 468.0, 70.1}, field),
          "not a text that ends in the word's first third");
  require(!fk::printed_in({385.2, 52.0, 480.2, 59.5}, field), "nor the text on the line above");
}

// A date in three boxes, the pattern printed across them in grey, and a
// note on the line above that touches the boxes.
struct Date {
  Page page;
  int month = 0;
  int day = 0;
  int year = 0;
};

Date a_date_in_three_boxes() {
  Date made;
  Page& page = made.page;
  page.block({{"See separate instructions.", {420.0, 52.0, 500.0, 59.5}}});
  page.block({{"Date of birth MM / DD / YYYY", {372.0, 64.0, 480.2, 70.1}}});
  made.month = page.field({417.6, 60.5, 432.0, 71.5}, {{418.6, 64.0, 430.8, 70.1}});
  made.day = page.field({439.2, 60.5, 453.6, 71.5}, {{441.5, 64.0, 451.4, 70.1}});
  // Wider than the other two, and the text ends two points before its end.
  made.year = page.field({460.8, 60.5, 482.4, 71.5}, {{462.1, 64.0, 480.2, 70.1}});
  return made;
}

void each_box_of_a_date_is_named_by_the_text_printed_across_them() {
  const Date made = a_date_in_three_boxes();
  const std::string printed = "Date of birth MM / DD / YYYY";

  const fk::Assignment assignment = made.page.keyed(true);
  require_equal(assignment.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(assignment, made.month), printed, "the first box");
  require_equal(key_of(assignment, made.day), printed, "the second box");
  require_equal(key_of(assignment, made.year), printed,
                "and the wider third box, which the text does not half cover");

  const fk::Assignment without = made.page.keyed(false);
  int named = 0;
  for (const int box : {made.month, made.day, made.year}) {
    if (key_of(without, box) == printed) ++named;
  }
  require_equal(named, 1, "with the option off the text names one box only");
}

void blanks_in_running_text_do_not_share_it() {
  // Two blanks in one printed line: the sentence is printed around them,
  // no word of it inside either.
  Page page;
  page.block({{"From                       to                       inclusive",
               {72, 101, 400, 109}}});
  page.field({100, 98, 190, 110});
  page.field({206, 98, 296, 110});

  const fk::Assignment with = page.keyed(true);
  const fk::Assignment without = page.keyed(false);
  require(with.selected == without.selected, "the same candidates are chosen either way");
  require(with.program.costs == without.program.costs &&
              with.program.rows == without.program.rows,
          "from the same program: the blanks hold no word");
}

void boxes_on_different_lines_are_keyed_as_before() {
  // A two-line note with a word of it in a box on each line. Each box has
  // the note inside it already, and the rule joins boxes along one line
  // only.
  Page page;
  page.block({{"Year YYYY of the first return", {72, 100, 230, 108}},
              {"and YYYY of the last", {72, 112, 180, 120}}});
  page.field({96, 98, 122, 110}, {{98, 100, 120, 108}});
  page.field({92, 110, 118, 122}, {{94, 112, 116, 120}});

  const fk::Assignment with = page.keyed(true);
  const fk::Assignment without = page.keyed(false);
  require(with.selected == without.selected, "the same candidates are chosen either way");
  require(with.program.costs == without.program.costs &&
              with.program.rows == without.program.rows,
          "from the same program: the boxes are on different lines");
}

void a_page_with_labels_beside_its_fields_is_keyed_as_before() {
  Page page;
  page.block({{"Wages", {72, 102, 110, 112}}});
  page.field({160, 100, 260, 114});
  page.block({{"Tips", {72, 122, 100, 132}}});
  const int middle = page.field({160, 120, 260, 134});
  page.block({{"Other", {72, 142, 104, 152}}});
  page.field({160, 140, 260, 154});

  const fk::Assignment with = page.keyed(true);
  const fk::Assignment without = page.keyed(false);
  require_equal(key_of(with, middle), std::string("Tips"), "the middle box reads left");
  require(with.selected == without.selected, "the same candidates are chosen either way");
  require(with.program.costs == without.program.costs &&
              with.program.rows == without.program.rows,
          "from the same program: no field holds a word");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-printed-across-test",
      "fields on one line share the text that is printed across them",
      {a_text_is_printed_in_a_field_that_holds_one_of_its_words,
       each_box_of_a_date_is_named_by_the_text_printed_across_them,
       blanks_in_running_text_do_not_share_it,
       boxes_on_different_lines_are_keyed_as_before,
       a_page_with_labels_beside_its_fields_is_keyed_as_before});
}
