#pragma once

#include <optional>

#include <opencv2/core.hpp>

#include "grparse/text_geometry.h"

namespace grparse {

// A check box found in the page raster.
struct CheckBoxMark {
  AxisAlignedBox frame;  // the printed frame, in raster pixels
  bool selected = false;  // a tick, a cross or a fill inside the frame
};

// The check box printed at `glyph`, the box of one recognized character, in
// the BGR page raster; nothing when the pixels there are not one. A check box
// is a square frame of neutral dark ink on light paper, with ink along the
// full length of all four sides. A tick may cross the frame or leave it. A
// coloured square (a map symbol, an icon) is not taken for one.
std::optional<CheckBoxMark> find_check_box(const cv::Mat& page, const AxisAlignedBox& glyph);

}  // namespace grparse
