#include "form_keying/printed_cells.h"

#include <algorithm>

#include "form_keying/geometry.h"

namespace grparse::form_keying {
namespace {

// How far past a border a box or a rule may reach and still be inside it.
constexpr double kEdge = 2.0;

}  // namespace

PrintedCells::PrintedCells(std::span<const Box> rule_boxes) {
  for (const Rule& rule : separate_rules(rule_boxes)) {
    (rule.horizontal ? across_ : upright_).push_back(rule);
  }
  std::ranges::stable_sort(across_, {}, &Rule::at);
  std::ranges::stable_sort(upright_, {}, &Rule::at);
}

std::optional<PrintedCell> PrintedCells::around(const Box& key_text, const Box& value) const {
  const bool key_first = key_text.t + key_text.b < value.t + value.b;
  const Box& upper = key_first ? key_text : value;
  const Box& lower = key_first ? value : key_text;
  const double upper_middle = (upper.t + upper.b) / 2;
  const double lower_middle = (lower.t + lower.b) / 2;

  // The rules over the value's width, from the upper middle outwards.
  const auto over = [&](const Rule& rule) {
    return span_overlap(rule.start, rule.end, value.l, value.r) >= 0.5 * value.width();
  };
  const auto first_under = std::ranges::upper_bound(across_, upper_middle, {}, &Rule::at);
  const Rule* above = nullptr;
  for (auto rule = first_under; rule != across_.begin() && above == nullptr;) {
    --rule;
    if (over(*rule)) above = &*rule;
  }
  const Rule* below = nullptr;
  std::vector<const Rule*> between;
  for (auto rule = first_under; rule != across_.end() && below == nullptr; ++rule) {
    if (!over(*rule)) continue;
    if (rule->at >= lower_middle) {
      below = &*rule;
    } else {
      between.push_back(&*rule);
    }
  }
  if (above == nullptr || below == nullptr) return std::nullopt;

  // The nearest upright rules that pass both middles.
  const auto passes = [&](const Rule& rule) {
    return rule.start <= upper_middle && rule.end >= lower_middle;
  };
  const Rule* left = nullptr;
  for (auto rule = std::ranges::upper_bound(upright_, value.l + kEdge, {}, &Rule::at);
       rule != upright_.begin() && left == nullptr;) {
    --rule;
    if (passes(*rule)) left = &*rule;
  }
  const Rule* right = nullptr;
  for (auto rule = std::ranges::lower_bound(upright_, value.r - kEdge, {}, &Rule::at);
       rule != upright_.end() && right == nullptr; ++rule) {
    if (rule->at > value.l + kEdge && passes(*rule)) right = &*rule;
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
