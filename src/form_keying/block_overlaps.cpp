#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <set>

#include "form_keying/block_parts.h"
#include "form_keying/geometry.h"

namespace grparse::form_keying::blocks {
namespace {

// Blocks lie on each other above this share of their union or of one.
constexpr double kSameBlock = 0.8;
// A list item and a paragraph this close in area are the list item.
constexpr double kSimilarArea = 0.2;

// What decides between the blocks of one group: a block gives way to a
// surer one (by more than `surer`) unless it is larger than `larger` times
// the other.
struct Measures {
  double larger;
  double surer;
};

Measures measures_of(Family family) {
  switch (family) {
    case Family::kText: return {1.3, 0.05};
    case Family::kPicture: return {2.0, 0.3};
    case Family::kWrapper: return {2.0, 0.2};
  }
  return {1.3, 0.05};
}

bool positive(const Box& box) { return box.l < box.r && box.t < box.b; }

// Edges included: boxes that only touch meet.
bool meet(const Box& a, const Box& b) {
  return a.l <= b.r && b.l <= a.r && a.t <= b.b && b.t <= a.b;
}

bool lie_on_each_other(const Box& a, const Box& b) {
  if (!positive(a) || !positive(b)) return false;
  const double shared = intersection_area(a, b);
  const double united = std::fabs(a.l - a.r) * std::fabs(a.t - a.b) +
                        std::fabs(b.l - b.r) * std::fabs(b.t - b.b) - shared;
  return shared / (united + 1e-6) > kSameBlock || intersection_over_self(a, b) > kSameBlock ||
         intersection_over_self(b, a) > kSameBlock;
}

// Whether `candidate` holds against `other`.
bool holds_against(const Block& candidate, const Block& other, const Measures& measures) {
  if (candidate.label == Label::kListItem && other.label == Label::kText &&
      std::fabs(1 - candidate.box.area() / other.box.area()) < kSimilarArea) {
    return true;
  }
  if (candidate.label == Label::kCode &&
      intersection_over_self(other.box, candidate.box) > kSameBlock) {
    return true;
  }
  const double area_ratio = candidate.box.area() / other.box.area();
  const double surer = other.confidence - candidate.confidence;
  return !(area_ratio <= measures.larger && surer > measures.surer);
}

// The block of the group that stays (a position in `blocks`).
int best_of(const std::vector<int>& group, const std::vector<Block>& blocks,
            const Measures& measures) {
  int best = -1;
  for (const int candidate : group) {
    const Block& block = blocks[static_cast<size_t>(candidate)];
    const bool holds = std::ranges::all_of(group, [&](int other) {
      return other == candidate ||
             holds_against(block, blocks[static_cast<size_t>(other)], measures);
    });
    if (!holds) continue;
    if (best < 0) {
      best = candidate;
      continue;
    }
    const Block& current = blocks[static_cast<size_t>(best)];
    if (block.box.area() > current.box.area() &&
        current.confidence - block.confidence <= measures.surer) {
      best = candidate;
    }
  }
  return best < 0 ? group.front() : best;
}

}  // namespace

void settle_cells(std::span<const TextCell> cells, std::vector<int>* held) {
  std::set<int> seen;
  std::vector<int> unique;
  for (const int cell : *held) {
    if (seen.insert(cells[static_cast<size_t>(cell)].index).second) unique.push_back(cell);
  }
  std::ranges::stable_sort(unique, {},
                           [&](int cell) { return cells[static_cast<size_t>(cell)].index; });
  *held = std::move(unique);
}

std::vector<int> merge_overlapping(std::span<const TextCell> cells, const std::vector<int>& live,
                                   Family family, std::vector<Block>* blocks) {
  const Measures measures = measures_of(family);
  // Groups of blocks joined pairwise, each named by one of its members.
  std::vector<size_t> group_of(live.size());
  std::iota(group_of.begin(), group_of.end(), size_t{0});
  const auto find = [&group_of](size_t at) {
    while (group_of[at] != at) at = group_of[at] = group_of[group_of[at]];
    return at;
  };
  for (size_t a = 0; a < live.size(); ++a) {
    const Block& block = (*blocks)[static_cast<size_t>(live[a])];
    for (size_t b = 0; b < live.size(); ++b) {
      if (a == b) continue;
      const Block& other = (*blocks)[static_cast<size_t>(live[b])];
      if (other.detected.has_value() && meet(*other.detected, block.box) &&
          lie_on_each_other(block.box, other.box)) {
        group_of[find(a)] = find(b);
      }
    }
  }
  std::map<size_t, std::vector<int>> groups;
  std::vector<size_t> order;
  for (size_t at = 0; at < live.size(); ++at) {
    const size_t name = find(at);
    if (!groups.contains(name)) order.push_back(name);
    groups[name].push_back(live[at]);
  }
  std::vector<int> left;
  for (const size_t name : order) {
    const std::vector<int>& group = groups[name];
    if (group.size() == 1) {
      left.push_back(group.front());
      continue;
    }
    const int best = best_of(group, *blocks, measures);
    std::vector<int>& held = (*blocks)[static_cast<size_t>(best)].cells;
    for (const int member : group) {
      if (member == best) continue;
      const std::vector<int>& more = (*blocks)[static_cast<size_t>(member)].cells;
      held.insert(held.end(), more.begin(), more.end());
    }
    settle_cells(cells, &held);
    left.push_back(best);
  }
  return left;
}

}  // namespace grparse::form_keying::blocks
