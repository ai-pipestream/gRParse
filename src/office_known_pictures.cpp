#include "office_known_pictures.h"

#include <algorithm>
#include <array>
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

// The longer side, in pixels, at which a picture and the page are compared
// first. It rules out most pairs quickly, and nothing more: two diagrams with
// other words in the same boxes correlate at 0.9 here.
constexpr double kFirstSide = 96;
constexpr double kFirstCorrelation = 0.8;

// The side of the squares, in pixels of the render, in which the page has to
// show the picture everywhere: about a line of text.
constexpr int kSquare = 13;

// How far the page may be from the picture in any square, as a share of the
// picture's own contrast. The same picture, scaled by another program, stays
// under 0.07; one changed word in a diagram is over 0.14.
constexpr double kSquareDifference = 0.09;

// The largest picture that is read for a comparison: its pixels are not part
// of the memory the page's render was admitted with.
constexpr uint64_t kMaxComparedPixels = 24'000'000;

bool near(double a, double b) { return std::abs(a - b) <= kEdgeShare * std::max(a, b); }

bool same_size(const TopDownBox& a, const TopDownBox& b) {
  return near(a.width(), b.width()) && near(a.height(), b.height());
}

// The image as gray pixels on paper of that shade, or nothing when it is not held in
// the document, is too large or is in a format that is not read here.
cv::Mat gray_on_paper(const docv1::PictureItem& picture, int paper) {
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
      out[x] = static_cast<uint8_t>((out[x] * alpha + paper * (255 - alpha)) / 255);
    }
  }
  return gray;
}

// The picture at the size it has on the render, or nothing when there is
// nothing to compare: a picture of one color is found everywhere and nowhere.
cv::Mat as_drawn(const docv1::PictureItem& picture, const TopDownBox& known,
                 double twips_per_pixel, int paper) {
  const int width = static_cast<int>(std::lround(known.width() / twips_per_pixel));
  const int height = static_cast<int>(std::lround(known.height() / twips_per_pixel));
  // One smaller than a square has too little in it to be told by, and no page
  // is as large as the other limit.
  constexpr int kLargestSide = 20'000;
  if (width < kSquare || height < kSquare || width > kLargestSide || height > kLargestSide) return {};
  const cv::Mat gray = gray_on_paper(picture, paper);
  if (gray.empty()) return {};
  cv::Mat drawn;
  cv::resize(gray, drawn, {width, height}, 0, 0,
             width < gray.cols ? cv::INTER_AREA : cv::INTER_LINEAR);
  cv::Scalar mean;
  cv::Scalar deviation;
  cv::meanStdDev(drawn, mean, deviation);
  return deviation[0] < 1 ? cv::Mat() : drawn;
}

struct Match {
  double correlation = 0;
  cv::Point at;
};

Match best_match(const cv::Mat& shown, const cv::Mat& picture) {
  cv::Mat scores;
  cv::matchTemplate(shown, picture, scores, cv::TM_CCOEFF_NORMED);
  Match best;
  cv::minMaxLoc(scores, nullptr, &best.correlation, nullptr, &best.at);
  return best;
}

// The largest difference between the page and the picture in any square, as a
// share of the picture's contrast. The page may show the picture lighter or
// darker as a whole.
double worst_square(const cv::Mat& shown, const cv::Mat& picture) {
  cv::Mat page;
  cv::Mat wanted;
  // Two programs scale thin lines differently by a pixel or so.
  cv::GaussianBlur(shown, page, {5, 5}, 0);
  cv::GaussianBlur(picture, wanted, {5, 5}, 0);
  page.convertTo(page, CV_32F);
  wanted.convertTo(wanted, CV_32F);
  const double page_mean = cv::mean(page)[0];
  const double wanted_mean = cv::mean(wanted)[0];
  const cv::Mat page_part = page - page_mean;
  const cv::Mat wanted_part = wanted - wanted_mean;
  const double spread = wanted_part.dot(wanted_part);
  const double gain = spread > 0 ? page_part.dot(wanted_part) / spread : 0;
  double darkest = 0;
  double lightest = 0;
  cv::minMaxLoc(wanted, &darkest, &lightest);
  const double contrast = gain * (lightest - darkest);
  if (contrast < 1) return 1;
  cv::Mat difference = cv::abs(page_part - gain * wanted_part);
  cv::blur(difference, difference, {kSquare, kSquare});
  double worst = 0;
  cv::minMaxLoc(difference, nullptr, &worst);
  return worst / contrast;
}

// Whether the page shows the picture at the detection, whose box can be off
// by a little.
bool shows(const cv::Mat& raster, const TopDownBox& detected, const cv::Mat& picture,
           double twips_per_pixel) {
  const double slack_x = 2 * kEdgeShare * picture.cols + 1;
  const double slack_y = 2 * kEdgeShare * picture.rows + 1;
  const int left = static_cast<int>(std::floor(detected.left / twips_per_pixel - slack_x));
  const int top = static_cast<int>(std::floor(detected.top / twips_per_pixel - slack_y));
  const int right = static_cast<int>(std::ceil(detected.right / twips_per_pixel + slack_x));
  const int bottom = static_cast<int>(std::ceil(detected.bottom / twips_per_pixel + slack_y));
  const cv::Rect around =
      cv::Rect(left, top, right - left, bottom - top) & cv::Rect(0, 0, raster.cols, raster.rows);
  // A picture that hangs over the edge of the page is not shown whole.
  if (around.width < picture.cols || around.height < picture.rows) return false;
  cv::Mat shown;
  cv::cvtColor(raster(around), shown, cv::COLOR_BGR2GRAY);

  const double scale = std::min(1.0, kFirstSide / std::max(picture.cols, picture.rows));
  const auto smaller = [scale](const cv::Mat& image, cv::Size least) {
    cv::Mat small;
    cv::resize(image, small,
               {std::max(static_cast<int>(std::lround(image.cols * scale)), least.width),
                std::max(static_cast<int>(std::lround(image.rows * scale)), least.height)},
               0, 0, cv::INTER_AREA);
    return small;
  };
  const cv::Mat small_picture = smaller(picture, {4, 4});
  if (best_match(smaller(shown, small_picture.size()), small_picture).correlation <
      kFirstCorrelation) {
    return false;
  }
  const Match match = best_match(shown, picture);
  return match.correlation >= kFirstCorrelation &&
         worst_square(shown(cv::Rect(match.at, picture.size())), picture) <= kSquareDifference;
}

}  // namespace

int paper_shade(const cv::Mat& gray) {
  std::array<int, 256> shades{};
  for (int y = 0; y < gray.rows; ++y) {
    const uint8_t* row = gray.ptr<uint8_t>(y);
    for (int x = 0; x < gray.cols; ++x) ++shades[row[x]];
  }
  return static_cast<int>(std::ranges::max_element(shades) - shades.begin());
}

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
  for (Known& known : known_) {
    if (known.seen || !same_size(known.box, detected)) continue;
    if (!known.read) {
      if (!paper_.has_value()) {
        cv::Mat gray;
        cv::cvtColor(raster, gray, cv::COLOR_BGR2GRAY);
        paper_ = paper_shade(gray);
      }
      known.drawn = as_drawn(*known.picture, known.box, twips_per_pixel, *paper_);
      known.read = true;
    }
    if (known.drawn.empty() || !shows(raster, detected, known.drawn, twips_per_pixel)) continue;
    known.seen = true;
    return true;
  }
  return false;
}

}  // namespace grparse
