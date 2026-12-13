#include <algorithm>
#include <cstddef>
#include <tuple>

#include "grparse/ruled_table.h"

namespace grparse {
namespace {

// In points. Collinear pieces this far off one line are the same rule, and
// along the line they may be this far apart: a crossing rule interrupts a
// border drawn cell by cell.
constexpr double kSameLine = 1.0;
constexpr double kGap = 3.5;
// Shorter marks are ticks, dots or glyph parts.
constexpr double kMinLength = 5.0;

}  // namespace

std::vector<PrintedRule> join_printed_rules(std::vector<PrintedRule> pieces,
                                            double pixels_per_point) {
  const double unit = pixels_per_point > 0.0 ? pixels_per_point : 1.0;
  for (PrintedRule& piece : pieces) {
    if (piece.end < piece.start) std::swap(piece.start, piece.end);
  }
  std::sort(pieces.begin(), pieces.end(), [](const PrintedRule& a, const PrintedRule& b) {
    return std::tie(a.horizontal, a.at, a.start, a.end) <
           std::tie(b.horizontal, b.at, b.start, b.end);
  });
  std::vector<PrintedRule> joined;
  // One line at a time: the pieces within kSameLine of the line's first, in
  // order along it, each joined to the one before when it starts within
  // kGap of where that one ends.
  for (size_t first = 0; first < pieces.size();) {
    size_t last = first;
    while (last < pieces.size() && pieces[last].horizontal == pieces[first].horizontal &&
           pieces[last].at - pieces[first].at <= kSameLine * unit) {
      ++last;
    }
    std::sort(pieces.begin() + static_cast<std::ptrdiff_t>(first),
              pieces.begin() + static_cast<std::ptrdiff_t>(last),
              [](const PrintedRule& a, const PrintedRule& b) {
                return std::tie(a.start, a.end, a.at) < std::tie(b.start, b.end, b.at);
              });
    const size_t line_start = joined.size();
    for (size_t index = first; index < last; ++index) {
      const PrintedRule& piece = pieces[index];
      if (joined.size() > line_start && piece.start <= joined.back().end + kGap * unit) {
        joined.back().end = std::max(joined.back().end, piece.end);
      } else {
        joined.push_back(piece);
      }
    }
    first = last;
  }
  std::erase_if(joined, [&](const PrintedRule& rule) {
    return rule.end - rule.start < kMinLength * unit;
  });
  return joined;
}

}  // namespace grparse
