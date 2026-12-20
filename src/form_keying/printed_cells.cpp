#include "form_keying/printed_cells.h"

#include <algorithm>
#include <cmath>

#include "form_keying/geometry.h"

namespace grparse::form_keying {
namespace {

// How far past a border a box or a rule may reach and still be inside it.
constexpr double kEdge = 2.0;
// Lanes at most, and entries per rule on the average at most: a long rule
// is in every lane it crosses, so many long rules make the lanes wider.
constexpr size_t kMaxLanes = 256;
constexpr size_t kEntriesPerRule = 8;

// The first position in `lane` (indices, ascending) at or past `index`.
size_t from(std::span<const int> lane, size_t index) {
  return static_cast<size_t>(std::ranges::lower_bound(lane, static_cast<int>(index)) -
                             lane.begin());
}

}  // namespace

PrintedCells::Lanes::Lanes(std::span<const Rule> rules) {
  all_.resize(rules.size());
  for (size_t i = 0; i < rules.size(); ++i) all_[i] = static_cast<int>(i);
  const auto holds_finite = [](const Rule& rule) {
    return !std::isnan(rule.start) && !std::isnan(rule.end) && rule.start <= rule.end &&
           rule.start < INFINITY && rule.end > -INFINITY;
  };
  bool any_rule = false;
  bool any_finite = false;
  double last = 0.0;
  for (const Rule& rule : rules) {
    if (!holds_finite(rule)) continue;
    any_rule = true;
    for (const double bound : {rule.start, rule.end}) {
      if (!std::isfinite(bound)) continue;
      first_ = any_finite ? std::min(first_, bound) : bound;
      last = any_finite ? std::max(last, bound) : bound;
      any_finite = true;
    }
  }
  if (!any_rule) return;
  last_ = last;
  size_t count = std::isfinite(last_ - first_)
                     ? std::clamp<size_t>(
                           static_cast<size_t>(std::sqrt(static_cast<double>(rules.size()))), 1,
                           kMaxLanes)
                     : size_t{1};
  for (;; count /= 2) {
    width_ = std::max((last_ - first_) / static_cast<double>(count), 1e-9);
    size_t entries = 0;
    for (const Rule& rule : rules) {
      if (!holds_finite(rule)) continue;
      entries += lane_of(rule.end, count) - lane_of(rule.start, count) + 1;
    }
    if (count == 1 || entries <= kEntriesPerRule * rules.size()) break;
  }
  lanes_.resize(count);
  for (size_t i = 0; i < rules.size(); ++i) {
    const Rule& rule = rules[i];
    // A rule with no span holds no point; no lane needs it.
    if (!holds_finite(rule)) continue;
    for (size_t lane = lane_of(rule.start, count); lane <= lane_of(rule.end, count); ++lane) {
      lanes_[lane].push_back(static_cast<int>(i));
    }
    if (rule.start < first_) before_.push_back(static_cast<int>(i));
    if (rule.end > last_) after_.push_back(static_cast<int>(i));
  }
}

size_t PrintedCells::Lanes::lane_of(double point, size_t count) const {
  if (count <= 1) return 0;
  const double at = (point - first_) / width_;
  if (!(at > 0.0)) return 0;
  if (at >= static_cast<double>(count - 1)) return count - 1;
  return static_cast<size_t>(at);
}

std::span<const int> PrintedCells::Lanes::at(double point) const {
  if (!std::isfinite(point)) return all_;
  if (lanes_.empty()) return {};
  // Rules with a bound past all finite endpoints can still hold points there.
  if (point < first_) return before_;
  if (point > last_) return after_;
  return lanes_[lane_of(point, lanes_.size())];
}

PrintedCells::PrintedCells(std::span<const Box> rule_boxes) {
  for (const Rule& rule : separate_rules(rule_boxes)) {
    (rule.horizontal ? across_ : upright_).push_back(rule);
  }
  std::ranges::stable_sort(across_, {}, &Rule::at);
  std::ranges::stable_sort(upright_, {}, &Rule::at);
  across_lanes_ = Lanes(across_);
  upright_lanes_ = Lanes(upright_);
}

namespace {

// The middle of the upper of the two boxes, the lower, and of the value
// across (NAN for a value with no width: any rule runs over half of it).
struct Middles {
  double upper = 0.0;
  double lower = 0.0;
  double across = 0.0;
};

Middles middles(const Box& key_text, const Box& value) {
  const bool key_first = key_text.t + key_text.b < value.t + value.b;
  const Box& upper = key_first ? key_text : value;
  const Box& lower = key_first ? value : key_text;
  return {(upper.t + upper.b) / 2, (lower.t + lower.b) / 2,
          value.width() > 0 ? (value.l + value.r) / 2 : NAN};
}

}  // namespace

size_t PrintedCells::reach(const Box& key_text, const Box& value) const {
  const Middles middle = middles(key_text, value);
  return across_lanes_.at(middle.across).size() + upright_lanes_.at(middle.upper).size();
}

std::optional<PrintedCell> PrintedCells::around(const Box& key_text, const Box& value) const {
  const Middles middle = middles(key_text, value);
  const double upper_middle = middle.upper;
  const double lower_middle = middle.lower;

  // The rules over the value's width, from the upper middle outwards.
  const auto over = [&](const Rule& rule) {
    return span_overlap(rule.start, rule.end, value.l, value.r) >= 0.5 * value.width();
  };
  // Only the rules that may hold the value's middle can run over half its
  // width (any piece of [l, r] half as long holds the middle).
  const std::span<const int> across = across_lanes_.at(middle.across);
  const auto under = std::ranges::upper_bound(across_, upper_middle, {}, &Rule::at);
  const size_t first_under = from(across, static_cast<size_t>(under - across_.begin()));
  const Rule* above = nullptr;
  for (size_t at = first_under; at > 0 && above == nullptr;) {
    const Rule& rule = across_[static_cast<size_t>(across[--at])];
    if (over(rule)) above = &rule;
  }
  const Rule* below = nullptr;
  std::vector<const Rule*> between;
  for (size_t at = first_under; at < across.size() && below == nullptr; ++at) {
    const Rule& rule = across_[static_cast<size_t>(across[at])];
    if (!over(rule)) continue;
    if (rule.at >= lower_middle) {
      below = &rule;
    } else {
      between.push_back(&rule);
    }
  }
  if (above == nullptr || below == nullptr) return std::nullopt;

  // The nearest upright rules that pass both middles.
  const auto passes = [&](const Rule& rule) {
    return rule.start <= upper_middle && rule.end >= lower_middle;
  };
  // A rule that passes both middles holds the upper one.
  const std::span<const int> upright = upright_lanes_.at(upper_middle);
  const auto position = [&](auto bound) {
    return from(upright, static_cast<size_t>(bound - upright_.begin()));
  };
  const Rule* left = nullptr;
  for (size_t at = position(std::ranges::upper_bound(upright_, value.l + kEdge, {}, &Rule::at));
       at > 0 && left == nullptr;) {
    const Rule& rule = upright_[static_cast<size_t>(upright[--at])];
    if (passes(rule)) left = &rule;
  }
  const Rule* right = nullptr;
  for (size_t at = position(std::ranges::lower_bound(upright_, value.r - kEdge, {}, &Rule::at));
       at < upright.size() && right == nullptr; ++at) {
    const Rule& rule = upright_[static_cast<size_t>(upright[at])];
    if (rule.at > value.l + kEdge && passes(rule)) right = &rule;
  }

  const Box cell{left != nullptr ? left->at : std::max(above->start, below->start), above->at,
                 right != nullptr ? right->at : std::min(above->end, below->end), below->at};
  if (x_overlap(key_text, cell) < 0.5 * key_text.width()) return std::nullopt;
  const bool closed = left != nullptr && right != nullptr;
  if (!between.empty()) {
    // One division of a closed cell, from side to side of it: pieces of
    // one line, none past the cell and one across all of it.
    const double first = between.front()->at;
    const bool one = std::ranges::all_of(
        between, [&](const Rule* rule) { return rule->at - first <= kThin; });
    const bool inside = std::ranges::all_of(between, [&](const Rule* rule) {
      return rule->start >= cell.l - kEdge && rule->end <= cell.r + kEdge;
    });
    const bool across = std::ranges::any_of(between, [&](const Rule* rule) {
      return rule->start <= cell.l + kEdge && rule->end >= cell.r - kEdge;
    });
    if (!closed || !one || !inside || !across) return std::nullopt;
  }
  return PrintedCell{cell, closed, !between.empty()};
}

bool same_cell(const PrintedCell& a, const PrintedCell& b) {
  const auto near = [](double x, double y) { return x - y <= kSameLine && y - x <= kSameLine; };
  return a.closed == b.closed && a.divided == b.divided && near(a.box.l, b.box.l) &&
         near(a.box.t, b.box.t) && near(a.box.r, b.box.r) && near(a.box.b, b.box.b);
}

bool one_line_of_fields(const Box& cell, const Box& value, std::span<const Value> values) {
  return std::ranges::all_of(values, [&](const Value& other) {
    const double x = (other.box.l + other.box.r) / 2;
    const double y = (other.box.t + other.box.b) / 2;
    if (x < cell.l || x > cell.r || y < cell.t || y > cell.b) return true;
    return y_overlap(other.box, value) >= 0.5 * std::min(other.box.height(), value.height());
  });
}

}  // namespace grparse::form_keying
