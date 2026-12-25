#pragma once

// ONNX's rules for shapes, which the folding of constants (graph_fold.cpp) and the recording of a plan
// (graph_record*.cpp, graph_runtime_more.cpp) both follow.  Nothing is returned for what a shape cannot do: each
// caller refuses it by the name of its node.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace grparse::levelzero::graph {

using Shape = std::vector<int64_t>;

// The shape both are repeated to: an axis of one element takes the other's size, and stays empty beside an empty one.
inline std::optional<Shape> broadcast_shape(const Shape& a, const Shape& b) {
  Shape out(std::max(a.size(), b.size()));
  const auto aligned = [&](const Shape& s, size_t d) {
    return d + s.size() < out.size() ? 1 : s[d + s.size() - out.size()];
  };
  for (size_t d = 0; d < out.size(); ++d) {
    const int64_t x = aligned(a, d), y = aligned(b, d);
    if (x < 0 || y < 0 || (x != y && x != 1 && y != 1)) return std::nullopt;
    out[d] = x == 1 ? y : x;
  }
  return out;
}

// An axis counted from the front; a negative one counts from the end.
inline std::optional<size_t> axis_in(int64_t axis, size_t rank) {
  const int64_t at = axis < 0 ? axis + int64_t(rank) : axis;
  return at < 0 || at >= int64_t(rank) ? std::nullopt : std::optional(size_t(at));
}

// The axes counted from the front, in ascending order, each named once.
inline std::optional<std::vector<size_t>> axes_in(const Shape& axes, size_t rank) {
  std::vector<size_t> out;
  for (const int64_t axis : axes) {
    const auto at = axis_in(axis, rank);
    if (!at) return std::nullopt;
    out.push_back(*at);
  }
  std::ranges::sort(out);
  if (std::ranges::adjacent_find(out) != out.end()) return std::nullopt;
  return out;
}

// `dims` without the axes a Squeeze names, or without every axis of one element when it names none.
inline std::optional<Shape> squeezed(Shape dims, const Shape& axes) {
  if (axes.empty()) {
    std::erase(dims, 1);
    return dims;
  }
  const auto named = axes_in(axes, dims.size());
  if (!named) return std::nullopt;
  for (size_t i = named->size(); i-- > 0;) {
    if (dims[(*named)[i]] != 1) return std::nullopt;
    dims.erase(dims.begin() + std::ptrdiff_t((*named)[i]));
  }
  return dims;
}

// `dims` with an axis of one element at each place an Unsqueeze names, counted in the shape it gives.
inline std::optional<Shape> unsqueezed(Shape dims, const Shape& axes) {
  const auto named = axes_in(axes, dims.size() + axes.size());
  if (!named) return std::nullopt;
  for (const size_t axis : *named) dims.insert(dims.begin() + std::ptrdiff_t(axis), 1);
  return dims;
}

// `dims` under a Reshape's target: 0 keeps the axis at its place, unless `allow_zero` makes it an empty one, and one
// -1 is what the other axes leave.  Nothing when the target does not hold the same number of elements.
inline std::optional<Shape> reshaped(const Shape& dims, Shape target, bool allow_zero) {
  int64_t held = 1, named = 1;
  for (const int64_t dim : dims) held *= dim;
  std::optional<size_t> rest;
  for (size_t d = 0; d < target.size(); ++d) {
    if (target[d] == -1 && !rest) {
      rest = d;
      continue;
    }
    if (target[d] == 0 && !allow_zero) {
      if (d >= dims.size()) return std::nullopt;
      target[d] = dims[d];
    }
    if (target[d] < 0) return std::nullopt;
    named *= target[d];
  }
  if (rest) {
    if (named == 0) return std::nullopt;  // any size would do
    target[*rest] = held / named;
    named *= target[*rest];
  }
  return named == held ? std::optional(std::move(target)) : std::nullopt;
}

// Whether a Transpose's order names each axis once.
inline bool orders_axes(const Shape& order, size_t rank) {
  return order.size() == rank && std::ranges::none_of(order, [](int64_t axis) { return axis < 0; }) &&
         axes_in(order, rank).has_value();
}

}  // namespace grparse::levelzero::graph
