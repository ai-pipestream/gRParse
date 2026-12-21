#include "form_box_grid.h"

#include <algorithm>
#include <cmath>

namespace grparse::pdf_form {
namespace fk = form_keying;
namespace {

// A box covering more cells than this is offered to every query instead.
constexpr long kWideCells = 16;
// Cells on each side at most: about one box per cell up to this.
constexpr int kMaxSide = 1024;

bool finite(const fk::Box& box) { return std::isfinite(box.l + box.t + box.r + box.b); }

}  // namespace

BoxGrid::BoxGrid(std::span<const fk::Box> boxes) {
  double right = 0.0;
  double bottom = 0.0;
  bool any = false;
  for (const fk::Box& box : boxes) {
    if (!finite(box)) continue;
    const double l = std::min(box.l, box.r);
    const double r = std::max(box.l, box.r);
    const double t = std::min(box.t, box.b);
    const double b = std::max(box.t, box.b);
    left_ = any ? std::min(left_, l) : l;
    top_ = any ? std::min(top_, t) : t;
    right = any ? std::max(right, r) : r;
    bottom = any ? std::max(bottom, b) : b;
    any = true;
  }
  if (!any) return;
  const int side = std::clamp(
      static_cast<int>(std::ceil(std::sqrt(static_cast<double>(boxes.size())))), 1, kMaxSide);
  columns_ = side;
  rows_ = side;
  cell_width_ = std::max((right - left_) / columns_, 1e-9);
  cell_height_ = std::max((bottom - top_) / rows_, 1e-9);
  cells_.resize(static_cast<size_t>(columns_) * static_cast<size_t>(rows_));
  for (size_t i = 0; i < boxes.size(); ++i) {
    if (!finite(boxes[i])) continue;
    const Span span = span_of(boxes[i]);
    const long covered = static_cast<long>(span.last_column - span.first_column + 1) *
                         (span.last_row - span.first_row + 1);
    if (covered > kWideCells) {
      wide_.push_back(static_cast<int>(i));
      continue;
    }
    for (int row = span.first_row; row <= span.last_row; ++row) {
      for (int column = span.first_column; column <= span.last_column; ++column) {
        cells_[static_cast<size_t>(row) * static_cast<size_t>(columns_) +
               static_cast<size_t>(column)]
            .push_back(static_cast<int>(i));
      }
    }
  }
}

BoxGrid::Span BoxGrid::span_of(const fk::Box& box) const {
  const auto clamp_to = [](double at, int count) {
    if (!(at > 0.0)) return 0;
    if (at >= count - 1) return count - 1;
    return static_cast<int>(at);
  };
  const double l = std::min(box.l, box.r);
  const double r = std::max(box.l, box.r);
  const double t = std::min(box.t, box.b);
  const double b = std::max(box.t, box.b);
  return {clamp_to((l - left_) / cell_width_, columns_),
          clamp_to((r - left_) / cell_width_, columns_),
          clamp_to((t - top_) / cell_height_, rows_),
          clamp_to((b - top_) / cell_height_, rows_)};
}

std::vector<int> BoxGrid::near(const fk::Box& box) const {
  if (columns_ == 0) return {};
  if (!finite(box)) {
    // No cell holds it; offer every box, as a plain scan would see them.
    std::vector<int> all;
    for (const auto& cell : cells_) all.insert(all.end(), cell.begin(), cell.end());
    all.insert(all.end(), wide_.begin(), wide_.end());
    std::ranges::sort(all);
    all.erase(std::unique(all.begin(), all.end()), all.end());
    return all;
  }
  const Span span = span_of(box);
  std::vector<int> found = wide_;
  for (int row = span.first_row; row <= span.last_row; ++row) {
    for (int column = span.first_column; column <= span.last_column; ++column) {
      const auto& cell = cells_[static_cast<size_t>(row) * static_cast<size_t>(columns_) +
                                static_cast<size_t>(column)];
      found.insert(found.end(), cell.begin(), cell.end());
    }
  }
  std::ranges::sort(found);
  found.erase(std::unique(found.begin(), found.end()), found.end());
  return found;
}

}  // namespace grparse::pdf_form
