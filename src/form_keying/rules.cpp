#include "form_keying/rules.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <tuple>

namespace grparse::form_keying {
namespace {

// Shorter marks are ticks, dots or glyph parts, not cell borders.
constexpr double kMinLength = 5.0;
// Collinear pieces this far off the same line are one rule: many forms draw
// a border cell by cell. Along the line they may be apart by up to kThin,
// where a crossing rule interrupts them.
constexpr double kMerge = 1.0;
// A rule this close to a value's edge is its own printed box, unless it runs
// past the value: then it is the border of the row or column the value is in.
constexpr double kOutline = 2.0;

struct Nearest {
  bool found = false;
  double distance = 0.0;
  double at = 0.0;

  void offer(double offered_distance, double offered_at) {
    if (!found || offered_distance < distance) {
      found = true;
      distance = offered_distance;
      at = offered_at;
    }
  }
};

// Values by position, each node holding the largest below it: the
// rightmost position in a range whose value passes a test that larger
// values pass too, in steps of the tree's height.
class RightmostReach {
 public:
  explicit RightmostReach(size_t count) {
    while (size_ < count) size_ *= 2;
    largest_.assign(2 * size_, -INFINITY);
  }

  void set(size_t position, double value) {
    size_t node = position + size_;
    largest_[node] = value;
    for (node /= 2; node > 0; node /= 2) {
      largest_[node] = std::max(largest_[2 * node], largest_[2 * node + 1]);
    }
  }

  template <typename Passes>
  std::optional<size_t> rightmost(size_t first, size_t end, Passes passes) const {
    return find(1, 0, size_, first, end, passes);
  }

 private:
  template <typename Passes>
  std::optional<size_t> find(size_t node, size_t low, size_t high, size_t first, size_t end,
                             Passes& passes) const {
    if (high <= first || end <= low || !passes(largest_[node])) return std::nullopt;
    if (high - low == 1) return low;
    const size_t middle = (low + high) / 2;
    if (const auto right = find(2 * node + 1, middle, high, first, end, passes)) return right;
    return find(2 * node, low, middle, first, end, passes);
  }

  size_t size_ = 1;
  std::vector<double> largest_;
};

}  // namespace

std::vector<Rule> rules_of(std::span<const Box> boxes) {
  std::vector<std::tuple<bool, double, double, double>> pieces;
  for (const Box& box : boxes) {
    if (box.height() <= kThin && box.width() >= kMinLength) {
      const double at = (box.t + box.b) / 2;
      if (!std::isnan(at)) pieces.emplace_back(true, at, box.l, box.r);
    } else if (box.width() <= kThin && box.height() >= kMinLength) {
      const double at = (box.l + box.r) / 2;
      if (!std::isnan(at)) pieces.emplace_back(false, at, box.t, box.b);
    }
  }
  std::sort(pieces.begin(), pieces.end());
  std::vector<Rule> merged;
  merged.reserve(pieces.size());
  // The largest end among the rules of each node, for finding the latest
  // rule a piece reaches without a scan of every rule on its line.
  RightmostReach ends(pieces.size());
  for (const auto& [horizontal, at, start, end] : pieces) {
    // In the order of their lines, so none before the first that is farther
    // off than kMerge is this piece's; of those, the latest it reaches.
    const auto first = std::ranges::partition_point(merged, [&](const Rule& rule) {
      return rule.horizontal != horizontal || at - rule.at > kMerge;
    });
    const std::optional<size_t> last =
        ends.rightmost(static_cast<size_t>(first - merged.begin()), merged.size(),
                       [&](double reach) { return start <= reach + kThin; });
    if (!last.has_value()) {
      merged.push_back({horizontal, at, start, end});
      ends.set(merged.size() - 1, end);
    } else {
      Rule& rule = merged[*last];
      rule.start = std::min(rule.start, start);
      rule.end = std::max(rule.end, end);
      ends.set(*last, rule.end);
    }
  }
  return merged;
}

std::vector<Rule> separate_rules(std::span<const Box> boxes) {
  std::vector<Rule> pieces;
  for (const Box& box : boxes) {
    if (box.height() <= kThin && box.width() >= kMinLength) {
      const double at = (box.t + box.b) / 2;
      if (!std::isnan(at)) pieces.push_back({true, at, box.l, box.r});
    } else if (box.width() <= kThin && box.height() >= kMinLength) {
      const double at = (box.l + box.r) / 2;
      if (!std::isnan(at)) pieces.push_back({false, at, box.t, box.b});
    }
  }
  std::ranges::sort(pieces, [](const Rule& a, const Rule& b) {
    return std::tie(a.horizontal, a.at, a.start, a.end) <
           std::tie(b.horizontal, b.at, b.start, b.end);
  });
  std::vector<Rule> rules;
  for (size_t first = 0; first < pieces.size();) {
    // The pieces of one line, in the order they start.
    size_t last = first;
    while (last < pieces.size() && pieces[last].horizontal == pieces[first].horizontal &&
           pieces[last].at - pieces[first].at <= kSameLine) {
      ++last;
    }
    std::sort(pieces.begin() + static_cast<std::ptrdiff_t>(first),
              pieces.begin() + static_cast<std::ptrdiff_t>(last),
              [](const Rule& a, const Rule& b) { return a.start < b.start; });
    for (size_t at = first; at < last; ++at) {
      if (at > first && pieces[at].start <= rules.back().end + kThin) {
        rules.back().end = std::max(rules.back().end, pieces[at].end);
      } else {
        rules.push_back(pieces[at]);
      }
    }
    first = last;
  }
  return rules;
}

std::optional<Box> printed_cell(const Box& box, std::span<const Rule> rules, const Box& frame) {
  const double middle_x = (box.l + box.r) / 2;
  const double middle_y = (box.t + box.b) / 2;
  Nearest up;
  Nearest down;
  Nearest left;
  Nearest right;
  // A rule along the value's own edge is its printed outline and bounds
  // nothing, unless it runs past the value.
  const auto offer = [](const Rule& rule, bool longer, double edge, int beyond, Nearest* side) {
    const bool near = std::fabs(rule.at - edge) <= kOutline;
    if ((near && longer) || (!near && (rule.at - edge) * beyond > 0)) {
      side->offer(std::fabs(rule.at - edge), rule.at);
    }
  };
  for (const Rule& rule : rules) {
    if (rule.horizontal) {
      if (!(rule.start <= middle_x && middle_x <= rule.end && frame.t - kOutline <= rule.at &&
            rule.at <= frame.b + kOutline)) {
        continue;
      }
      const bool longer = rule.start < box.l - kOutline || rule.end > box.r + kOutline;
      offer(rule, longer, box.t, -1, &up);
      offer(rule, longer, box.b, 1, &down);
    } else {
      if (!(rule.start <= middle_y && middle_y <= rule.end && frame.l - kOutline <= rule.at &&
            rule.at <= frame.r + kOutline)) {
        continue;
      }
      const bool longer = rule.start < box.t - kOutline || rule.end > box.b + kOutline;
      offer(rule, longer, box.l, -1, &left);
      offer(rule, longer, box.r, 1, &right);
    }
  }
  if (!up.found || !down.found || !left.found || !right.found) return std::nullopt;
  return Box{left.at, up.at, right.at, down.at};
}

}  // namespace grparse::form_keying
