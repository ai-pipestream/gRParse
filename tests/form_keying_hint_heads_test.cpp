// A hint is the head of its field's row or column (AssignOptions::
// hint_heads, form_keying/hint_heads.h), on hand-built pages. The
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

// The hint of the field of a widget; empty when it has none.
std::string hint_of(const fk::Assignment& assignment, int widget) {
  for (const int index : assignment.selected) {
    const fk::Candidate& candidate = assignment.candidates[static_cast<size_t>(index)];
    if (candidate.kind == fk::Kind::kChoiceGroup || !candidate.hint.has_value()) continue;
    for (const int member : candidate.members) {
      if (assignment.values[static_cast<size_t>(member)].widget == widget) {
        return assignment.key_texts[static_cast<size_t>(*candidate.hint)].text;
      }
    }
  }
  return {};
}

// Whether two assignments name every widget alike.
bool same_keys(const Page& page, const fk::Assignment& a, const fk::Assignment& b) {
  for (int widget = 0; widget < static_cast<int>(page.widgets.size()); ++widget) {
    if (key_of(a, widget) != key_of(b, widget)) return false;
  }
  return true;
}

// Three rows of two like blanks, a label before each row.
struct Grid {
  Page page;
  std::string rows[3] = {"(1) First name", "(2) Last name", "(3) SSN"};
  int fields[3][2];

  Grid() {
    for (int row = 0; row < 3; ++row) {
      const double top = 318.5 + 12 * row;
      page.line(rows[row], {93.6, top + 2.6, 136.5, top + 8.7});
      fields[row][0] = page.field({145, top, 251, top + 11});
      fields[row][1] = page.field({253, top, 359, top + 11});
    }
  }
};

void the_head_of_a_column_stays_the_hint() {
  // Two persons side by side, a head over each.
  Grid grid;
  grid.page.line("Dependent 1", {176.8, 309.6, 219.2, 315.6});
  grid.page.line("Dependent 2", {284.8, 309.6, 327.2, 315.6});

  const auto with = grid.page.keyed({.grid_lines = true, .hint_heads = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  for (int row = 0; row < 3; ++row) {
    require_equal(key_of(with, grid.fields[row][0]), grid.rows[row], "each field by its row");
    require_equal(hint_of(with, grid.fields[row][0]), std::string("Dependent 1"),
                  "hinted by its head");
    require_equal(hint_of(with, grid.fields[row][1]), std::string("Dependent 2"),
                  "each column its own");
  }
  // The first row keyed by the heads themselves: the head of a column
  // whose first field it names stays the head of the fields under it, and
  // the label of a row stays the hint of the field the head names.
  const auto heads_only = grid.page.keyed({.hint_heads = true});
  require_equal(key_of(heads_only, grid.fields[0][0]), std::string("Dependent 1"),
                "the first row by the heads");
  require_equal(hint_of(heads_only, grid.fields[0][0]), grid.rows[0], "hinted by its row");
  require_equal(hint_of(heads_only, grid.fields[1][0]), std::string("Dependent 1"),
                "the rows under it hinted by the head");
}

void the_label_of_another_field_is_no_head() {
  // The line printed over the first column ends in a blank of its own.
  Grid grid;
  const std::string label = "Combat pay election";
  grid.page.line(label, {150, 298, 245, 305});
  const int own = grid.page.field({253, 294, 330, 305});

  const auto without = grid.page.keyed({});
  const auto with = grid.page.keyed({.hint_heads = true});
  require_equal(key_of(with, own), label, "the line names its own blank");
  for (int row = 0; row < 3; ++row) {
    require_equal(hint_of(without, grid.fields[row][0]), label,
                  "with the option off the fields under it carry it as hint");
    require(hint_of(with, grid.fields[row][0]).empty(), "the label of a field heads no column");
  }
  require(same_keys(grid.page, with, without), "no key changes");
}

void a_line_across_the_page_is_no_head() {
  Grid grid;
  const std::string line =
      "Part II Expenses. Enter expenses for business use of your home only on line 30.";
  grid.page.line(line, {40, 298, 416, 305});
  const auto without = grid.page.keyed({});
  const auto with = grid.page.keyed({.hint_heads = true});
  for (int row = 0; row < 3; ++row) {
    require_equal(hint_of(without, grid.fields[row][0]), line,
                  "with the option off the fields under the line carry it as hint");
    require(hint_of(with, grid.fields[row][0]).empty(),
            "a line that runs far past the column heads nothing");
  }
  require(same_keys(grid.page, with, without), "no key changes");
}

void a_text_under_the_fields_is_no_head() {
  Grid grid;
  const std::string note = "See the instructions";
  grid.page.line(note, {150, 357, 245, 364});
  const auto without = grid.page.keyed({});
  const auto with = grid.page.keyed({.hint_heads = true});
  for (int row = 0; row < 3; ++row) {
    require_equal(hint_of(without, grid.fields[row][0]), note,
                  "with the option off the fields over the text carry it as hint");
    require(hint_of(with, grid.fields[row][0]).empty(),
            "a head stands over its column, not under it");
  }
  require(same_keys(grid.page, with, without), "no key changes");
}

void a_text_down_the_side_of_several_rows_is_no_rows_head() {
  // A block of entry lines, each with its label over it, and a text set
  // sideways down the margin beside them.
  Page page;
  page.line("Type or print clearly.", {35.6, 107, 47.5, 205});
  const std::string labels[][2] = {{"1 Legal name", "2 Trade name"},
                                   {"3 Executor", "4a Mailing address"},
                                   {"4b City", "5a Street address"}};
  int fields[3][2];
  for (int row = 0; row < 3; ++row) {
    const double top = 118 + 24 * row;
    page.line(labels[row][0], {53, top - 8, 150, top - 1});
    fields[row][0] = page.field({51.4, top, 294, top + 14});
    page.line(labels[row][1], {298, top - 8, 400, top - 1});
    fields[row][1] = page.field({296, top, 540, top + 14});
  }
  const auto without = page.keyed({});
  const auto with = page.keyed({.hint_heads = true});
  require_equal(hint_of(without, fields[0][0]), std::string("Type or print clearly."),
                "with the option off the margin text is the hint of the fields beside it");
  for (int row = 0; row < 3; ++row) {
    require(hint_of(with, fields[row][0]).empty(), "a text that runs past the row heads nothing");
    require(hint_of(with, fields[row][1]).empty(), "nor the fields farther along");
  }
  require(same_keys(page, with, without), "no key changes");
}

// A check box at (`left`, `top`) in the layout block of the label printed
// after it, as a page's layout has them; returns the box's position.
int option(Page* page, const std::string& label, double left, double top) {
  fk::Region region;
  region.id = static_cast<int>(page->regions.size());
  region.label = fk::Label::kCheckboxUnselected;
  region.box = {left, top, left + 100, top + 8};
  region.cells.push_back(fk::TextCell{0, label, {left + 12, top + 0.5, left + 100, top + 7.5}});
  page->regions.push_back(region);
  return page->check_box({left, top, left + 8, top + 8});
}

void the_question_over_a_block_of_check_boxes_stays() {
  Page page;
  const std::string question = "9a Type of entity (check only one box).";
  page.line(question, {36, 268, 448, 275});
  const std::string labels[][2] = {{"Sole proprietor", "Estate"},
                                   {"Partnership", "Plan administrator"},
                                   {"Corporation", "Trust"}};
  int boxes[3][2];
  for (int row = 0; row < 3; ++row) {
    const double top = 278 + 12 * row;
    boxes[row][0] = option(&page, labels[row][0], 60.8, top);
    boxes[row][1] = option(&page, labels[row][1], 334.4, top);
  }
  const auto without = page.keyed({});
  const auto with = page.keyed({.hint_heads = true});
  for (int row = 0; row < 3; ++row) {
    for (int column = 0; column < 2; ++column) {
      require_equal(key_of(with, boxes[row][column]), labels[row][column], "each box by its label");
      require_equal(hint_of(with, boxes[row][column]), hint_of(without, boxes[row][column]),
                    "hinted as with the option off");
    }
  }
  require_equal(hint_of(with, boxes[0][0]), question, "the question over the block is its head");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-hint-heads-test", "a hint is the head of its field's row or column",
      {the_head_of_a_column_stays_the_hint, the_label_of_another_field_is_no_head,
       a_line_across_the_page_is_no_head, a_text_under_the_fields_is_no_head,
       a_text_down_the_side_of_several_rows_is_no_rows_head,
       the_question_over_a_block_of_check_boxes_stays});
}
