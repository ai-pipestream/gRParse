#include "office_known_pictures.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "grparse/image_ref.h"
#include "grparse/in_memory_document.h"

namespace docv1 = ai::pipestream::document::v1;

namespace grparse {
namespace {

constexpr double kDuplicateIou = 0.5;

// A detector's edges are off by a few percent of a picture's side.
constexpr double kEdgeShare = 0.05;

// The longer side, in pixels, at which a picture and the page are compared.
// Enough to tell two charts apart, and quick whatever the picture's own size.
constexpr double kComparedSide = 96;

// The correlation from which the page shows the picture. The same picture
// drawn at another scale reaches 0.98 and more, two figures of one size stay
// under 0.4.
constexpr double kSamePixels = 0.8;

// The largest picture that is read for a comparison: its pixels are not part
// of the memory the page's render was admitted with.
constexpr uint64_t kMaxComparedPixels = 24'000'000;

bool near(double a, double b) { return std::abs(a - b) <= kEdgeShare * std::max(a, b); }

bool same_size(const TopDownBox& a, const TopDownBox& b) {
  return near(a.width(), b.width()) && near(a.height(), b.height());
}

// The image as gray pixels on white paper, or nothing when it is not held in
// the document, is too large or is in a format that is not read here.
cv::Mat gray_on_white(const docv1::PictureItem& picture) {
  const HeldImage held = held_image(picture.image());
  if (held.hold != ImageHold::kBytes ||
      held.bytes.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !encoded_image_within_pixel_cap(held.bytes) ||
      encoded_image_pixels(held.bytes) > kMaxComparedPixels) {
    return {};
  }
  const cv::Mat buffer(1, static_cast<int>(held.bytes.size()), CV_8UC1,
                       const_cast<char*>(held.bytes.data()));
  cv::Mat image;
  try {
    image = cv::imdecode(buffer, cv::IMREAD_UNCHANGED);
  } catch (const cv::Exception&) {
    // The document keeps its image as it is; there is only nothing to compare.
    return {};
  }
  if (image.empty()) return {};
  if (image.depth() == CV_16U) image.convertTo(image, CV_8U, 1.0 / 257);
  if (image.depth() != CV_8U) return {};
  cv::Mat gray;
  if (image.channels() == 1) return image;
  if (image.channels() == 3) {
    cv::cvtColor(image, gray, cv::COLOR_BGR2GRAY);
    return gray;
  }
  if (image.channels() != 4) return {};
  cv::cvtColor(image, gray, cv::COLOR_BGRA2GRAY);
  for (int y = 0; y < gray.rows; ++y) {
    uint8_t* out = gray.ptr<uint8_t>(y);
    const cv::Vec4b* in = image.ptr<cv::Vec4b>(y);
    for (int x = 0; x < gray.cols; ++x) {
      const int alpha = in[x][3];
      out[x] = static_cast<uint8_t>((out[x] * alpha + 255 * (255 - alpha)) / 255);
    }
  }
  return gray;
}

cv::Size at_least(double width, double height, cv::Size least) {
  return {std::max(static_cast<int>(std::lround(width)), least.width),
          std::max(static_cast<int>(std::lround(height)), least.height)};
}

// How much smaller than on the raster a picture of this size is compared.
double compared_scale(const TopDownBox& known, double twips_per_pixel) {
  return std::min(1.0, kComparedSide * twips_per_pixel / std::max(known.width(), known.height()));
}

// The picture as it is compared, or nothing when there is nothing to compare:
// a picture of one color is found everywhere and nowhere.
cv::Mat compared_picture(const docv1::PictureItem& picture, const TopDownBox& known,
                         double twips_per_pixel) {
  const cv::Mat gray = gray_on_white(picture);
  if (gray.empty()) return {};
  const double scale = compared_scale(known, twips_per_pixel) / twips_per_pixel;
  cv::Mat small;
  cv::resize(gray, small, at_least(known.width() * scale, known.height() * scale, {4, 4}), 0, 0,
             cv::INTER_AREA);
  cv::Scalar mean;
  cv::Scalar deviation;
  cv::meanStdDev(small, mean, deviation);
  return deviation[0] < 1 ? cv::Mat() : small;
}

// How well the page shows the picture around the detection: the best
// correlation over the places its box can be off by.
double match(const cv::Mat& picture, const TopDownBox& known, const TopDownBox& detected,
             const cv::Mat& raster, double twips_per_pixel) {
  const double slack_x = 2 * kEdgeShare * known.width();
  const double slack_y = 2 * kEdgeShare * known.height();
  const int left = static_cast<int>(std::floor((detected.left - slack_x) / twips_per_pixel));
  const int top = static_cast<int>(std::floor((detected.top - slack_y) / twips_per_pixel));
  const int right = static_cast<int>(std::ceil((detected.right + slack_x) / twips_per_pixel));
  const int bottom = static_cast<int>(std::ceil((detected.bottom + slack_y) / twips_per_pixel));
  const cv::Rect around =
      cv::Rect(left, top, right - left, bottom - top) & cv::Rect(0, 0, raster.cols, raster.rows);
  if (around.empty()) return 0;
  const double scale = compared_scale(known, twips_per_pixel);
  cv::Mat shown;
  cv::cvtColor(raster(around), shown, cv::COLOR_BGR2GRAY);
  cv::resize(shown, shown, at_least(around.width * scale, around.height * scale, picture.size()), 0,
             0, cv::INTER_AREA);
  cv::Mat scores;
  cv::matchTemplate(shown, picture, scores, cv::TM_CCOEFF_NORMED);
  double best = 0;
  cv::minMaxLoc(scores, nullptr, &best);
  return best;
}

}  // namespace

bool same_place(const TopDownBox& a, const TopDownBox& b) {
  const double left = std::max(a.left, b.left);
  const double top = std::max(a.top, b.top);
  const double right = std::min(a.right, b.right);
  const double bottom = std::min(a.bottom, b.bottom);
  const double intersection = std::max(0.0, right - left) * std::max(0.0, bottom - top);
  const auto contains_center = [](const TopDownBox& outer, const TopDownBox& inner) {
    const double x = (inner.left + inner.right) / 2;
    const double y = (inner.top + inner.bottom) / 2;
    return x >= outer.left && x <= outer.right && y >= outer.top && y <= outer.bottom;
  };
  if (intersection > 0 && (contains_center(a, b) || contains_center(b, a))) return true;
  const double union_area = a.width() * a.height() + b.width() * b.height() - intersection;
  return union_area > 0 && intersection / union_area >= kDuplicateIou;
}

OfficeKnownPictures::OfficeKnownPictures(const docv1::Document& document, int page,
                                         double page_height) {
  for (const docv1::PictureItem& picture : document.pictures()) {
    for (const docv1::ProvenanceItem& entry : picture.prov()) {
      if (entry.page_no() != page || !entry.has_bbox()) continue;
      Known known;
      known.box = top_down_box(entry.bbox(), page_height);
      known.picture = &picture;
      known_.push_back(std::move(known));
    }
  }
}

bool OfficeKnownPictures::at_place(const TopDownBox& detected) {
  bool found = false;
  for (Known& known : known_) {
    if (!same_place(known.box, detected)) continue;
    found = true;
    // A detection of another size (a whole group, a part of a picture)
    // leaves the picture to be found.
    if (known.seen || !same_size(known.box, detected)) continue;
    known.seen = true;
    break;
  }
  return found;
}

bool OfficeKnownPictures::drawn_at(const TopDownBox& detected, const cv::Mat& raster,
                                   double twips_per_pixel) {
  Known* best = nullptr;
  double best_score = kSamePixels;
  for (Known& known : known_) {
    if (known.seen || !same_size(known.box, detected)) continue;
    if (!known.read) {
      known.compared = compared_picture(*known.picture, known.box, twips_per_pixel);
      known.read = true;
    }
    if (known.compared.empty()) continue;
    const double score = match(known.compared, known.box, detected, raster, twips_per_pixel);
    if (score < best_score) continue;
    best = &known;
    best_score = score;
  }
  if (best == nullptr) return false;
  best->seen = true;
  return true;
}

}  // namespace grparse
