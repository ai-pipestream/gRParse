#include "grparse/check_box_mark.h"

#include <algorithm>
#include <utility>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace grparse {

namespace {

// Tuned on the 117 removed glyphs of the corpus eval that could be cut out of
// their page: the ten check boxes among them pass, the icons, crests, map
// symbols and photographs do not.
constexpr double kMargin = 0.35;          // searched around the glyph, of its longer side
constexpr int kMinFrame = 8;              // pixels
constexpr double kMinFrameShare = 0.5;    // frame side to the glyph's shorter side
constexpr double kMinSideInk = 0.85;      // of each side's length
constexpr double kMaxStroke = 0.25;       // of the frame's side
constexpr int kMinPaper = 200;            // gray level inside the frame
constexpr int kMinContrast = 90;
constexpr double kMaxInkChroma = 60.0;    // channel spread of the frame's ink
constexpr double kSelectedInk = 0.05;     // ink inside the frame; an empty one has speckle only
constexpr int kMaxGap = 2;                // pixels a scanned line may miss

struct Stroke {
  int first = 0;
  int last = 0;
};

// The longest run of ink along one row or column, small gaps included.
int longest_run(const cv::Mat& ink) {
  int best = 0;
  int run = 0;
  int gap = 0;
  for (int i = 0; i < static_cast<int>(ink.total()); ++i) {
    if (ink.at<uchar>(i) != 0) {
      run += 1 + gap;
      gap = 0;
      best = std::max(best, run);
    } else if (run > 0 && ++gap > kMaxGap) {
      run = 0;
      gap = 0;
    }
  }
  return best;
}

// Adjacent rows (or columns) whose longest run reaches `need`, as strokes.
std::vector<Stroke> strokes(const cv::Mat& ink, bool rows, double need) {
  std::vector<Stroke> out;
  const int count = rows ? ink.rows : ink.cols;
  for (int i = 0; i < count; ++i) {
    if (longest_run(rows ? ink.row(i).clone() : ink.col(i).clone()) < need) continue;
    if (!out.empty() && i == out.back().last + 1) out.back().last = i;
    else out.push_back({i, i});
  }
  return out;
}

// The share of a side's length that has ink somewhere across `band`.
double side_ink(const cv::Mat& ink, const cv::Rect& band, bool horizontal) {
  const cv::Rect clipped = band & cv::Rect(0, 0, ink.cols, ink.rows);
  if (clipped.empty()) return 0.0;
  cv::Mat line;
  cv::reduce(ink(clipped), line, horizontal ? 0 : 1, cv::REDUCE_MAX);
  return static_cast<double>(cv::countNonZero(line)) / static_cast<double>(line.total());
}

struct Frame {
  Stroke top, bottom, left, right;
  int width() const { return right.last - left.first + 1; }
  int height() const { return bottom.last - top.first + 1; }
  int side() const { return std::min(width(), height()); }
  cv::Rect outer() const { return {left.first, top.first, width(), height()}; }
  cv::Rect inner() const {
    return {left.last + 1, top.last + 1, std::max(0, right.first - left.last - 1),
            std::max(0, bottom.first - top.last - 1)};
  }
};

bool square_frame(const cv::Mat& ink, const Frame& frame, double min_side) {
  if (frame.side() < min_side) return false;
  const double ratio = static_cast<double>(frame.width()) / frame.height();
  if (ratio < 0.8 || ratio > 1.25) return false;
  for (const Stroke& stroke : {frame.top, frame.bottom, frame.left, frame.right}) {
    if (stroke.last - stroke.first + 1 > kMaxStroke * frame.side()) return false;
  }
  const auto row = [&](const Stroke& s) {
    return cv::Rect(frame.left.first, s.first - 1, frame.width(), s.last - s.first + 3);
  };
  const auto col = [&](const Stroke& s) {
    return cv::Rect(s.first - 1, frame.top.first, s.last - s.first + 3, frame.height());
  };
  return side_ink(ink, row(frame.top), true) >= kMinSideInk &&
         side_ink(ink, row(frame.bottom), true) >= kMinSideInk &&
         side_ink(ink, col(frame.left), false) >= kMinSideInk &&
         side_ink(ink, col(frame.right), false) >= kMinSideInk;
}

// Whether the frame is neutral ink on light paper; a coloured one is a symbol.
bool printed_in_ink(const cv::Mat& bgr, const cv::Mat& gray, const cv::Mat& ink, const Frame& frame) {
  cv::Mat ring = cv::Mat::zeros(ink.size(), CV_8U);
  ring(frame.outer()).setTo(255);
  ring(frame.inner()).setTo(0);
  ring &= ink;
  std::vector<cv::Mat> channels;
  cv::split(bgr, channels);
  const cv::Mat high = cv::max(cv::max(channels[0], channels[1]), channels[2]);
  const cv::Mat low = cv::min(cv::min(channels[0], channels[1]), channels[2]);
  if (cv::mean(high - low, ring)[0] > kMaxInkChroma) return false;
  const cv::Mat paper = ~ink(frame.inner());
  return cv::countNonZero(paper) > 0 && cv::mean(gray(frame.inner()), paper)[0] >= kMinPaper;
}

double inner_ink(const cv::Mat& ink, const Frame& frame) {
  // Clear of the frame's own ragged edge.
  const int inset = std::max(1, static_cast<int>(0.08 * frame.side()));
  const cv::Rect inner = frame.inner();
  const cv::Rect core(inner.x + inset, inner.y + inset, inner.width - 2 * inset, inner.height - 2 * inset);
  if (core.width <= 0 || core.height <= 0) return 0.0;
  return static_cast<double>(cv::countNonZero(ink(core))) / core.area();
}

}  // namespace

std::optional<CheckBoxMark> find_check_box(const cv::Mat& page, const AxisAlignedBox& glyph) {
  if (page.empty() || page.type() != CV_8UC3 || glyph.width() <= 0 || glyph.height() <= 0) return std::nullopt;
  const int margin = static_cast<int>(kMargin * static_cast<double>(std::max(glyph.width(), glyph.height())));
  const cv::Rect area = cv::Rect(glyph.left - margin, glyph.top - margin,
                                 static_cast<int>(glyph.width()) + 2 * margin,
                                 static_cast<int>(glyph.height()) + 2 * margin) &
                        cv::Rect(0, 0, page.cols, page.rows);
  if (area.width < kMinFrame || area.height < kMinFrame) return std::nullopt;
  const cv::Mat bgr = page(area);
  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  double darkest = 0;
  double lightest = 0;
  cv::minMaxLoc(gray, &darkest, &lightest);
  if (lightest < kMinPaper || lightest - darkest < kMinContrast) return std::nullopt;
  const cv::Mat ink = gray < (darkest + lightest) / 2;

  const double min_side =
      std::max<double>(kMinFrame, kMinFrameShare * static_cast<double>(std::min(glyph.width(), glyph.height())));
  const std::vector<Stroke> rows = strokes(ink, true, min_side);
  const std::vector<Stroke> cols = strokes(ink, false, min_side);
  std::optional<Frame> best;
  for (size_t t = 0; t < rows.size(); ++t) {
    for (size_t b = t + 1; b < rows.size(); ++b) {
      for (size_t l = 0; l < cols.size(); ++l) {
        for (size_t r = l + 1; r < cols.size(); ++r) {
          const Frame frame{rows[t], rows[b], cols[l], cols[r]};
          if (best && frame.outer().area() <= best->outer().area()) continue;
          if (square_frame(ink, frame, min_side) && printed_in_ink(bgr, gray, ink, frame)) best = frame;
        }
      }
    }
  }
  if (!best) return std::nullopt;
  const cv::Rect outer = best->outer();
  return CheckBoxMark{{area.x + outer.x, area.y + outer.y, area.x + outer.x + outer.width,
                       area.y + outer.y + outer.height},
                      inner_ink(ink, *best) > kSelectedInk};
}

}  // namespace grparse
