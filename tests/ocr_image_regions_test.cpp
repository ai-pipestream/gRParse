// Proves how a text-layer page picks its OCR rectangles: picture regions as
// before; image placements a region of any label overlaps; a large placement
// no region overlaps (a raster figure the detector split into icons or
// missed); small, off-page and region-less small placements skipped; a figure
// and the picture over it read once; output in reading position order; and
// the question "is this region one of the picture reads" answers the way the
// reads were chosen.

#include <optional>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "grparse/ocr_image_regions.h"
#include "support/check.h"

namespace {

using grparse_test::require;

grparse::LayoutRegion region(const std::string& label, int left, int top, int right, int bottom) {
  grparse::LayoutRegion out;
  out.label = label;
  out.left = left;
  out.top = top;
  out.right = right;
  out.bottom = bottom;
  return out;
}

// A line of the text layer centred on (x, y).
grparse::OcrLine typed(int x, int y) {
  return {"words", {{x - 20, y - 8}, {x + 20, y - 8}, {x + 20, y + 8}, {x - 20, y + 8}}, std::nullopt};
}

constexpr int kWidth = 1700;
constexpr int kHeight = 2200;

void verify_picture_regions_are_read_as_before() {
  const auto rects = grparse::ocr_image_rects({region("picture", 100, 100, 600, 500)}, {}, {}, kWidth, kHeight, 32);
  require(rects.size() == 1 && rects[0] == cv::Rect(100, 100, 500, 400), "a picture region alone is read");
  const auto none = grparse::ocr_image_rects({region("text", 100, 100, 600, 500)}, {}, {typed(300, 300)}, kWidth, kHeight, 32);
  require(none.empty(), "a text region the text layer has words for is not read");
  const auto outlines = grparse::ocr_image_rects({region("text", 100, 100, 600, 500)}, {}, {}, kWidth, kHeight, 32);
  require(outlines.size() == 1, "one with no words in the layer is: they are drawn as outlines");
}

void verify_a_placement_under_any_label_is_read_whole() {
  // A text region over part of a screenshot: the whole placement is read.
  const auto rects = grparse::ocr_image_rects({region("text", 300, 300, 400, 340)},
                                              {cv::Rect(200, 200, 600, 400)}, {}, kWidth, kHeight, 32);
  require(rects.size() == 1 && rects[0] == cv::Rect(200, 200, 600, 400),
          "the placement itself is read, not its overlap with the region");
}

void verify_a_large_placement_without_a_region_is_read() {
  // Code-as-Auditor p1: a raster figure the detector saw only as icons
  // elsewhere; no region overlaps this part of it, but it covers >1% of the page.
  const auto rects = grparse::ocr_image_rects({}, {cv::Rect(880, 680, 670, 620)}, {}, kWidth, kHeight, 32);
  require(rects.size() == 1, "a placement over 1% of the page is read without a region");
  const auto small = grparse::ocr_image_rects({}, {cv::Rect(10, 10, 60, 60)}, {}, kWidth, kHeight, 32);
  require(small.empty(), "a small placement no region overlaps (an icon, a logo) is skipped");
  const auto thin = grparse::ocr_image_rects({region("text", 0, 0, 1700, 200)}, {cv::Rect(0, 100, 1700, 10)},
                                             {typed(850, 50)}, kWidth, kHeight, 32);
  require(thin.empty(), "a rule thinner than the minimum side is skipped");
}

void verify_reads_clip_merge_and_order() {
  const auto off = grparse::ocr_image_rects({region("text", 1600, 2050, 1700, 2200)},
                                            {cv::Rect(1650, 2100, 400, 400)}, {typed(1620, 2080)}, kWidth, kHeight, 32);
  require(off.size() == 1 && off[0] == cv::Rect(1650, 2100, 50, 100), "a placement past the edge is clipped");
  const auto covered = grparse::ocr_image_rects({region("picture", 200, 200, 800, 600)},
                                                {cv::Rect(210, 210, 600, 400)}, {}, kWidth, kHeight, 32);
  require(covered.size() == 1 && covered[0] == cv::Rect(200, 200, 600, 400),
          "a placement the picture region already reads adds no second read");
  // Quantized Contrastive p7: one wide raster strip, read panel by panel.
  const auto strip = grparse::ocr_image_rects(
      {region("picture", 150, 260, 380, 480), region("picture", 390, 260, 610, 480),
       region("picture", 620, 260, 850, 480), region("picture", 860, 260, 1080, 480),
       region("picture", 1090, 260, 1310, 480), region("picture", 1320, 260, 1550, 480)},
      {cv::Rect(150, 250, 1400, 240)}, {}, kWidth, kHeight, 32);
  require(strip.size() == 6, "a strip the panels cover is not read whole: " + std::to_string(strip.size()));
  const auto merged = grparse::ocr_image_rects({}, {cv::Rect(200, 200, 600, 400), cv::Rect(210, 210, 600, 400)}, {},
                                               kWidth, kHeight, 32);
  require(merged.size() == 1 && merged[0] == cv::Rect(200, 200, 610, 410), "overlapping placements merge");
  const auto ordered = grparse::ocr_image_rects(
      {region("picture", 900, 1200, 1500, 1600), region("picture", 100, 300, 700, 700)}, {}, {}, kWidth, kHeight, 32);
  require(ordered.size() == 2 && ordered[0].y == 300 && ordered[1].y == 1200, "reads go top to bottom");
  const auto first = grparse::ocr_image_rects({region("picture", 100, 1500, 400, 1800)},
                                              {cv::Rect(100, 100, 600, 400)}, {}, kWidth, kHeight, 32);
  require(first.size() == 2 && first[0].y == 1500, "pictures are read before placements");
}

// ACM "Evidence-Guided Region Calibration" p10: a figure laid out as a table,
// its words drawn as outlines, boxed as a picture and as a table. With the
// picture gone as the table's twin, the table region is what gets read.
void verify_a_table_without_text_is_read() {
  std::vector<grparse::LayoutRegion> table = {region("table", 225, 230, 1474, 940)};
  const auto drawn = grparse::ocr_image_rects(table, {}, {typed(350, 1000)}, kWidth, kHeight, 32);
  require(drawn.size() == 1 && drawn[0] == cv::Rect(225, 230, 1249, 710), "no text of the layer is in it");
  require(grparse::ocr_image_rects(table, {}, {typed(350, 300)}, kWidth, kHeight, 32).empty(),
          "a table the text layer fills is not read again");
  table[0].picture_twin = true;
  require(grparse::ocr_image_rects(table, {}, {typed(350, 300)}, kWidth, kHeight, 32).size() == 1,
          "a table that was a picture too is read for the words the layer lacks");
}

// ACM "Beyond One-Shot Expansion" p2: one image holds two figures, each boxed
// as a picture, and their labels "(A) ..." and "(B) ..." under the boxes. The
// pictures cover most of the image, so it is not read whole.
void verify_a_caption_drawn_under_a_picture_is_read() {
  std::vector<grparse::LayoutRegion> regions = {region("picture", 883, 230, 1548, 432),
                                                region("caption", 1074, 436, 1359, 468),
                                                region("picture", 882, 479, 1549, 758)};
  const std::vector<cv::Rect> image = {cv::Rect(882, 230, 667, 574)};
  const auto read = grparse::ocr_image_rects(regions, image, {}, kWidth, kHeight, 32);
  require(read.size() == 3 && read[2] == cv::Rect(1074, 436, 285, 32), "the label is read after the two pictures");
  require(grparse::ocr_image_rects(regions, image, {typed(1200, 450)}, kWidth, kHeight, 32).size() == 2,
          "a caption the text layer has is not");
  regions[1] = region("caption", 1000, 300, 1200, 330);
  require(grparse::ocr_image_rects(regions, image, {}, kWidth, kHeight, 32).size() == 2,
          "nor one inside a picture that is read");
  regions[1] = region("formula", 1074, 436, 1359, 468);
  require(grparse::ocr_image_rects(regions, image, {}, kWidth, kHeight, 32).size() == 2, "nor a formula");
}

// A caller that reports on the picture reads (which pictures were read
// from a weaker raster) must name exactly the regions that were read.
void verify_the_picture_read_question_matches_the_reads() {
  const std::vector<grparse::LayoutRegion> regions = {
      region("picture", 100, 100, 600, 500),    // read
      region("text", 100, 600, 600, 900),       // not a picture
      region("picture", 700, 100, 720, 500),    // narrower than the minimum side
      region("picture", 1690, 100, 2400, 500),  // 10 px left of it once clipped
      region("picture", 100, 2300, 600, 2700),  // off the raster
      region("picture", 900, 1200, 1500, 1600), // read
  };
  std::vector<bool> read;
  for (const auto& each : regions) read.push_back(grparse::read_as_picture(each, kWidth, kHeight, 32));
  require(read == std::vector<bool>{true, false, false, false, false, true},
          "only a picture region of the minimum side, on the raster, is a picture read");
  require(grparse::ocr_image_rects(regions, {}, {typed(300, 700)}, kWidth, kHeight, 32).size() == 2,
          "and those are the rectangles read");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("ocr-image-regions-test", "all checks passed", {
      verify_picture_regions_are_read_as_before,
      verify_a_placement_under_any_label_is_read_whole,
      verify_a_large_placement_without_a_region_is_read,
      verify_reads_clip_merge_and_order,
      verify_a_table_without_text_is_read,
      verify_a_caption_drawn_under_a_picture_is_read,
      verify_the_picture_read_question_matches_the_reads,
  });
}
