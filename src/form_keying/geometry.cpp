#include "form_keying/geometry.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace grparse::form_keying {

double intersection_area(const Box& a, const Box& b) {
  const double left = std::max(a.l, b.l);
  const double right = std::min(a.r, b.r);
  const double bottom = std::max(a.t, b.t);
  const double top = std::min(a.b, b.b);
  const double width = right - left;
  const double height = top - bottom;
  if (width <= 0 || height <= 0) return 0.0;
  return width * height;
}

double x_overlap(const Box& a, const Box& b) {
  return std::max(0.0, std::min(a.r, b.r) - std::max(a.l, b.l));
}

double y_overlap(const Box& a, const Box& b) {
  return std::max(0.0, std::min(a.b, b.b) - std::max(a.t, b.t));
}

double intersection_over_self(const Box& self, const Box& other) {
  const double area = self.area();
  return area > 0 ? intersection_area(self, other) / area : 0.0;
}

Box enclosing(std::span<const Box> boxes) {
  Box all = boxes.front();
  for (const Box& box : boxes.subspan(1)) {
    all.l = std::min(all.l, box.l);
    all.r = std::max(all.r, box.r);
    all.t = std::min(all.t, box.t);
    all.b = std::max(all.b, box.b);
  }
  return all;
}

double py_sum(std::span<const double> terms) {
  if (terms.empty()) return 0.0;
  double total = terms.front();
  double carry = 0.0;
  for (const double x : terms.subspan(1)) {
    const double next = total + x;
    carry += std::fabs(total) >= std::fabs(x) ? (total - next) + x : (x - next) + total;
    total = next;
  }
  if (carry != 0.0 && std::isfinite(carry)) total += carry;
  return total;
}

bool contains(const Box& outer, const Box& inner) {
  return outer.l <= inner.l + 1e-6 && outer.t <= inner.t + 1e-6 && outer.r >= inner.r - 1e-6 &&
         outer.b >= inner.b - 1e-6;
}

double gap(const Box& a, const Box& b) {
  return std::max({0.0, a.l - b.r, b.l - a.r}) + std::max({0.0, a.t - b.b, b.t - a.b});
}

double span_overlap(double lo, double hi, double other_lo, double other_hi) {
  return std::max(0.0, std::min(hi, other_hi) - std::max(lo, other_lo));
}

std::optional<std::pair<Side, double>> side_of(const Box& key_text, const Box& value) {
  if (intersection_area(key_text, value) >= 0.5 * std::min(key_text.area(), value.area())) {
    return std::pair{Side::kInside, 1.0};
  }
  const double rows = y_overlap(key_text, value);
  const double columns = x_overlap(key_text, value);
  bool vertical = false;
  if (rows > 0 && columns > 0) {
    // A partial overlap, typically a key straddling the value's top edge
    // inside the same printed box: use the axis it sticks out along.
    vertical = rows / key_text.height() <= columns / key_text.width();
  } else {
    vertical = columns > 0;
  }
  if (vertical) {
    const bool up = key_text.t + key_text.b < value.t + value.b;
    return std::pair{up ? Side::kUp : Side::kDown,
                     columns / std::min(key_text.width(), value.width())};
  }
  if (rows > 0) {
    const bool left = key_text.l + key_text.r < value.l + value.r;
    return std::pair{left ? Side::kLeft : Side::kRight,
                     rows / std::min(key_text.height(), value.height())};
  }
  return std::nullopt;
}

std::optional<Box> corridor(const Box& key_text, const Box& value, Side side) {
  Box box;
  switch (side) {
    case Side::kLeft:
      box = {key_text.r, std::max(key_text.t, value.t), value.l, std::min(key_text.b, value.b)};
      break;
    case Side::kRight:
      box = {value.r, std::max(key_text.t, value.t), key_text.l, std::min(key_text.b, value.b)};
      break;
    case Side::kUp:
      box = {std::max(key_text.l, value.l), key_text.b, std::min(key_text.r, value.r), value.t};
      break;
    case Side::kDown:
      box = {std::max(key_text.l, value.l), value.b, std::min(key_text.r, value.r), key_text.t};
      break;
    case Side::kInside:
      return std::nullopt;
  }
  if (box.r <= box.l || box.b <= box.t) return std::nullopt;
  return box;
}

std::pair<Point, Point> anchors(const Box& a, const Box& b) {
  const auto axis = [](double lo, double hi, double other_lo,
                       double other_hi) -> std::pair<double, double> {
    if (hi < other_lo) return {hi, other_lo};
    if (other_hi < lo) return {lo, other_hi};
    const double mid = (std::max(lo, other_lo) + std::min(hi, other_hi)) / 2;
    return {mid, mid};
  };
  const auto [ax, bx] = axis(a.l, a.r, b.l, b.r);
  const auto [ay, by] = axis(a.t, a.b, b.t, b.b);
  return {Point{ax, ay}, Point{bx, by}};
}

bool obstructs(const Point& a, const Point& b, const Box& box, double tolerance) {
  double lower = 0.0;
  double upper = 1.0;
  const double los[2] = {box.l, box.t};
  const double his[2] = {box.r, box.b};
  for (int axis = 0; axis < 2; ++axis) {
    const double lo = los[axis] + tolerance;
    const double hi = his[axis] - tolerance;
    if (lo >= hi) return false;
    const double start = a[axis];
    const double delta = b[axis] - start;
    if (std::fabs(delta) < 1e-12) {
      if (!(lo < start && start < hi)) return false;
      continue;
    }
    double near = (lo - start) / delta;
    double far = (hi - start) / delta;
    if (far < near) std::swap(near, far);
    lower = std::max(lower, near);
    upper = std::min(upper, far);
    if (lower >= upper) return false;
  }
  return lower < upper;
}

int band_index(double lo, double hi, const std::map<int, std::pair<double, double>>& bands) {
  // max over (shared, -k): the largest overlap, the smallest index on a tie.
  int best = bands.begin()->first;
  double best_shared = -1.0;
  for (const auto& [k, band] : bands) {
    const double shared = span_overlap(lo, hi, band.first, band.second);
    if (shared > best_shared) {
      best = k;
      best_shared = shared;
    }
  }
  if (best_shared > 0) return best;
  const double middle = (lo + hi) / 2;
  int nearest = bands.begin()->first;
  double nearest_distance = std::numeric_limits<double>::infinity();
  for (const auto& [k, band] : bands) {
    const double terms[2] = {band.first, band.second};
    const double distance = std::fabs(py_sum(terms) / 2 - middle);
    if (distance < nearest_distance) {
      nearest = k;
      nearest_distance = distance;
    }
  }
  return nearest;
}

}  // namespace grparse::form_keying
