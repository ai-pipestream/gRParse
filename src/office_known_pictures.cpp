#include "office_known_pictures.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>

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
// show the picture everywhere: about a character.
constexpr int kSquare = 5;

// The smallest side of a picture that is compared: a smaller one has too
// little in it to be told by.
constexpr int kSmallestSide = 13;

// How far the page is from the picture in its worst square, as a share of the
// picture's own contrast. The same picture, scaled by another program, is
// mostly under the first; another line or word in it is over it, and other
// figures are over the second. One digit for another in a small label can be
// under the first too.
constexpr double kSameDifference = 0.07;
constexpr double kLikeDifference = 0.2;

// The same for the pixels at the picture's edge, where the page beside it
// shines through: the same picture is under this, a line along its edge over.
constexpr double kSameEdgeDifference = 0.15;

// The pixels that one page's comparisons may take, about a second of work.
// Reading and shrinking a pixel takes a share of what comparing one takes, and
// a comparison takes the first number at least.
constexpr double kFirstLookPixels = 10'000;
constexpr double kReadShare = 0.2;
constexpr double kMaxWorkPixels = 32'000'000;

// The largest picture that is read for a comparison: its pixels are not part
// of the memory the page's render was admitted with.
constexpr uint64_t kMaxComparedPixels = 24'000'000;

// A frame or a soft edge makes the box of a picture larger or smaller by up to
// this share.
constexpr double kFrameShare = 0.2;

bool sizes_within(double share, const TopDownBox& a, const TopDownBox& b) {
  const auto near = [share](double one, double other) { return std::abs(one - other) <= share * std::max(one, other); };
  return near(a.width(), b.width()) && near(a.height(), b.height());
}

bool same_size(const TopDownBox& a, const TopDownBox& b) { return sizes_within(kEdgeShare, a, b); }

// The image in color on paper of that color, or nothing when it is not held in
// the document, is too large or is in a format that is not read here. The page
// shows a photo as it is stored: the office core does not turn it by its tag. Only
// wanted_pixels of it are of use: a photo with four times as many is read at
// half its size, which takes less than half the work.
cv::Mat image_on_paper(const docv1::PictureItem& picture, const cv::Vec3b& paper, double wanted_pixels,
                       double* work) {
  const HeldImage held = held_image(picture.image());
  if (held.hold != ImageHold::kBytes ||
      held.bytes.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !encoded_image_within_pixel_cap(held.bytes)) {
    return {};
  }
  const uint64_t pixels = encoded_image_pixels(held.bytes);
  if (pixels > kMaxComparedPixels) return {};
  const bool halved = held.bytes.starts_with("\xff\xd8") && static_cast<double>(pixels) >= 4 * wanted_pixels;
  *work -= kReadShare * static_cast<double>(pixels) * (halved ? 0.5 : 1);
  const cv::Mat buffer(1, static_cast<int>(held.bytes.size()), CV_8UC1,
                       const_cast<char*>(held.bytes.data()));
  cv::Mat image;
  try {
    image = cv::imdecode(buffer, halved ? cv::IMREAD_REDUCED_COLOR_2 | cv::IMREAD_IGNORE_ORIENTATION
                                       : cv::IMREAD_UNCHANGED);
  } catch (const cv::Exception&) {
    // The document keeps its image as it is; there is only nothing to compare.
    return {};
  }
  if (image.empty()) return {};
  if (image.depth() == CV_16U) image.convertTo(image, CV_8U, 1.0 / 257);
  if (image.depth() != CV_8U) return {};
  cv::Mat color;
  if (image.channels() == 1) {
    cv::cvtColor(image, color, cv::COLOR_GRAY2BGR);
    return color;
  }
  if (image.channels() == 3) return image;
  if (image.channels() != 4) return {};
  color.create(image.size(), CV_8UC3);
  for (int y = 0; y < color.rows; ++y) {
    cv::Vec3b* out = color.ptr<cv::Vec3b>(y);
    const cv::Vec4b* in = image.ptr<cv::Vec4b>(y);
    for (int x = 0; x < color.cols; ++x) {
      const int alpha = in[x][3];
      for (int c = 0; c < 3; ++c) {
        out[x][c] = static_cast<uint8_t>((in[x][c] * alpha + paper[c] * (255 - alpha)) / 255);
      }
    }
  }
  return color;
}

// The picture at the size it has on the render, or nothing when there is
// nothing to compare: a picture of one color is found everywhere and nowhere.
// Takes the pixels it reads from work.
cv::Mat as_drawn(const docv1::PictureItem& picture, const TopDownBox& known,
                 double twips_per_pixel, const cv::Vec3b& paper, double* work) {
  const int width = static_cast<int>(std::lround(known.width() / twips_per_pixel));
  const int height = static_cast<int>(std::lround(known.height() / twips_per_pixel));
  // No page is as large as this.
  constexpr int kLargestSide = 20'000;
  if (width < kSmallestSide || height < kSmallestSide || width > kLargestSide || height > kLargestSide) return {};
  const double drawn_pixels = width * static_cast<double>(height);
  const cv::Mat image = image_on_paper(picture, paper, drawn_pixels, work);
  if (image.empty()) return {};
  *work -= kReadShare * drawn_pixels;
  cv::Mat drawn;
  cv::resize(image, drawn, {width, height}, 0, 0,
             width < image.cols ? cv::INTER_AREA : cv::INTER_LINEAR);
  cv::Mat gray;
  cv::cvtColor(drawn, gray, cv::COLOR_BGR2GRAY);
  cv::Scalar mean;
  cv::Scalar deviation;
  cv::meanStdDev(gray, mean, deviation);
  return deviation[0] < 1 ? cv::Mat() : drawn;
}

struct Match {
  double correlation = 0;
  cv::Point at;
};

// The picture with each of its shades as the page shows it on average, which
// is what grayscale, washout and the like do to it.
cv::Mat toned_like(const cv::Mat& shown, const cv::Mat& gray) {
  std::array<double, 256> sums{};
  std::array<int, 256> counts{};
  for (int y = 0; y < gray.rows; ++y) {
    const uint8_t* from = gray.ptr<uint8_t>(y);
    const uint8_t* to = shown.ptr<uint8_t>(y);
    for (int x = 0; x < gray.cols; ++x) {
      sums[from[x]] += to[x];
      ++counts[from[x]];
    }
  }
  cv::Mat shades(1, 256, CV_8UC1, cv::Scalar::all(0));
  for (int i = 0; i < 256; ++i) {
    if (counts[i] > 0) shades.at<uint8_t>(0, i) = cv::saturate_cast<uint8_t>(sums[i] / counts[i]);
  }
  cv::Mat toned;
  cv::LUT(gray, shades, toned);
  return toned;
}

Match best_match(const cv::Mat& shown, const cv::Mat& picture) {
  const auto match = [&shown](const cv::Mat& image) {
    cv::Mat scores;
    cv::matchTemplate(shown, image, scores, cv::TM_CCOEFF_NORMED);
    Match best;
    cv::minMaxLoc(scores, nullptr, &best.correlation, nullptr, &best.at);
    return best;
  };
  const Match best = match(picture);
  if (best.correlation >= kFirstCorrelation) return best;
  return match(toned_like(shown(cv::Rect(best.at, picture.size())), picture));
}

// How far each pixel is out of the range that the other image has around it.
// Two programs scale a thin line differently, and to another pixel.
cv::Mat out_of_range(const cv::Mat& image, const cv::Mat& other) {
  cv::Mat low;
  cv::Mat high;
  cv::erode(other, low, {});
  cv::dilate(other, high, {});
  const cv::Mat above = image - high;
  const cv::Mat below = low - image;
  cv::Mat outside;
  cv::max(above, below, outside);
  // Inside the range both are negative.
  cv::threshold(outside, outside, 0, 0, cv::THRESH_TOZERO);
  return outside;
}

// The largest difference between the page and the picture in any square, as a
// share of the picture's contrast: in gray, or in the color where they differ
// most. The page may show the picture lighter or darker as a whole.
double worst_square(const cv::Mat& shown, const cv::Mat& picture) {
  cv::Mat page;
  cv::Mat wanted;
  shown.convertTo(page, CV_32F);
  picture.convertTo(wanted, CV_32F);
  // One shade for all colors: another in each of them would be another color.
  const auto shade = [](const cv::Mat& image) { return cv::Scalar::all(cv::mean(image.reshape(1))[0]); };
  cv::subtract(page, shade(page), page);
  cv::subtract(wanted, shade(wanted), wanted);
  const double spread = wanted.dot(wanted);
  const double gain = spread > 0 ? page.dot(wanted) / spread : 0;
  wanted *= gain;
  double contrast = 0;
  for (int c = 0; c < wanted.channels(); ++c) {
    cv::Mat channel;
    cv::extractChannel(wanted, channel, c);
    double darkest = 0;
    double lightest = 0;
    cv::minMaxLoc(channel, &darkest, &lightest);
    contrast = std::max(contrast, lightest - darkest);
  }
  if (gain <= 0 || contrast < 1) return 1;
  cv::Mat difference;
  cv::max(out_of_range(page, wanted), out_of_range(wanted, page), difference);
  const auto worst_inside = [&](int edge) {
    const cv::Mat inner = difference(
        cv::Rect(edge, edge, difference.cols - 2 * edge, difference.rows - 2 * edge));
    cv::Mat squares;
    cv::blur(inner, squares, {kSquare, kSquare}, {-1, -1},
             cv::BORDER_REFLECT_101 | cv::BORDER_ISOLATED);
    double worst = 0;
    cv::minMaxLoc(squares.reshape(1), nullptr, &worst);
    return worst / contrast;
  };
  // The outermost pixel is the page's as much as the picture's, and the two
  // after it can still differ more than the rest.
  return std::max(worst_inside(3), worst_inside(1) * kSameDifference / kSameEdgeDifference);
}

// How far the page is from a picture, 1 for something else: from the picture
// as it is, and from its shapes in any shades. The document can show a picture
// in gray or washed out, so a drawing with the same shapes can be one of it.
struct Difference {
  double as_is = 1;
  double in_shape = 1;
};

// The difference at the detection, whose box can be off by a little. Takes the
// pixels it looks at from work.
Difference difference_at(const cv::Mat& raster, const TopDownBox& detected, const cv::Mat& picture,
                         double twips_per_pixel, double* work) {
  // At a smaller box there has to be room for the picture as well.
  const double slack_x = 2 * kEdgeShare * picture.cols + 1
      + std::max(0.0, picture.cols - detected.width() / twips_per_pixel) / 2;
  const double slack_y = 2 * kEdgeShare * picture.rows + 1
      + std::max(0.0, picture.rows - detected.height() / twips_per_pixel) / 2;
  const int left = static_cast<int>(std::floor(detected.left / twips_per_pixel - slack_x));
  const int top = static_cast<int>(std::floor(detected.top / twips_per_pixel - slack_y));
  const int right = static_cast<int>(std::ceil(detected.right / twips_per_pixel + slack_x));
  const int bottom = static_cast<int>(std::ceil(detected.bottom / twips_per_pixel + slack_y));
  const cv::Rect around =
      cv::Rect(left, top, right - left, bottom - top) & cv::Rect(0, 0, raster.cols, raster.rows);
  // A picture that hangs over the edge of the page is not shown whole.
  if (around.width < picture.cols || around.height < picture.rows) return {};
  *work -= std::max(kFirstLookPixels, kReadShare * around.area());
  cv::Mat shown;
  cv::Mat gray;
  cv::cvtColor(raster(around), shown, cv::COLOR_BGR2GRAY);
  cv::cvtColor(picture, gray, cv::COLOR_BGR2GRAY);

  const double scale = std::min(1.0, kFirstSide / std::max(picture.cols, picture.rows));
  const auto smaller = [scale](const cv::Mat& image, cv::Size least) {
    cv::Mat small;
    cv::resize(image, small,
               {std::max(static_cast<int>(std::lround(image.cols * scale)), least.width),
                std::max(static_cast<int>(std::lround(image.rows * scale)), least.height)},
               0, 0, cv::INTER_AREA);
    return small;
  };
  const cv::Mat small_picture = smaller(gray, {4, 4});
  if (best_match(smaller(shown, small_picture.size()), small_picture).correlation <
      kFirstCorrelation) {
    return {};
  }
  *work -= picture.cols * static_cast<double>(picture.rows);
  const Match match = best_match(shown, gray);
  if (match.correlation < kFirstCorrelation) return {};
  const cv::Rect at(match.at, picture.size());
  const double in_gray = worst_square(shown(at), gray);
  if (in_gray > kLikeDifference) return {.in_shape = worst_square(shown(at), toned_like(shown(at), gray))};
  // Two colors of a chart can be the same gray.
  return {.as_is = std::max(in_gray, worst_square(raster(around)(at), picture)), .in_shape = in_gray};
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
    if (known.seen_at.has_value() || !same_size(known.box, detected)) continue;
    known.seen_at = at_places_.size();
    break;
  }
  if (found) at_places_.push_back(detected);
  return found;
}

std::vector<bool> OfficeKnownPictures::drawn_at(std::span<const TopDownBox> detections,
                                                const cv::Mat& raster, double twips_per_pixel) const {
  const std::vector<bool> none(detections.size(), false);
  std::vector<bool> is_known = none;
  // The pictures each detection looks like, and the drawings that look like
  // each picture, by number: the detections, then those at known places, then
  // the pictures' own places.
  std::vector<std::vector<size_t>> pictures(detections.size());
  std::vector<std::vector<size_t>> drawings(known_.size());
  // The detections with a picture's shapes in other colors or in a frame. The
  // document can show it so, unless they are another picture as it is.
  std::vector<std::vector<size_t>> restyled(known_.size());
  std::vector<bool> has_own = none;
  // The matched pictures at the size they are drawn.
  std::vector<cv::Mat> images(known_.size());
  std::optional<cv::Vec3b> paper;
  // Pictures of one size that are too many or too large are not told apart in
  // time: the figures stay.
  double work = kMaxWorkPixels;

  const auto compare_detections = [&](size_t k) {
    const Known& known = known_[k];
    cv::Mat image;
    for (size_t d = 0; d < detections.size(); ++d) {
      if (!sizes_within(kFrameShare, known.box, detections[d])) continue;
      if (image.empty()) {
        if (!paper.has_value()) {
          std::array<cv::Mat, 3> colors;
          cv::split(raster, colors.data());
          paper = cv::Vec3b(static_cast<uint8_t>(paper_shade(colors[0])), static_cast<uint8_t>(paper_shade(colors[1])),
                            static_cast<uint8_t>(paper_shade(colors[2])));
        }
        image = as_drawn(*known.picture, known.box, twips_per_pixel, *paper, &work);
        if (image.empty() || work < 0) return;
      }
      const Difference difference = difference_at(raster, detections[d], image, twips_per_pixel, &work);
      if (work < 0) return;
      if (difference.in_shape > kLikeDifference) continue;
      images[k] = image;
      if (difference.as_is > kLikeDifference || !same_size(known.box, detections[d])) {
        restyled[k].push_back(d);
        continue;
      }
      drawings[k].push_back(d);
      pictures[d].push_back(k);
      if (difference.as_is > kSameDifference) continue;
      has_own[d] = true;
      if (!known.seen_at.has_value()) is_known[d] = true;
    }
  };
  for (size_t k = 0; k < known_.size(); ++k) {
    if (!known_[k].seen_at.has_value()) compare_detections(k);
    if (work < 0) return none;
  }

  // What is left counts the drawings against the pictures, for the detections
  // found to be known so far.
  for (size_t k = 0; k < known_.size(); ++k) {
    const Known& known = known_[k];
    if (known.seen_at.has_value()) {
      bool wanted = false;
      for (size_t d = 0; d < detections.size(); ++d) {
        wanted = wanted || (is_known[d] && same_size(known.box, detections[d]));
      }
      if (wanted) compare_detections(k);
      if (work < 0) return none;
    }
    if (drawings[k].empty()) continue;
    const auto looks_alike = [&](const TopDownBox& box, bool in_its_colors) {
      const Difference difference = difference_at(raster, box, images[k], twips_per_pixel, &work);
      return (in_its_colors ? difference.as_is : difference.in_shape) <= kLikeDifference;
    };
    // A picture that was found at its place is drawn there, also under a mark
    // that makes the page look different.
    bool at_its_place = known.seen_at.has_value();
    if (at_its_place) drawings[k].push_back(detections.size() + *known.seen_at);
    for (size_t p = 0; p < at_places_.size(); ++p) {
      const bool of_another = std::ranges::any_of(known_, [p](const Known& other) { return other.seen_at == p; });
      if (p == known.seen_at || !sizes_within(kFrameShare, known.box, at_places_[p]) || !looks_alike(at_places_[p], of_another)) continue;
      drawings[k].push_back(detections.size() + p);
      at_its_place = at_its_place || same_place(known.box, at_places_[p]);
    }
    // The detector can box a picture at its place too small, such as one with
    // wide margins. The page shows whether it is there. Pictures of one place
    // and size share that one drawing.
    if (!at_its_place && looks_alike(known.box, false)) {
      size_t first = 0;
      while (!same_place(known_[first].box, known.box) || !same_size(known_[first].box, known.box)) ++first;
      drawings[k].push_back(detections.size() + at_places_.size() + first);
    }
    if (work < 0) return none;
  }
  for (size_t d = 0; d < detections.size(); ++d) {
    std::vector<size_t> alike;
    for (const size_t k : pictures[d]) {
      alike.insert(alike.end(), drawings[k].begin(), drawings[k].end());
      std::ranges::copy_if(restyled[k], std::back_inserter(alike), [&](size_t other) { return !has_own[other]; });
    }
    std::ranges::sort(alike);
    const auto doubles = std::ranges::unique(alike);
    alike.erase(doubles.begin(), doubles.end());
    if (alike.size() > pictures[d].size()) is_known[d] = false;
  }
  return is_known;
}

}  // namespace grparse
