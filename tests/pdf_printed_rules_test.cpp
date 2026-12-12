// The rules read out of a PDF page's painted paths (src/pdf_printed_rules.h):
// which paths are rules, and where they land in the rendered page's frame.
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "../src/pdf_printed_rules.h"
#include "support/check.h"

namespace {

using grparse::PrintedRule;
using grparse_test::require;
using grparse_test::require_equal;

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

// A Letter page, no rotation, geometry in user space.
pdfv1::PageInfo letter(int rotation = 0) {
  pdfv1::PageInfo info;
  info.set_width_pts(612);
  info.set_height_pts(792);
  info.set_rotation_degrees(rotation);
  info.mutable_media_box()->set_x1(612);
  info.mutable_media_box()->set_y1(792);
  info.set_page_space(pdfv1::PAGE_SPACE_USER);
  return info;
}

void point(pdfv1::PathPoint* to, double x, double y) {
  to->set_x(x);
  to->set_y(y);
}

// A stroked path through `points`, closed when asked.
pdfv1::VectorShape stroke(const std::vector<std::pair<double, double>>& points, bool close = false) {
  pdfv1::VectorShape shape;
  shape.set_paint_mode(pdfv1::PATH_PAINT_MODE_STROKE);
  shape.set_line_width(0.5);
  for (size_t index = 0; index < points.size(); ++index) {
    auto* step = shape.add_segments();
    point(index == 0 ? step->mutable_move_to() : step->mutable_line_to(), points[index].first,
          points[index].second);
  }
  if (close) shape.add_segments()->set_close(true);
  return shape;
}

pdfv1::VectorShape filled(double x0, double y0, double x1, double y1) {
  pdfv1::VectorShape shape;
  shape.set_paint_mode(pdfv1::PATH_PAINT_MODE_FILL);
  shape.mutable_bbox()->set_x0(x0);
  shape.mutable_bbox()->set_y0(y0);
  shape.mutable_bbox()->set_x1(x1);
  shape.mutable_bbox()->set_y1(y1);
  return shape;
}

bool near(double a, double b) { return std::fabs(a - b) < 1e-6; }

const PrintedRule* find(const std::vector<PrintedRule>& rules, bool horizontal, double at) {
  const auto found = std::find_if(rules.begin(), rules.end(), [&](const PrintedRule& rule) {
    return rule.horizontal == horizontal && near(rule.at, at);
  });
  return found == rules.end() ? nullptr : &*found;
}

void verify_stroked_segments_land_in_the_page_frame() {
  const grparse::PdfPageFrame frame(letter());
  // User space has its origin at the bottom left; the page frame at the top
  // left. A line 100 points under the top edge, and one down the page.
  const std::vector<pdfv1::VectorShape> shapes = {stroke({{72, 692}, {540, 692}}),
                                                  stroke({{72, 692}, {72, 392}})};
  const grparse::PrintedRules rules = grparse::pdf_printed_rules(shapes, frame, 2.0);
  require(near(rules.pixels_per_point, 2.0), "the scale travels with the rules");
  require_equal(rules.rules.size(), size_t{2}, "two straight segments are two rules");
  const PrintedRule* across = find(rules.rules, true, 200);
  require(across != nullptr && near(across->start, 144) && near(across->end, 1080),
          "a horizontal rule: y from the top, x along it, both in pixels");
  const PrintedRule* down = find(rules.rules, false, 144);
  require(down != nullptr && near(down->start, 200) && near(down->end, 800),
          "a vertical rule runs from its upper end down");
}

void verify_a_stroked_rectangle_is_four_rules() {
  const grparse::PdfPageFrame frame(letter());
  const std::vector<pdfv1::VectorShape> shapes = {
      stroke({{100, 600}, {300, 600}, {300, 500}, {100, 500}}, /*close=*/true)};
  const grparse::PrintedRules rules = grparse::pdf_printed_rules(shapes, frame, 1.0);
  require_equal(rules.rules.size(), size_t{4}, "each side of a cell drawn as a box is a rule");
  require(find(rules.rules, true, 192) != nullptr && find(rules.rules, true, 292) != nullptr &&
              find(rules.rules, false, 100) != nullptr && find(rules.rules, false, 300) != nullptr,
          "the closing step draws the fourth side");
}

void verify_thin_fills_are_rules_and_wide_ones_are_not() {
  const grparse::PdfPageFrame frame(letter());
  const std::vector<pdfv1::VectorShape> shapes = {
      filled(100, 599.5, 300, 600.5),  // a hairline drawn as a filled bar
      filled(100, 400, 300, 500),      // a shaded cell
      filled(99.5, 400, 100.5, 600),   // a vertical hairline
  };
  const grparse::PrintedRules rules = grparse::pdf_printed_rules(shapes, frame, 1.0);
  require_equal(rules.rules.size(), size_t{2}, "the bars are rules, the shading is not");
  const PrintedRule* across = find(rules.rules, true, 192);
  require(across != nullptr && near(across->start, 100) && near(across->end, 300),
          "a bar's rule runs along its middle");
  require(find(rules.rules, false, 100) != nullptr, "upright bars are vertical rules");
}

void verify_paint_that_is_no_rule_is_left_out() {
  const grparse::PdfPageFrame frame(letter());
  pdfv1::VectorShape white = stroke({{100, 600}, {300, 600}});
  white.mutable_stroke_color()->set_red(1);
  white.mutable_stroke_color()->set_green(1);
  white.mutable_stroke_color()->set_blue(1);
  white.mutable_stroke_color()->set_alpha(1);
  pdfv1::VectorShape clear = stroke({{100, 580}, {300, 580}});
  clear.mutable_stroke_color()->set_alpha(0);
  pdfv1::VectorShape clip = stroke({{100, 560}, {300, 560}});
  clip.set_paint_mode(pdfv1::PATH_PAINT_MODE_CLIP);
  pdfv1::VectorShape heavy = stroke({{100, 540}, {300, 540}});
  heavy.set_line_width(6);
  const pdfv1::VectorShape slanted = stroke({{100, 520}, {300, 500}});
  const pdfv1::VectorShape tick = stroke({{100, 480}, {103, 480}});
  pdfv1::VectorShape curve;
  curve.set_paint_mode(pdfv1::PATH_PAINT_MODE_STROKE);
  point(curve.add_segments()->mutable_move_to(), 100, 460);
  auto* bend = curve.add_segments()->mutable_cubic_to();
  point(bend->mutable_control1(), 150, 470);
  point(bend->mutable_control2(), 250, 470);
  point(bend->mutable_end(), 300, 460);
  const std::vector<pdfv1::VectorShape> shapes = {white, clear, clip, heavy, slanted, tick, curve};
  require(grparse::pdf_printed_rules(shapes, frame, 1.0).rules.empty(),
          "white or transparent paint, clip paths, heavy bars, slants, ticks and curves are no rules");

  pdfv1::VectorShape black = stroke({{100, 600}, {300, 600}});
  black.mutable_stroke_color()->set_alpha(1);
  const std::vector<pdfv1::VectorShape> shown = {black};
  require_equal(grparse::pdf_printed_rules(shown, frame, 1.0).rules.size(), size_t{1},
                "black paint is a rule");
}

void verify_a_border_drawn_cell_by_cell_is_one_rule() {
  const grparse::PdfPageFrame frame(letter());
  const std::vector<pdfv1::VectorShape> shapes = {
      stroke({{200.25, 600}, {300, 600}}), stroke({{100, 600}, {199.75, 600}}),
      stroke({{300.25, 600}, {400, 600}})};
  const grparse::PrintedRules rules = grparse::pdf_printed_rules(shapes, frame, 1.0);
  require_equal(rules.rules.size(), size_t{1}, "collinear pieces are one rule");
  require(near(rules.rules[0].start, 100) && near(rules.rules[0].end, 400), "from end to end");
}

void verify_a_turned_page_turns_its_rules() {
  // /Rotate 90: the page shows 792 wide and 612 high, and a rule along the
  // user-space x axis runs down the shown page.
  const grparse::PdfPageFrame frame(letter(90));
  const std::vector<pdfv1::VectorShape> shapes = {stroke({{100, 700}, {300, 700}})};
  const grparse::PrintedRules rules = grparse::pdf_printed_rules(shapes, frame, 1.0);
  require_equal(rules.rules.size(), size_t{1}, "the rule survives the turn");
  require(!rules.rules[0].horizontal && near(rules.rules[0].end - rules.rules[0].start, 200),
          "and is vertical on the shown page, as long as it was drawn");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("pdf-printed-rules-test", {
      verify_stroked_segments_land_in_the_page_frame,
      verify_a_stroked_rectangle_is_four_rules,
      verify_thin_fills_are_rules_and_wide_ones_are_not,
      verify_paint_that_is_no_rule_is_left_out,
      verify_a_border_drawn_cell_by_cell_is_one_rule,
      verify_a_turned_page_turns_its_rules,
  });
}
