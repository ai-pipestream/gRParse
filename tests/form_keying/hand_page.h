// A hand-built page for tests of the keying library's own rules: layout
// blocks of printed lines, text widgets and check boxes, in points from the page's
// top-left corner. Header only, and test-only: nothing under src/ or
// include/ may include it.
#ifndef GRPARSE_TESTS_FORM_KEYING_HAND_PAGE_H
#define GRPARSE_TESTS_FORM_KEYING_HAND_PAGE_H

#include <string>
#include <vector>

#include "../src/form_keying/assign.h"

namespace hand_page {

namespace fk = grparse::form_keying;

struct Page {
  std::vector<fk::Widget> widgets;
  std::vector<fk::Region> regions;
  // Printed rules, as thin boxes.
  std::vector<fk::Box> rules;

  // A layout block of one printed line.
  void line(const std::string& text, const fk::Box& box, fk::Label label = fk::Label::kText) {
    fk::Region region;
    region.id = static_cast<int>(regions.size());
    region.label = label;
    region.box = box;
    region.cells.push_back(fk::TextCell{0, text, box});
    regions.push_back(region);
  }

  // A printed rule from side to side at height `y`.
  void rule_across(double left, double right, double y) { rules.push_back({left, y, right, y}); }
  // An upright printed rule at `x`.
  void rule_down(double x, double top, double bottom) { rules.push_back({x, top, x, bottom}); }

  // A text widget; returns its position.
  int field(const fk::Box& at) {
    fk::Widget widget;
    widget.box = at;
    widgets.push_back(widget);
    return static_cast<int>(widgets.size()) - 1;
  }

  // A check box; returns its position.
  int check_box(const fk::Box& at) {
    fk::Widget widget;
    widget.box = at;
    widget.button = true;
    widgets.push_back(widget);
    return static_cast<int>(widgets.size()) - 1;
  }

  fk::Assignment keyed(const fk::AssignOptions& options) const {
    fk::AssignOptions with = options;
    with.time_limit_seconds = 60.0;
    return fk::assign(widgets, regions, {}, rules, with);
  }
};

// The key chosen for a widget; empty when it has none.
inline std::string key_of(const fk::Assignment& assignment, int widget) {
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

// Whether two assignments chose the same candidates from the same program.
inline bool same_program(const fk::Assignment& a, const fk::Assignment& b) {
  return a.selected == b.selected && a.program.costs == b.program.costs &&
         a.program.rows == b.program.rows;
}

}  // namespace hand_page

#endif  // GRPARSE_TESTS_FORM_KEYING_HAND_PAGE_H
