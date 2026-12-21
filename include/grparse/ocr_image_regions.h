#pragma once

#include <vector>

#include <opencv2/core.hpp>

#include "grparse/ocr_types.h"

namespace grparse {

// The share of the page an image placement must cover to be read even when
// no layout region overlaps it (a full-width raster figure the detector
// split into icons, or missed).
inline constexpr double kImageReadMinPageShare = 0.01;

// Whether ocr_image_rects reads `region` on its own: a picture region at
// least `min_side` pixels on each side once clipped to the raster. The
// caller that has to say something about those reads (which pictures were
// read from a weaker raster) asks the same question the reads were chosen
// by. Pure.
bool read_as_picture(const LayoutRegion& region, int raster_width, int raster_height, int min_side);

// The rectangles a page settled by its text layer is OCRed in, in raster
// pixels, clipped to the raster.
//
// Docling's default OCR mode reads every layout cluster that overlaps a
// bitmap, whatever its label; it keys on the PDF's own image placements,
// not on the picture label. Here the reads are:
//   - every picture region, each on its own, as before (a chart's labels
//     drawn into it), first, so their lines win where reads overlap;
//   - with them, every table region that was boxed as a picture too, or that
//     has none of the text layer's `lines` in it: its words are drawn, as an
//     image or as outlines, and nothing else on the page would read them; then
//   - every image placement that a layout region of any label overlaps, or
//     that covers at least `min_page_share` of the page on its own, unless
//     the picture regions already cover half of it or more; then
//   - every block of words (a caption, a heading, a paragraph) that has no
//     line of the text layer in it and that no read above covers: a label
//     drawn into an image beside the picture the detector boxed.
// A placement is read whole, not its overlap with a region: a detector that
// splits a raster figure into icons would otherwise read only the icons.
// Placements that overlap by more than half of the smaller one merge into
// their union. Rectangles narrower or shorter than `min_side` pixels are
// skipped. Each group runs top to bottom. Pure.
std::vector<cv::Rect> ocr_image_rects(const std::vector<LayoutRegion>& regions,
                                      const std::vector<cv::Rect>& placements,
                                      const std::vector<OcrLine>& lines, int raster_width,
                                      int raster_height, int min_side,
                                      double min_page_share = kImageReadMinPageShare);

}  // namespace grparse
