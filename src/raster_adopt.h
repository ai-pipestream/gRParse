#pragma once

// A page raster that arrived as protobuf bytes, kept as those bytes (#528).

#include <cstddef>
#include <string>

#include <opencv2/core.hpp>

namespace grparse {

// The `rows` x `cols` image of `type` held in `*pixels` with `step` bytes a
// row, as a cv::Mat that owns the buffer: the string is moved into the Mat's
// storage and freed with the last Mat that shares it, so a page the PDF
// backend sent is not copied again. `*pixels` is left empty. A row stride
// wider than the row's own bytes is compacted in a copy, since the page
// path reads rasters as continuous images. The caller has checked that
// `*pixels` holds rows * step bytes.
cv::Mat adopt_raster_pixels(std::string* pixels, int rows, int cols, int type, size_t step);

}  // namespace grparse
