#include "grparse/ocr_image_regions.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include "grparse/text_geometry.h"

namespace grparse {

namespace {

cv::Rect clipped(int left, int top, int right, int bottom, int width, int height) {
  const int x0 = std::clamp(left, 0, width);
  const int y0 = std::clamp(top, 0, height);
  const int x1 = std::clamp(right, 0, width);
  const int y1 = std::clamp(bottom, 0, height);
  return {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
}

bool overlaps(const cv::Rect& a, const cv::Rect& b) { return (a & b).area() > 0; }

// More than half of the smaller rectangle lies inside the other.
bool mostly_shared(const cv::Rect& a, const cv::Rect& b) {
  const int64_t shared = (a & b).area();
  const int64_t smaller = std::min<int64_t>(a.area(), b.area());
  return smaller > 0 && 2 * shared > smaller;
}

// The least height in pixels a printed line is read at.
constexpr int kMinLineHeight = 12;

// The labels of blocks that are lines of words. A formula is not: its
// characters can be in the PDF with no text (a math font), and a check box
// is a mark.
bool holds_lines_of_text(const std::string& label) {
  static constexpr std::array<std::string_view, 9> kLabels = {
      "caption", "code", "footnote", "list_item", "page_footer", "page_header", "section_header", "text", "title"};
  return std::ranges::find(kLabels, label) != kLabels.end();
}

bool holds_text(const cv::Rect& rect, const std::vector<OcrLine>& lines) {
  return std::ranges::any_of(lines, [&rect](const OcrLine& line) {
    return !line.text.empty() && !line.polygon.empty() && rect.contains(bounding_box(line).center());
  });
}

}  // namespace

bool read_as_picture(const LayoutRegion& region, int raster_width, int raster_height, int min_side) {
  if (region.label != "picture") return false;
  const cv::Rect rect = clipped(region.left, region.top, region.right, region.bottom, raster_width,
                                raster_height);
  return rect.area() > 0 && rect.width >= min_side && rect.height >= min_side;
}

std::vector<cv::Rect> ocr_image_rects(const std::vector<LayoutRegion>& regions,
                                      const std::vector<cv::Rect>& placements,
                                      const std::vector<OcrLine>& lines, int raster_width,
                                      int raster_height, int min_side,
                                      double min_page_share) {
  std::vector<cv::Rect> pictures;
  std::vector<cv::Rect> region_rects;
  for (const auto& region : regions) {
    const cv::Rect rect = clipped(region.left, region.top, region.right, region.bottom, raster_width,
                                  raster_height);
    if (rect.area() == 0) continue;
    region_rects.push_back(rect);
    const bool drawn_table = region.label == "table" && rect.width >= min_side && rect.height >= min_side &&
                             (region.picture_twin || !holds_text(rect, lines));
    if (drawn_table || read_as_picture(region, raster_width, raster_height, min_side)) pictures.push_back(rect);
  }
  // Placements the picture regions do not already read: a strip of chart
  // panels is read panel by panel as before, since one wide read of the
  // whole strip can turn it upside down and lose the small labels.
  std::vector<cv::Rect> extra;
  const double page_area = static_cast<double>(raster_width) * raster_height;
  for (const auto& placement : placements) {
    const cv::Rect rect = clipped(placement.x, placement.y, placement.x + placement.width,
                                  placement.y + placement.height, raster_width, raster_height);
    if (rect.width < min_side || rect.height < min_side) continue;
    const bool covered = std::ranges::any_of(region_rects, [&rect](const cv::Rect& r) { return overlaps(r, rect); });
    const bool large = page_area > 0 && rect.area() >= min_page_share * page_area;
    if (!covered && !large) continue;
    int64_t read = 0;
    for (const cv::Rect& picture : pictures) read += (picture & rect).area();
    if (2 * read >= rect.area()) continue;
    extra.push_back(rect);
  }
  // Placements that overlap by more than half of the smaller one are one read.
  for (bool merged = true; merged;) {
    merged = false;
    for (size_t i = 0; i < extra.size() && !merged; ++i) {
      for (size_t j = i + 1; j < extra.size(); ++j) {
        if (!mostly_shared(extra[i], extra[j])) continue;
        extra[i] |= extra[j];
        extra.erase(extra.begin() + static_cast<std::ptrdiff_t>(j));
        merged = true;
        break;
      }
    }
  }
  // Words drawn where none of those reads goes: the text layer has nothing in
  // the detected block. One line is enough, so its height has its own floor.
  std::vector<cv::Rect> drawn;
  for (const auto& region : regions) {
    if (!holds_lines_of_text(region.label)) continue;
    const cv::Rect rect = clipped(region.left, region.top, region.right, region.bottom, raster_width,
                                  raster_height);
    if (rect.width < min_side || rect.height < kMinLineHeight || holds_text(rect, lines)) continue;
    const auto read_there = [&rect](const cv::Rect& read) { return 2 * (read & rect).area() > rect.area(); };
    if (std::ranges::any_of(pictures, read_there) || std::ranges::any_of(extra, read_there)) continue;
    drawn.push_back(rect);
  }
  const auto top_down = [](const cv::Rect& a, const cv::Rect& b) {
    return a.y != b.y ? a.y < b.y : a.x < b.x;
  };
  std::ranges::sort(pictures, top_down);
  std::ranges::sort(extra, top_down);
  std::ranges::sort(drawn, top_down);
  // Pictures first: their lines win where a placement read overlaps them.
  pictures.insert(pictures.end(), extra.begin(), extra.end());
  pictures.insert(pictures.end(), drawn.begin(), drawn.end());
  return pictures;
}

}  // namespace grparse
