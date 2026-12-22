#pragma once

#include <string_view>
#include <vector>

#include <opencv2/core.hpp>

#include "grparse/ocr_types.h"

namespace grparse {

// The layout region a text line belongs to: the highest-confidence region
// whose box contains the line's box center, or nullptr when none does. A
// form or key-value region is drawn around the blocks of a form and wraps
// them: it takes a line only when no other region contains it, however the
// regions score, so a form's labels, check boxes and paragraphs stay the
// blocks the detector found and only the text between them is the form's
// own. This single rule is shared by reading order, label mapping, and
// table structure so a line can never bind to different regions in
// different stages.
const LayoutRegion* region_for_line(const OcrPage& page, const OcrLine& line);

// Settles a page's raw detections before anything reads them, the subset of
// the reference layout postprocessor that decides which region owns a line
// (applied in this order):
//
// 1. A picture covering more than 90% of the page is the page itself, not a
//    figure on it (the reference drops such pictures), and is dropped when
//    some line's center lies inside it, so the page's text reads as its own
//    prose. A page without text keeps it: a photo scan has nothing else.
// 2. Tables that overlap (IoU, or either box's share inside the other, above
//    0.8) are one table detected twice, and each group keeps one: in effect
//    the largest, unless a member at least half its size scores more than
//    0.2 above it (region_geometry.cpp spells out the tie rules).
// 3. A region other than a table, picture, form, key-value region or
//    document index that lies more than 80% inside a kept table is part of
//    that table (the reference nests it under the table), and is dropped so
//    its lines bind to the table and land in its cells.
// 4. A picture whose box is a kept table's box again (IoU above 0.8) is the
//    same object detected twice; the table stays and the picture is
//    dropped, so the lines land in the table's cells instead of hanging off
//    a picture with an empty table after it.
// 5. Nested pictures settle as documented beside the picture pass: a
//    duplicate nested figure goes, a figure of panels stays.
// 6. Section headers that overlap (IoU above 0.8, or either box more than
//    80% inside the other) are one header detected twice, including a
//    nested pair whose IoU sits below the detector NMS gate. The outer
//    (larger) box stays so the lines bind to one header (docling #4704).
//    Headers that overlap without nesting stay two, also when a smaller
//    header is nested in both.
//
// `lines` are the page's lines in the regions' coordinate space; the page
// size is the raster the regions were detected on. Region order is kept.
// True when more than 80% of `inner` lies inside `outer`: the share at
// which a region counts as part of the one around it.
bool region_nested_in(const LayoutRegion& inner, const LayoutRegion& outer);
// True when the text opens with a panel label, "(a) Train" or "(b)Test":
// one letter in brackets, or with `numbers` a short number ("(2) ..."),
// then a word. Numbered boxes inside a diagram read the same way, so the
// caller allows numbers only on a panel. A text that also holds a figure
// or table caption is not a panel label.
bool opens_panel_caption(std::string_view text, bool numbers);
void resolve_region_overlaps(std::vector<LayoutRegion>& regions, const std::vector<OcrLine>& lines,
                             int page_width, int page_height);

// Region box clipped to a raster of the given size.  Empty (zero-area) when
// the region lies entirely outside the raster or is degenerate.
cv::Rect clip_region(const LayoutRegion& region, int raster_width, int raster_height);

// Zero-copy view of the region's pixels, clipped to the raster.  The view
// aliases `raster` and must not outlive it; callers that need the crop past
// the raster's release point (the end of the inference stage) must clone.
// Returns an empty Mat when the clipped region has no area.
cv::Mat crop_region(const cv::Mat& raster, const LayoutRegion& region);

}  // namespace grparse
