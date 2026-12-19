// Neighbours that can each be read from one side only
// (AssignOptions::printed_sides), on hand-built pages. The reference keying
// has no such step, so nothing here is compared with it: each case states
// the rule's answer, and that the page keeps the reference's answer while
// the option is off.

#include <string>
#include <vector>

#include "../src/form_keying/assign.h"
#include "support/check.h"

namespace {

namespace fk = grparse::form_keying;
using grparse_test::require;
using grparse_test::require_equal;

struct Page {
  std::vector<fk::Widget> widgets;
  std::vector<fk::Region> regions;

  // A layout block of one printed line.
  void line(const std::string& text, const fk::Box& box, fk::Label label = fk::Label::kText) {
    fk::Region region;
    region.id = static_cast<int>(regions.size());
    region.label = label;
    region.box = box;
    region.cells.push_back(fk::TextCell{0, text, box});
    regions.push_back(region);
  }

  // A check box at (left, top), 8 points square; returns its position.
  int box(double left, double top) {
    fk::Widget widget;
    widget.box = {left, top, left + 8, top + 8};
    widget.text = "Off";
    widget.button = true;
    widgets.push_back(widget);
    return static_cast<int>(widgets.size()) - 1;
  }

  // A check box with its label to the right, in one check box block.
  int labelled_box(const std::string& text, double left, double top, double width) {
    fk::Region region;
    region.id = static_cast<int>(regions.size());
    region.label = fk::Label::kCheckboxUnselected;
    region.box = {left, top, left + 11 + width, top + 8.5};
    region.cells.push_back(
        fk::TextCell{0, text, {left + 11, top + 1.5, left + 11 + width, top + 8.5}});
    regions.push_back(region);
    return box(left, top);
  }

  // A text widget; returns its position.
  int field(const fk::Box& at) {
    fk::Widget widget;
    widget.box = at;
    widgets.push_back(widget);
    return static_cast<int>(widgets.size()) - 1;
  }

  fk::Assignment keyed(bool printed_sides) const {
    return fk::assign(widgets, regions, {}, {},
                      {.time_limit_seconds = 60.0, .printed_sides = printed_sides});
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

// Three questions down a page, the answer boxes in one column at the right
// margin: Yes and No boxes for the first and the third, each inside its own
// label, and a single box for the second, which only the question names.
struct Questions {
  Page page;
  int yes_first = 0;
  int lone = 0;
  int yes_third = 0;
};

Questions three_questions() {
  Questions made;
  Page& page = made.page;
  page.line("G Did you take part in the business during the year?", {36.6, 219.5, 494.2, 226.5},
            fk::Label::kListItem);
  made.yes_first = page.labelled_box("Yes", 514.4, 218, 14.3);
  page.labelled_box("No", 550.4, 218, 10.8);
  page.line("H If you started the business this year, check here", {36.6, 231.5, 290.2, 238.5},
            fk::Label::kListItem);
  made.lone = page.box(514.4, 230);
  page.line("I Did you make any payments that need a return?", {38.4, 243.5, 410.2, 250.5},
            fk::Label::kListItem);
  made.yes_third = page.labelled_box("Yes", 514.4, 242, 14.3);
  page.labelled_box("No", 550.4, 242, 10.8);
  return made;
}

void a_lone_box_between_labelled_boxes_keeps_the_line_that_names_it() {
  const Questions made = three_questions();

  const fk::Assignment assignment = made.page.keyed(true);
  require_equal(assignment.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(assignment, made.lone),
                std::string("H If you started the business this year, check here"),
                "the box at the end of the line is named by the line");
  require_equal(key_of(assignment, made.yes_first), std::string("Yes"),
                "a box inside its label keeps the label");
  require_equal(key_of(assignment, made.yes_third), std::string("Yes"), "above and below");

  const fk::Assignment without = made.page.keyed(false);
  require_equal(key_of(without, made.lone), std::string(),
                "with the option off its neighbours' side prices the only key out");
  require_equal(key_of(without, made.yes_first), std::string("Yes"),
                "and the labelled boxes are keyed the same either way");
}

void a_field_with_a_choice_still_follows_its_neighbours() {
  // Three amount boxes in a column, a label on either side of the middle
  // one: the option leaves the cost in place wherever a side is chosen, so
  // the page is keyed as the reference keys it.
  Page page;
  page.line("Wages", {72, 102, 110, 112});
  page.field({160, 100, 260, 114});
  page.line("Tips", {72, 122, 100, 132});
  const int middle = page.field({160, 120, 260, 134});
  page.line("per week", {270, 122, 310, 132});
  page.line("Other", {72, 142, 104, 152});
  page.field({160, 140, 260, 154});

  const fk::Assignment with = page.keyed(true);
  const fk::Assignment without = page.keyed(false);
  require_equal(key_of(with, middle), std::string("Tips"),
                "the middle box reads left as the others do");
  require(with.selected == without.selected, "the same candidates are chosen either way");
  require(with.program.costs == without.program.costs &&
              with.program.rows == without.program.rows,
          "from the same program: no pair on this page has both sides printed");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-printed-sides-test",
      "neighbours with one side to read each pay nothing for reading different sides",
      {a_lone_box_between_labelled_boxes_keeps_the_line_that_names_it,
       a_field_with_a_choice_still_follows_its_neighbours});
}
