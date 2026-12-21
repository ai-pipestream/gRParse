#pragma once

#include <cstddef>
#include <vector>

#include <opencv2/core.hpp>

#include "grparse/ocr_types.h"

namespace grparse {

struct LoneMarkCounts {
  size_t removed = 0;
  size_t check_boxes = 0;
};

// Settles the raster OCR lines that are one CJK character alone on a page
// with Latin text and no line of two or more CJK characters. The
// multilingual recognizer reads a crest, a check box or an icon as the
// nearest ideograph; on a Latin page such a line is a mark, not text.
//
// A check box stays, as "\u2611" or "\u2610": one the layout model found and
// whose region holds no other text, or one found in the page's pixels
// (check_box_mark.h). The latter gets a check box region of its own unless a
// region already covers it, where it reads with that region's text. Every
// other such line goes; a tall one would join the stacked lines of a logo
// into one visual line. `page` is the raster the lines and regions are in.
LoneMarkCounts settle_lone_cjk_marks(const cv::Mat& page, std::vector<OcrLine>* lines,
                                     std::vector<LayoutRegion>* regions);

}  // namespace grparse
