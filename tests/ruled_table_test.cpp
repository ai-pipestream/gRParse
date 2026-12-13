// The grid a table's printed rules draw (ruled_table.h): which rules make a
// grid, where spanning cells come from, how open sides close, and when the
// rules only frame groups of rows or columns and the structure model's
// cells stay.
#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "grparse/ruled_table.h"
#include "support/check.h"

namespace {

using grparse::LayoutRegion;
using grparse::OcrLine;
using grparse::OcrPage;
using grparse::PrintedRule;
using grparse::StructuredCell;
using grparse_test::require;
using grparse_test::require_equal;

PrintedRule across(double y, double from, double to) { return {true, y, from, to}; }
PrintedRule down(double x, double from, double to) { return {false, x, from, to}; }

OcrLine word(std::string text, int left, int top, int width = 30, int height = 10) {
  return OcrLine{std::move(text),
                 {{left, top}, {left + width, top}, {left + width, top + height}, {left, top + height}},
                 std::nullopt};
}

// A page at one pixel per point with a table region at (100,100)-(400,300).
OcrPage page_with(std::vector<PrintedRule> rules, std::vector<OcrLine> lines = {}) {
  OcrPage page{1000, 1000, std::move(lines)};
  page.printed_rules = {1.0, std::move(rules)};
  page.regions = {LayoutRegion{"table", 0.9F, 100, 100, 400, 300}};
  return page;
}

// The frame, columns at 200 and 300, rows at 150, 200 and 250.
std::vector<PrintedRule> full_grid() {
  std::vector<PrintedRule> rules;
  for (const double y : {100.0, 150.0, 200.0, 250.0, 300.0}) rules.push_back(across(y, 100, 400));
  for (const double x : {100.0, 200.0, 300.0, 400.0}) rules.push_back(down(x, 100, 300));
  return rules;
}

const StructuredCell* cell_at(const std::vector<StructuredCell>& cells, int row, int col) {
  const auto found = std::find_if(cells.begin(), cells.end(), [&](const StructuredCell& cell) {
    return cell.row == row && cell.col == col;
  });
  return found == cells.end() ? nullptr : &*found;
}

std::pair<int, int> size_of(const std::vector<StructuredCell>& cells) {
  int rows = 0;
  int cols = 0;
  for (const StructuredCell& cell : cells) {
    rows = std::max(rows, cell.row + cell.row_span);
    cols = std::max(cols, cell.col + cell.col_span);
  }
  return {rows, cols};
}

void verify_a_full_frame_gives_its_grid() {
  const OcrPage page = page_with(full_grid());
  const auto cells = grparse::ruled_table_cells(page, page.regions[0]);
  require(cells.has_value(), "a framed grid of rules is a ruled table");
  require(size_of(*cells) == std::pair<int, int>{4, 3}, "four rows by three columns");
  require_equal(cells->size(), size_t{12}, "one cell per printed cell");
  const StructuredCell* middle = cell_at(*cells, 1, 1);
  require(middle != nullptr && middle->left == 200 && middle->top == 150 &&
              middle->right == 300 && middle->bottom == 200 && middle->row_span == 1 &&
              middle->col_span == 1,
          "a cell's box runs from rule to rule");
  for (const StructuredCell& cell : *cells) {
    require(cell.header == (cell.row == 0), "the first row is the header, the rest the body");
  }
}

void verify_open_sides_close_at_the_region() {
  // No frame: only the inner rules, as on a form whose table runs to the
  // margins. The region's box closes the outer cells.
  std::vector<PrintedRule> rules;
  for (const double y : {150.0, 200.0, 250.0}) rules.push_back(across(y, 100, 400));
  for (const double x : {200.0, 300.0}) rules.push_back(down(x, 100, 300));
  const OcrPage page = page_with(rules);
  const auto cells = grparse::ruled_table_cells(page, page.regions[0]);
  require(cells.has_value(), "inner rules alone still draw the grid");
  require(size_of(*cells) == std::pair<int, int>{4, 3}, "the open sides add the outer bands");
  const StructuredCell* corner = cell_at(*cells, 0, 0);
  require(corner != nullptr && corner->left == 100 && corner->top == 100 &&
              corner->right == 200 && corner->bottom == 150,
          "an open corner cell closes at the region's box");
}

void verify_a_frame_a_little_off_the_region_is_the_frame() {
  // The layout box is a detection: 4 points inside the printed frame on the
  // left, 3 outside it at the top. Neither leaves a sliver band.
  std::vector<PrintedRule> rules = full_grid();
  OcrPage page = page_with(rules);
  page.regions[0].left = 104;
  page.regions[0].top = 97;
  const auto cells = grparse::ruled_table_cells(page, page.regions[0]);
  require(cells.has_value() && size_of(*cells) == std::pair<int, int>{4, 3},
          "the frame rule near the region's side is that side");
  const StructuredCell* corner = cell_at(*cells, 0, 0);
  require(corner != nullptr && corner->left == 100 && corner->top == 100,
          "and the cell starts at the printed rule");
}

void verify_a_region_over_a_framed_table_adds_no_empty_band() {
  // The layout box runs 10 points past the printed frame on every side,
  // more than a frame rule's own tolerance. Nothing is printed or ruled in
  // that strip: it is no row or column of the table, and the header stays
  // the first printed row.
  OcrPage page = page_with(full_grid(), {word("Head", 110, 120), word("12.5", 110, 170)});
  page.regions[0] = LayoutRegion{"table", 0.9F, 90, 90, 410, 310};
  const auto cells = grparse::ruled_table_cells(page, page.regions[0]);
  require(cells.has_value() && size_of(*cells) == std::pair<int, int>{4, 3},
          "the frame closes the table, not the layout box around it");
  const StructuredCell* head = cell_at(*cells, 0, 0);
  require(head != nullptr && head->top == 100 && head->left == 100 && head->header,
          "the first printed row is the header");
  const StructuredCell* body = cell_at(*cells, 1, 0);
  require(body != nullptr && !body->header, "the row under it is body");
}

void verify_a_rule_that_stops_short_leaves_a_spanning_cell() {
  // The rule at x=300 starts under the first row: the header cell above it
  // spans both columns. The rule at y=200 stops at x=200: the first column's
  // cell spans rows 1 and 2.
  std::vector<PrintedRule> rules;
  for (const double y : {100.0, 150.0, 250.0, 300.0}) rules.push_back(across(y, 100, 400));
  rules.push_back(across(200, 200, 400));
  for (const double x : {100.0, 200.0, 400.0}) rules.push_back(down(x, 100, 300));
  rules.push_back(down(300, 150, 300));
  const OcrPage page = page_with(rules);
  const auto cells = grparse::ruled_table_cells(page, page.regions[0]);
  require(cells.has_value(), "short rules still draw a grid");
  require(size_of(*cells) == std::pair<int, int>{4, 3}, "the grid keeps every band");
  const StructuredCell* head = cell_at(*cells, 0, 1);
  require(head != nullptr && head->col_span == 2 && head->right == 400,
          "no rule under the header's middle: one cell across two columns");
  const StructuredCell* tall = cell_at(*cells, 1, 0);
  require(tall != nullptr && tall->row_span == 2 && tall->bottom == 250,
          "no rule across the first column: one cell down two rows");
  require_equal(cells->size(), size_t{10}, "twelve grid positions, two of them joined away");
}

void verify_a_spanning_header_takes_its_sub_headers_with_it() {
  // Row 0: a header across columns 1 and 2. Row 1: their own sub-headers.
  // Column 0's header runs down both rows, so no row boundary is free of a
  // crossing cell until the one under row 1: both rows are the header.
  std::vector<PrintedRule> rules;
  for (const double y : {100.0, 200.0, 250.0, 300.0}) rules.push_back(across(y, 100, 400));
  rules.push_back(across(150, 200, 400));
  for (const double x : {100.0, 200.0, 400.0}) rules.push_back(down(x, 100, 300));
  rules.push_back(down(300, 150, 300));
  const OcrPage page = page_with(rules);
  const auto cells = grparse::ruled_table_cells(page, page.regions[0]);
  require(cells.has_value(), "a two-level header is a ruled table");
  const StructuredCell* over = cell_at(*cells, 0, 1);
  const StructuredCell* label = cell_at(*cells, 0, 0);
  const StructuredCell* sub = cell_at(*cells, 1, 2);
  require(over != nullptr && over->col_span == 2 && over->header, "the spanning header");
  require(label != nullptr && label->row_span == 2 && label->header,
          "the header that runs down both rows");
  require(sub != nullptr && sub->header, "the sub-header row is header too");
  const StructuredCell* body = cell_at(*cells, 2, 0);
  require(body != nullptr && !body->header, "the body starts under the header block");
}

void verify_a_double_rule_is_one_grid_line() {
  std::vector<PrintedRule> rules = full_grid();
  rules.push_back(across(152, 100, 400));
  const OcrPage page = page_with(rules);
  const auto cells = grparse::ruled_table_cells(page, page.regions[0]);
  require(cells.has_value() && size_of(*cells) == std::pair<int, int>{4, 3},
          "two rules two points apart leave no sliver row");
}

void verify_too_few_rules_are_no_grid() {
  // Rules over and under the header and at the foot, no column rule: the
  // common printed table. Its columns are not drawn, so nothing is read.
  const OcrPage booktabs = page_with({across(100, 100, 400), across(150, 100, 400),
                                      across(300, 100, 400)});
  require(!grparse::ruled_table_cells(booktabs, booktabs.regions[0]).has_value(),
          "horizontal rules alone draw no columns");
  // A frame and nothing inside.
  const OcrPage framed = page_with({across(100, 100, 400), across(300, 100, 400),
                                    down(100, 100, 300), down(400, 100, 300)});
  require(!grparse::ruled_table_cells(framed, framed.regions[0]).has_value(),
          "a frame alone is one cell, not a table");
  const OcrPage none = page_with({});
  require(!grparse::ruled_table_cells(none, none.regions[0]).has_value(),
          "a page without rules has no ruled table");
  // Rules of another part of the page.
  const OcrPage elsewhere = page_with({across(500, 100, 400), across(550, 100, 400),
                                       down(200, 500, 600), down(300, 500, 600)});
  require(!grparse::ruled_table_cells(elsewhere, elsewhere.regions[0]).has_value(),
          "rules outside the region are not the table's");
}

void verify_a_ruled_area_that_is_no_rectangle_is_no_grid() {
  // The rule at y=200 runs from the left to x=300 only and the rule at
  // x=300 from y=200 down only: the area right of and above them is an L.
  std::vector<PrintedRule> rules = {across(100, 100, 400), across(300, 100, 400),
                                    down(100, 100, 300),   down(400, 100, 300),
                                    down(200, 100, 300),   across(200, 100, 300),
                                    down(300, 200, 300)};
  const OcrPage page = page_with(rules);
  require(!grparse::ruled_table_cells(page, page.regions[0]).has_value(),
          "an L-shaped area is not a cell, and the table is left to the model");
}

// Model cells for a 4 x 3 table whose every row holds text in each column.
std::vector<StructuredCell> model_rows(int rows, int first_top, int pitch) {
  std::vector<StructuredCell> cells;
  for (int row = 0; row < rows; ++row) {
    for (int col = 0; col < 3; ++col) {
      const int left = 110 + 100 * col;
      const int top = first_top + pitch * row;
      cells.push_back({row, col, 1, 1, row == 0, left, top, left + 60, top + 14});
    }
  }
  return cells;
}

std::vector<OcrLine> words_in(const std::vector<StructuredCell>& cells) {
  std::vector<OcrLine> lines;
  for (const StructuredCell& cell : cells) lines.push_back(word("12.5", cell.left + 5, cell.top + 2));
  return lines;
}

void verify_rules_around_groups_of_rows_keep_the_model() {
  // A frame, column rules and one rule under the header: the three body
  // rows share one ruled band. The model saw them, each with text in every
  // column, so the rules are not the grid.
  const std::vector<PrintedRule> rules = {
      across(100, 100, 400), across(150, 100, 400), across(300, 100, 400), down(100, 100, 300),
      down(200, 100, 300),   down(300, 100, 300),   down(400, 100, 300)};
  std::vector<StructuredCell> seen = model_rows(4, 115, 45);
  OcrPage page = page_with(rules, words_in(seen));
  page.regions[0].structured_cells = seen;
  require(!grparse::ruled_table_cells(page, page.regions[0]).has_value(),
          "several model rows with text across columns inside one ruled row: the model's grid stays");

  // The same rules without a model's cells give their two rows.
  page.regions[0].structured_cells.clear();
  const auto alone = grparse::ruled_table_cells(page, page.regions[0]);
  require(alone.has_value() && size_of(*alone) == std::pair<int, int>{2, 3},
          "with no model cells to say otherwise the rules are read as drawn");
}

void verify_a_wrapped_line_the_model_split_off_proves_nothing() {
  // The full grid; the model made a fifth row out of the second line of one
  // wrapped cell. A row with text in a single column is no table row.
  std::vector<StructuredCell> seen = model_rows(4, 115, 50);
  seen.push_back({4, 0, 1, 1, false, 110, 180, 170, 194});
  OcrPage page = page_with(full_grid(), words_in(seen));
  page.regions[0].structured_cells = seen;
  const auto cells = grparse::ruled_table_cells(page, page.regions[0]);
  require(cells.has_value() && size_of(*cells) == std::pair<int, int>{4, 3},
          "the printed grid stands against a row the model split off one cell");
}

void verify_a_ruled_column_with_a_clear_gutter_is_several_columns() {
  // Row rules and one column rule at x=200; right of it the body cells each
  // hold two numbers far apart, at the same places on every row.
  std::vector<PrintedRule> rules;
  for (const double y : {100.0, 150.0, 200.0, 250.0, 300.0}) rules.push_back(across(y, 100, 400));
  for (const double x : {100.0, 200.0, 400.0}) rules.push_back(down(x, 100, 300));
  std::vector<OcrLine> lines = {word("Name", 110, 120), word("Low", 210, 120), word("High", 340, 120)};
  for (const int top : {170, 220, 270}) {
    lines.push_back(word("row", 110, top));
    lines.push_back(word("1.0", 210, top));
    lines.push_back(word("9.0", 340, top));
  }
  const OcrPage page = page_with(rules, lines);
  require(!grparse::ruled_table_cells(page, page.regions[0]).has_value(),
          "text in two aligned groups inside one ruled column: the rules do not draw the columns");

  // One running sentence per cell has no such gutter.
  std::vector<OcrLine> prose = {word("Name", 110, 120), word("Notes", 210, 120)};
  for (const int top : {170, 220, 270}) {
    prose.push_back(word("row", 110, top));
    for (int at = 0; at < 5; ++at) prose.push_back(word("word", 210 + 36 * at, top));
  }
  const OcrPage text = page_with(rules, prose);
  require(grparse::ruled_table_cells(text, text.regions[0]).has_value(),
          "a cell of running text is one column");
}

void verify_the_scale_carries_the_tolerances() {
  // The same table at 200 DPI: every length times 200/72.
  const double unit = 200.0 / 72.0;
  std::vector<PrintedRule> rules = full_grid();
  rules.push_back(across(152, 100, 400));
  for (PrintedRule& rule : rules) {
    rule.at *= unit;
    rule.start *= unit;
    rule.end *= unit;
  }
  OcrPage page{2000, 2000, {}};
  page.printed_rules = {unit, rules};
  page.regions = {LayoutRegion{"table", 0.9F, static_cast<int>(104 * unit), static_cast<int>(97 * unit),
                               static_cast<int>(400 * unit), static_cast<int>(300 * unit)}};
  const auto cells = grparse::ruled_table_cells(page, page.regions[0]);
  require(cells.has_value() && size_of(*cells) == std::pair<int, int>{4, 3},
          "tolerances are in points, whatever the render scale");
}

void verify_pieces_join_into_rules() {
  // A border drawn cell by cell, in any order, with a crossing rule's width
  // between the pieces; a tick; and a second line a point off the first.
  const std::vector<PrintedRule> joined = grparse::join_printed_rules(
      {across(100, 201, 300), across(100, 100, 199), across(100.5, 301, 400), across(100, 500, 503),
       down(100, 100, 200), across(140, 100, 400)},
      1.0);
  require_equal(joined.size(), size_t{3}, "three rules: the joined border, the other line, the vertical");
  const auto border = std::find_if(joined.begin(), joined.end(), [](const PrintedRule& rule) {
    return rule.horizontal && rule.at < 101;
  });
  require(border != joined.end() && border->start == 100 && border->end == 400,
          "collinear pieces a rule's width apart are one rule");
  require(std::none_of(joined.begin(), joined.end(),
                       [](const PrintedRule& rule) { return rule.start >= 500; }),
          "a mark shorter than a tick is dropped");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("ruled-table-test", {
      verify_a_full_frame_gives_its_grid,
      verify_open_sides_close_at_the_region,
      verify_a_frame_a_little_off_the_region_is_the_frame,
      verify_a_region_over_a_framed_table_adds_no_empty_band,
      verify_a_rule_that_stops_short_leaves_a_spanning_cell,
      verify_a_spanning_header_takes_its_sub_headers_with_it,
      verify_a_double_rule_is_one_grid_line,
      verify_too_few_rules_are_no_grid,
      verify_a_ruled_area_that_is_no_rectangle_is_no_grid,
      verify_rules_around_groups_of_rows_keep_the_model,
      verify_a_wrapped_line_the_model_split_off_proves_nothing,
      verify_a_ruled_column_with_a_clear_gutter_is_several_columns,
      verify_the_scale_carries_the_tolerances,
      verify_pieces_join_into_rules,
  });
}
