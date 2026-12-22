// Exercises the single region-binding rule (highest-confidence region
// containing the line's box center, a form or key-value area only when no
// block does) and the raster clipping/cropping helpers
// that table structure, figure classification, and barcode decode all rely on.
#include <cstdio>
#include <cstdlib>
#include <print>
#include <stdexcept>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "grparse/ocr_types.h"
#include "grparse/region_geometry.h"
#include "support/check.h"

namespace {

using grparse_test::require;

grparse::OcrLine make_line(int left, int top, int right, int bottom) {
  return grparse::OcrLine{"line",
                          {{left, top}, {right, top}, {right, bottom}, {left, bottom}},
                          std::nullopt,
                          grparse::TextOrigin::kOcr};
}

grparse::LayoutRegion make_region(std::string label, float confidence, int left, int top,
                                  int right, int bottom) {
  grparse::LayoutRegion region;
  region.label = std::move(label);
  region.confidence = confidence;
  region.left = left;
  region.top = top;
  region.right = right;
  region.bottom = bottom;
  return region;
}

void verify_region_binding() {
  grparse::OcrPage page;
  page.width = 1000;
  page.height = 1000;
  page.regions = {make_region("table", 0.9F, 0, 0, 100, 100),
                  make_region("picture", 0.5F, 50, 50, 150, 150),
                  make_region("text", 0.7F, 400, 400, 500, 500)};

  // Center (75, 75) lies inside both the table and the figure; confidence wins.
  const auto* both = grparse::region_for_line(page, make_line(60, 60, 90, 90));
  require(both != nullptr && both->label == "table", "highest-confidence containing region wins");

  // Center (125, 125) lies only inside the figure.
  const auto* figure_only = grparse::region_for_line(page, make_line(110, 110, 140, 140));
  require(figure_only != nullptr && figure_only->label == "picture",
          "sole containing region binds");

  // The rule is center containment: a line overlapping the table's corner but
  // centered outside binds to nothing.
  const auto* overlap_only = grparse::region_for_line(page, make_line(90, 90, 300, 300));
  require(overlap_only == nullptr, "overlap without center containment must not bind");

  // Region edges are inclusive for the center point.
  const auto* on_edge = grparse::region_for_line(page, make_line(90, 90, 110, 110));
  require(on_edge != nullptr && on_edge->label == "table", "center on the region edge binds");

  require(grparse::region_for_line(page, make_line(800, 800, 900, 900)) == nullptr,
          "line outside every region binds to nothing");

  grparse::OcrLine degenerate;
  require(grparse::region_for_line(page, degenerate) == nullptr,
          "a line without a polygon binds to nothing");

  grparse::OcrPage bare;
  require(grparse::region_for_line(bare, make_line(0, 0, 10, 10)) == nullptr,
          "a page without regions binds nothing");
}

// A form region around a check box label and a paragraph (a tax form's
// first page): the blocks keep their lines although the form scores higher,
// and the form takes only the text between them.
void verify_a_form_wraps_its_blocks() {
  grparse::OcrPage page;
  page.width = 1700;
  page.height = 2200;
  page.regions = {make_region("form", 0.95F, 100, 100, 1600, 2000),
                  make_region("checkbox_unselected", 0.55F, 200, 200, 600, 240),
                  make_region("text", 0.60F, 200, 400, 1500, 600),
                  make_region("key_value_region", 0.97F, 150, 380, 1550, 620),
                  make_region("table", 0.70F, 200, 1000, 1500, 1400)};
  const auto bound = [&page](int left, int top, int right, int bottom) {
    const auto* region = grparse::region_for_line(page, make_line(left, top, right, bottom));
    return region == nullptr ? std::string("none") : region->label;
  };
  require(bound(220, 205, 500, 235) == "checkbox_unselected",
          "a check box label inside a form keeps its line");
  require(bound(220, 420, 900, 450) == "text",
          "a paragraph inside a form and a key-value area keeps its line");
  require(bound(220, 1100, 900, 1130) == "table", "a table inside a form keeps its line");
  require(bound(160, 500, 190, 520) == "key_value_region",
          "of two areas around a line the higher score takes it");
  require(bound(220, 700, 900, 730) == "form", "text between a form's blocks is the form's");
  require(bound(220, 2050, 900, 2080) == "none", "text outside every region binds to nothing");
}

void verify_clip_region() {
  const auto inside = grparse::clip_region(make_region("r", 1.0F, 10, 20, 30, 50), 100, 100);
  require(inside == cv::Rect(10, 20, 20, 30), "region inside the raster clips to itself");

  const auto overhang = grparse::clip_region(make_region("r", 1.0F, 80, 90, 200, 300), 100, 100);
  require(overhang == cv::Rect(80, 90, 20, 10), "region overhanging the raster clips to the edge");

  const auto negative = grparse::clip_region(make_region("r", 1.0F, -50, -50, 10, 10), 100, 100);
  require(negative == cv::Rect(0, 0, 10, 10), "negative coordinates clip to the origin");

  require(grparse::clip_region(make_region("r", 1.0F, 200, 200, 300, 300), 100, 100).empty(),
          "region entirely outside the raster is empty");
  require(grparse::clip_region(make_region("r", 1.0F, 40, 40, 40, 90), 100, 100).empty(),
          "zero-width region is empty");
  require(grparse::clip_region(make_region("r", 1.0F, 60, 60, 20, 90), 100, 100).empty(),
          "inverted region is empty");
}

void verify_crop_region() {
  cv::Mat raster(100, 100, CV_8UC3, cv::Scalar(1, 2, 3));
  const auto region = make_region("picture", 1.0F, 10, 20, 30, 50);

  cv::Mat crop = grparse::crop_region(raster, region);
  require(crop.cols == 20 && crop.rows == 30, "crop size matches the clipped region");

  // The crop must alias the raster (zero copy): writing through the view is
  // visible in the parent, and the view is marked non-continuous.
  crop.at<cv::Vec3b>(0, 0) = {9, 9, 9};
  require(raster.at<cv::Vec3b>(20, 10) == cv::Vec3b(9, 9, 9),
          "crop must be a zero-copy view of the raster");
  require(crop.datastart == raster.datastart, "crop shares the raster's buffer");

  require(grparse::crop_region(raster, make_region("r", 1.0F, 500, 500, 600, 600)).empty(),
          "crop of a region outside the raster is empty");
}

std::vector<std::string> labels_of(const std::vector<grparse::LayoutRegion>& regions) {
  std::vector<std::string> labels;
  for (const auto& region : regions) labels.push_back(region.label);
  return labels;
}

// A scanned ledger the detector boxed as one page-sized picture (court
// filing p848): the picture is the page, so it goes when text lies inside
// it and the page's own header and text regions take the lines. A photo
// scan with no text keeps the picture as its only content, and a picture
// under the 90% share stays whatever it holds.
void verify_full_page_picture_with_text_is_dropped() {
  const std::vector<grparse::OcrLine> lines = {make_line(810, 210, 1310, 255),
                                               make_line(120, 400, 300, 430)};
  std::vector<grparse::LayoutRegion> ledger = {
      make_region("section_header", 0.60F, 805, 208, 1317, 250),
      make_region("picture", 0.57F, 0, 3, 2200, 1701),
      make_region("text", 0.51F, 94, 260, 1896, 1499)};
  grparse::resolve_region_overlaps(ledger, lines, 2200, 1701);
  require(labels_of(ledger) == std::vector<std::string>{"section_header", "text"},
          "a page-sized picture over text is dropped");

  std::vector<grparse::LayoutRegion> photo = {make_region("picture", 0.9F, 0, 0, 2200, 1701)};
  grparse::resolve_region_overlaps(photo, {}, 2200, 1701);
  require(photo.size() == 1, "a page-sized picture with no text inside stays");

  std::vector<grparse::LayoutRegion> figure = {make_region("picture", 0.9F, 0, 0, 2000, 1600)};
  grparse::resolve_region_overlaps(figure, lines, 2200, 1701);
  require(figure.size() == 1, "a picture under 90% of the page stays");
}

// The same table detected twice, once nested in the other (court filing
// p862): the group keeps the larger box at a near score, and drops it for a
// smaller one only when that one scores more than 0.2 higher. Tables that
// merely touch stay two.
void verify_overlapping_tables_keep_one() {
  std::vector<grparse::LayoutRegion> nested = {make_region("table", 0.564F, 313, 215, 1880, 1130),
                                               make_region("table", 0.554F, 76, 221, 1909, 1543)};
  grparse::resolve_region_overlaps(nested, {}, 2200, 1701);
  require(nested.size() == 1 && nested[0].left == 76 && nested[0].bottom == 1543,
          "a table nested in another one keeps the larger box");

  std::vector<grparse::LayoutRegion> confident = {make_region("table", 0.95F, 313, 215, 1880, 1130),
                                                  make_region("table", 0.60F, 76, 221, 1909, 1543)};
  grparse::resolve_region_overlaps(confident, {}, 2200, 1701);
  require(confident.size() == 1 && confident[0].left == 313,
          "a much surer inner table wins over the larger box");

  std::vector<grparse::LayoutRegion> apart = {make_region("table", 0.8F, 0, 0, 1000, 500),
                                              make_region("table", 0.7F, 0, 450, 1000, 1000)};
  grparse::resolve_region_overlaps(apart, {}, 2200, 1701);
  require(apart.size() == 2, "tables that only touch stay two");
}

// A text region the detector drew around one amount inside a table, at a
// higher score than the table (court filing p772): it is part of the table,
// so it goes and the line binds to the table. Regions mostly outside the
// table, and the furniture beside it, stay; so do floats inside it.
void verify_regions_nested_in_a_table_join_it() {
  std::vector<grparse::LayoutRegion> regions = {
      make_region("page_header", 0.556F, 2047, 457, 2079, 1278),
      make_region("text", 0.551F, 1817, 1322, 1896, 1342),
      make_region("table", 0.510F, 93, 200, 1924, 1527),
      make_region("text", 0.6F, 1800, 100, 2000, 300),
      make_region("picture", 0.7F, 200, 300, 400, 500)};
  grparse::resolve_region_overlaps(regions, {}, 2200, 1701);
  require(labels_of(regions) ==
              std::vector<std::string>{"page_header", "table", "text", "picture"},
          "only the region nested in the table goes");

  grparse::OcrPage page;
  page.width = 2200;
  page.height = 1701;
  page.regions = regions;
  const auto* bound = grparse::region_for_line(page, make_line(1812, 1319, 1900, 1346));
  require(bound != nullptr && bound->label == "table", "the amount binds to the table");
}

// Three bar charts boxed once each and once more as a whole (ACM paper,
// p10): the box around them is no figure of its own and goes; a piece
// detected inside one chart goes too; the three charts stay.
void verify_picture_around_pictures_is_dropped() {
  std::vector<grparse::LayoutRegion> regions = {
      make_region("picture", 0.93F, 100, 100, 1600, 1500),   // all three
      make_region("picture", 0.99F, 120, 120, 800, 600),     // fig 13
      make_region("picture", 0.99F, 900, 120, 1580, 600),    // fig 14
      make_region("picture", 0.99F, 120, 800, 1580, 1480),  // fig 15
      make_region("picture", 0.60F, 200, 900, 700, 1300),   // piece of fig 15
      make_region("picture", 0.90F, 1700, 100, 2000, 400)};  // apart, stays
  // Next Token p10: each figure carries its own caption inside the box.
  std::vector<grparse::OcrLine> lines = {make_line(130, 610, 600, 640),
                                         make_line(910, 610, 1400, 640)};
  lines[0].text = "Figure 13: Cross-dataset";
  lines[1].text = "Figure 14: Few-shot";
  grparse::resolve_region_overlaps(regions, lines, 2200, 1701);
  require(regions.size() == 4 && regions[0].left == 120 && regions[1].left == 900 &&
              regions[2].top == 800 && regions[3].left == 1700,
          "the composite and the nested piece go; the figures and the far one stay");
}

void verify_figure_keeps_its_panels() {
  // Next Token p2, Figure 2: four panels under one caption below the figure.
  std::vector<grparse::LayoutRegion> regions = {
      make_region("picture", 0.90F, 100, 100, 1600, 900),  // the figure
      make_region("picture", 0.95F, 110, 110, 840, 490),   // (a)
      make_region("picture", 0.95F, 860, 110, 1590, 490),  // (b)
      make_region("picture", 0.95F, 110, 510, 840, 890),   // (c)
      make_region("picture", 0.95F, 860, 510, 1590, 890),  // (d)
      make_region("picture", 0.50F, 900, 150, 1500, 450)}; // (b) again
  std::vector<grparse::OcrLine> lines = {make_line(100, 920, 1500, 950)};
  lines[0].text = "Figure 2: Overview";
  grparse::resolve_region_overlaps(regions, lines, 2200, 1701);
  require(regions.size() == 5 && regions[0].left == 100 && regions[0].bottom == 900,
          "the figure and its four panels stay; the duplicate panel goes");
}

void verify_column_box_inside_a_figure_is_dropped() {
  // Compositional p1, Figure 1: the detector boxed the left column, panels
  // (a) and (c), again inside the figure.
  std::vector<grparse::LayoutRegion> regions = {
      make_region("picture", 0.575F, 918, 666, 1514, 1001),   // the figure
      make_region("picture", 0.522F, 919, 666, 1207, 1001),   // left column
      make_region("picture", 0.757F, 918, 666, 1206, 823),    // (a)
      make_region("picture", 0.813F, 919, 842, 1206, 1001),   // (c)
      make_region("picture", 0.775F, 1223, 671, 1514, 825),   // (b)
      make_region("picture", 0.828F, 1231, 847, 1511, 1001)}; // (d)
  grparse::resolve_region_overlaps(regions, {}, 1700, 2200);
  require(regions.size() == 5 && regions[0].right == 1514 && regions[1].bottom == 823,
          "the column box goes; the figure and its four panels stay");
}

// A court caption block detected twice with the same box (court 4206084):
// as a table and as a picture. The table stays and the picture goes; a
// picture that only touches a table, or holds a small one, stays.
void verify_picture_twin_of_a_table_is_dropped() {
  std::vector<grparse::LayoutRegion> twins = {make_region("picture", 0.9F, 198, 343, 1334, 803),
                                              make_region("table", 0.7F, 198, 343, 1334, 803)};
  grparse::resolve_region_overlaps(twins, {make_line(200, 380, 740, 420)}, 1700, 2200);
  require(twins.size() == 1 && twins[0].label == "table" && twins[0].picture_twin, "the table twin stays, the picture goes");

  std::vector<grparse::LayoutRegion> holder = {make_region("picture", 0.9F, 100, 100, 1500, 1500),
                                               make_region("table", 0.8F, 400, 400, 800, 800)};
  grparse::resolve_region_overlaps(holder, {}, 1700, 2200);
  require(holder.size() == 2, "a picture holding a small table is not its twin");
}

// Docling #4704 / issue #4701: a two-line title is boxed once as a whole
// and again as the second line. The nested box sits below the 0.5 IoU NMS
// gate (IoU about 0.12) and more than 80% of it lies inside the outer box,
// so the outer header stays and both lines bind to it. Headers that do not
// nest, a nested text region, and a nested header of another label stay.
void verify_nested_section_headers_keep_the_outer() {
  std::vector<grparse::LayoutRegion> nested = {
      make_region("section_header", 0.714F, 0, 0, 100, 100),
      make_region("section_header", 0.530F, 70, 40, 105, 80)};
  const std::vector<grparse::OcrLine> lines = {make_line(10, 10, 90, 20),
                                               make_line(75, 45, 99, 75)};
  grparse::resolve_region_overlaps(nested, lines, 200, 200);
  require(nested.size() == 1 && nested[0].left == 0 && nested[0].right == 100 &&
              nested[0].bottom == 100,
          "a nested section_header keeps the outer box");

  grparse::OcrPage page;
  page.width = 200;
  page.height = 200;
  page.regions = nested;
  const auto* title = grparse::region_for_line(page, lines[0]);
  const auto* date = grparse::region_for_line(page, lines[1]);
  require(title != nullptr && title->left == 0 && date != nullptr && date->left == 0,
          "both title lines bind to the outer header");

  // The nested box can score higher and still lose: the outer header is
  // the one that holds both lines.
  std::vector<grparse::LayoutRegion> surer_inner = {
      make_region("section_header", 0.60F, 0, 0, 100, 100),
      make_region("section_header", 0.90F, 70, 40, 105, 80)};
  grparse::resolve_region_overlaps(surer_inner, lines, 200, 200);
  require(surer_inner.size() == 1 && surer_inner[0].confidence == 0.60F,
          "a surer nested section_header still yields to the outer box");

  std::vector<grparse::LayoutRegion> apart = {
      make_region("section_header", 0.80F, 10, 10, 200, 40),
      make_region("section_header", 0.70F, 10, 80, 200, 110)};
  grparse::resolve_region_overlaps(apart, {}, 400, 200);
  require(apart.size() == 2, "headers that do not overlap stay two");

  std::vector<grparse::LayoutRegion> partial = {
      make_region("section_header", 0.80F, 0, 0, 100, 40),
      make_region("section_header", 0.70F, 60, 0, 160, 40)};
  grparse::resolve_region_overlaps(partial, {}, 200, 200);
  require(partial.size() == 2, "headers that overlap without nesting stay two");

  // A small box nested in both of two such headers goes, and does not make
  // the two of them one detection.
  std::vector<grparse::LayoutRegion> bridged = {
      make_region("section_header", 0.80F, 0, 0, 100, 40),
      make_region("section_header", 0.70F, 60, 0, 160, 40),
      make_region("section_header", 0.60F, 65, 5, 95, 35)};
  grparse::resolve_region_overlaps(bridged, {}, 200, 200);
  require(bridged.size() == 2 && bridged[0].left == 0 && bridged[1].left == 60,
          "a box nested in two headers does not join them");

  std::vector<grparse::LayoutRegion> with_text = {
      make_region("section_header", 0.80F, 0, 0, 200, 80),
      make_region("text", 0.70F, 20, 20, 80, 50)};
  grparse::resolve_region_overlaps(with_text, {}, 400, 200);
  require(labels_of(with_text) == std::vector<std::string>{"section_header", "text"},
          "a text region nested in a header stays");
}

}  // namespace

int main() {
  return grparse_test::run_test_main({.on_failure = "region_geometry_test failed", .on_success = "region_geometry_test passed"}, {
      verify_region_binding,
      verify_a_form_wraps_its_blocks,
      verify_clip_region,
      verify_crop_region,
      verify_full_page_picture_with_text_is_dropped,
      verify_overlapping_tables_keep_one,
      verify_regions_nested_in_a_table_join_it,
      verify_picture_around_pictures_is_dropped,
      verify_figure_keeps_its_panels,
      verify_column_box_inside_a_figure_is_dropped,
      verify_picture_twin_of_a_table_is_dropped,
      verify_nested_section_headers_keep_the_outer,
  });
}
