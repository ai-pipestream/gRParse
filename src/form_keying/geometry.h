#pragma once

// Box geometry shared by the keying steps (docling keying/geometry.py and
// the docling_core BoundingBox methods it calls).

#include <array>
#include <map>
#include <optional>
#include <span>
#include <utility>

#include "form_keying/types.h"

namespace grparse::form_keying {

// BoundingBox.intersection_area_with, x_overlap_with, y_overlap_with,
// intersection_over_self and enclosing_bbox.
double intersection_area(const Box& a, const Box& b);
double x_overlap(const Box& a, const Box& b);
double y_overlap(const Box& a, const Box& b);
double intersection_over_self(const Box& self, const Box& other);
Box enclosing(std::span<const Box> boxes);

// CPython's sum() over floats: Neumaier's compensated summation, as every
// Python docling supports since 3.12 computes it.
double py_sum(std::span<const double> terms);

// Whether `outer` encloses `inner`, edges included (1e-6 tolerance).
bool contains(const Box& outer, const Box& inner);
// Horizontal plus vertical distance between two boxes; 0 when they touch.
double gap(const Box& a, const Box& b);
// Overlap of two intervals.
double span_overlap(double lo, double hi, double other_lo, double other_hi);

// Side from which a key faces a value, and how well it is aligned; nullopt
// for a purely diagonal key.
std::optional<std::pair<Side, double>> side_of(const Box& key_text, const Box& value);
// Space between a facing key and its value, within their shared band.
std::optional<Box> corridor(const Box& key_text, const Box& value, Side side);

using Point = std::array<double, 2>;
// Facing boundary points; the middle of the shared band when aligned.
std::pair<Point, Point> anchors(const Box& a, const Box& b);
// Whether the segment crosses the rectangle's interior.
bool obstructs(const Point& a, const Point& b, const Box& box, double tolerance);

// The band sharing most of [lo, hi], else the one with the nearest centre.
int band_index(double lo, double hi, const std::map<int, std::pair<double, double>>& bands);

}  // namespace grparse::form_keying
