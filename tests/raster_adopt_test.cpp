// A page raster is kept as the bytes the PDF backend sent (#528): the Mat
// owns the response's buffer instead of a copy of it, outlives the string it
// came from, shares it with its copies, and a padded stride is compacted.
#include <cstdint>
#include <string>

#include <opencv2/core.hpp>

#include "../src/raster_adopt.h"
#include "support/check.h"

namespace {

using grparse_test::require;

std::string bgr_rows(int rows, int cols, int padding) {
  std::string pixels;
  for (int y = 0; y < rows; ++y) {
    for (int x = 0; x < cols * 3; ++x) pixels.push_back(static_cast<char>((y * 31 + x) % 251));
    pixels.append(static_cast<size_t>(padding), '\x7f');
  }
  return pixels;
}

void verify_continuous_raster_is_adopted_not_copied() {
  const int rows = 40, cols = 50;
  std::string pixels = bgr_rows(rows, cols, 0);
  const char* wire = pixels.data();
  cv::Mat page;
  {
    std::string message_bytes = std::move(pixels);  // the response message's field
    page = grparse::adopt_raster_pixels(&message_bytes, rows, cols, CV_8UC3, cols * 3);
    require(message_bytes.empty(), "the response is left without the pixels");
  }
  require(reinterpret_cast<const char*>(page.data) == wire,
          "the Mat's pixels are the buffer that arrived, not a copy");
  require(page.isContinuous() && page.rows == rows && page.cols == cols && page.type() == CV_8UC3,
          "the page keeps its shape");
  require(page.at<cv::Vec3b>(7, 9)[1] == static_cast<uint8_t>((7 * 31 + 9 * 3 + 1) % 251),
          "the pixels read back after the response is gone");
  cv::Mat shared = page;
  page.release();
  require(shared.at<cv::Vec3b>(39, 49)[2] == static_cast<uint8_t>((39 * 31 + 49 * 3 + 2) % 251),
          "a copy of the Mat keeps the buffer alive after the first one is released");
}

void verify_padded_raster_is_compacted() {
  const int rows = 3, cols = 5, padding = 1;
  std::string pixels = bgr_rows(rows, cols, padding);
  const cv::Mat page =
      grparse::adopt_raster_pixels(&pixels, rows, cols, CV_8UC3, cols * 3 + padding);
  require(page.isContinuous(), "a padded stride becomes a continuous image");
  require(page.at<cv::Vec3b>(2, 4)[0] == static_cast<uint8_t>((2 * 31 + 4 * 3) % 251),
          "the compacted rows hold the same pixels");
}

void verify_small_raster_survives_its_string() {
  std::string pixels("\x01\x02\x03", 3);  // short enough to live inside the string object
  const cv::Mat page = grparse::adopt_raster_pixels(&pixels, 1, 1, CV_8UC3, 3);
  pixels.assign("zzz");
  require(page.at<cv::Vec3b>(0, 0) == cv::Vec3b(1, 2, 3), "a small raster owns its own bytes");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("raster-adopt-test", "all checks passed", {
      verify_continuous_raster_is_adopted_not_copied,
      verify_padded_raster_is_compacted,
      verify_small_raster_survives_its_string,
  });
}
