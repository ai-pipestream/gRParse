#include "pdf_printed_rules.h"

#include <cmath>
#include <optional>

#include "grparse/ruled_table.h"

namespace grparse {
namespace {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

// In points. A stroke or a filled bar thicker than this is a band, not a
// rule; a segment further than kStraight off the axis is slanted.
constexpr double kThin = 3.5;
constexpr double kStraight = 0.5;
// Paint lighter than this on every channel does not show on paper.
constexpr double kWhite = 0.95;

bool shows(const pdfv1::VectorShape& shape, bool stroke) {
  const bool has = stroke ? shape.has_stroke_color() : shape.has_fill_color();
  if (!has) return true;
  const pdfv1::Color& color = stroke ? shape.stroke_color() : shape.fill_color();
  if (color.alpha() <= 0.0) return false;
  return !(color.red() >= kWhite && color.green() >= kWhite && color.blue() >= kWhite);
}

struct Placer {
  const PdfPageFrame& frame;
  double scale;
  std::vector<PrintedRule>* out;

  // A straight piece between two points of the backend's frame.
  void segment(double x0, double y0, double x1, double y1) const {
    pdfv1::BoundingBox box;
    box.set_x0(std::min(x0, x1));
    box.set_y0(std::min(y0, y1));
    box.set_x1(std::max(x0, x1));
    box.set_y1(std::max(y0, y1));
    bar(box);
  }

  // A box at most kStraight (a segment) or kThin (a filled bar) across.
  void bar(const pdfv1::BoundingBox& box) const {
    const auto [left, top, right, bottom] = frame.place(box);
    const double width = right - left;
    const double height = bottom - top;
    if (height <= width) {
      out->push_back({true, (top + bottom) / 2 * scale, left * scale, right * scale});
    } else {
      out->push_back({false, (left + right) / 2 * scale, top * scale, bottom * scale});
    }
  }
};

void stroked(const pdfv1::VectorShape& shape, const Placer& placer) {
  std::optional<pdfv1::PathPoint> start;
  std::optional<pdfv1::PathPoint> at;
  const auto line = [&](const pdfv1::PathPoint& to) {
    if (at.has_value()) {
      const double dx = std::fabs(to.x() - at->x());
      const double dy = std::fabs(to.y() - at->y());
      if ((dx <= kStraight) != (dy <= kStraight)) placer.segment(at->x(), at->y(), to.x(), to.y());
    }
    at = to;
  };
  for (const pdfv1::PathSegment& step : shape.segments()) {
    switch (step.op_case()) {
      case pdfv1::PathSegment::kMoveTo:
        start = step.move_to();
        at = step.move_to();
        break;
      case pdfv1::PathSegment::kLineTo:
        line(step.line_to());
        break;
      case pdfv1::PathSegment::kCubicTo:
        at = step.cubic_to().end();
        break;
      case pdfv1::PathSegment::kClose:
        if (start.has_value()) line(*start);
        break;
      default:
        break;
    }
  }
}

}  // namespace

PrintedRules pdf_printed_rules(std::span<const pdfv1::VectorShape> shapes,
                               const PdfPageFrame& frame, double scale) {
  std::vector<PrintedRule> pieces;
  const Placer placer{frame, scale, &pieces};
  for (const pdfv1::VectorShape& shape : shapes) {
    const pdfv1::PathPaintMode mode = shape.paint_mode();
    const bool strokes =
        mode == pdfv1::PATH_PAINT_MODE_STROKE || mode == pdfv1::PATH_PAINT_MODE_FILL_STROKE;
    const bool fills =
        mode == pdfv1::PATH_PAINT_MODE_FILL || mode == pdfv1::PATH_PAINT_MODE_FILL_STROKE;
    if (strokes && shows(shape, true) &&
        !(shape.has_line_width() && shape.line_width() > kThin)) {
      stroked(shape, placer);
    }
    if (fills && !strokes && shows(shape, false) && shape.has_bbox()) {
      const double width = shape.bbox().x1() - shape.bbox().x0();
      const double height = shape.bbox().y1() - shape.bbox().y0();
      if (std::min(width, height) <= kThin && std::max(width, height) > kThin) {
        placer.bar(shape.bbox());
      }
    }
  }
  return {scale, join_printed_rules(std::move(pieces), scale)};
}

}  // namespace grparse
