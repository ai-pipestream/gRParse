#include "form_keying/symmetry.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

#include "form_keying/candidates.h"
#include "form_keying/geometry.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

enum class Axis { kRow, kColumn };

// The side that faces the next field along the axis, then the previous one.
Side after_side(Axis axis) { return axis == Axis::kRow ? Side::kRight : Side::kDown; }
Side before_side(Axis axis) { return axis == Axis::kRow ? Side::kLeft : Side::kUp; }

// The first text a value sees on one side: its atoms and nearest gap.
struct Reach {
  std::set<int> atoms;
  double gap = 0.0;
};
using Reaches = std::map<std::pair<int, Side>, Reach>;

// What every value sees on each side, from its plausible single keys. Text
// too costly to key a value on its own (a page header, a code) is not a
// key, so it never shapes a run or a structure.
Reaches reaches(const std::vector<const Candidate*>& candidates,
                const std::vector<KeyText>& key_texts, const std::vector<Value>& values,
                double null_cost) {
  Reaches found;
  for (const Candidate* c : candidates) {
    if (!c->side.has_value() || *c->side == Side::kInside || c->members.size() != 1 ||
        c->cost() >= null_cost) {
      continue;
    }
    const KeyText& key_text = key_texts[c->key];
    const double distance = gap(key_text.box, values[c->members.front()].box);
    const auto [entry, inserted] = found.try_emplace({c->members.front(), *c->side});
    entry->second.atoms.insert(key_text.atoms.sorted().begin(), key_text.atoms.sorted().end());
    entry->second.gap = inserted ? distance : std::min(entry->second.gap, distance);
  }
  return found;
}

// The corridor between two aligned boxes, a before b along the axis.
Box between(const Box& a, const Box& b, Axis axis) {
  if (axis == Axis::kRow) return {a.r, std::max(a.t, b.t), b.l, std::min(a.b, b.b)};
  return {std::max(a.l, b.l), a.b, std::min(a.r, b.r), b.t};
}

// Each value's next like field along a row or column, when mutual: the
// nearest sibling after it on the axis with no other field in between,
// counted only when each is the other's nearest.
std::map<int, int> neighbours(const std::vector<Value>& values, Axis axis) {
  const Side side = axis == Axis::kRow ? Side::kLeft : Side::kUp;
  const auto start = [axis](const Value& v) { return axis == Axis::kRow ? v.box.l : v.box.t; };
  const auto end = [axis](const Value& v) { return axis == Axis::kRow ? v.box.r : v.box.b; };
  const int n = static_cast<int>(values.size());
  const auto nearest = [&](int i, bool forward) {
    int j = -1;
    for (int k = 0; k < n; ++k) {
      const Value& v = values[k];
      if (k == i || v.scope != values[i].scope || !siblings(values[i], v, side)) continue;
      if (forward ? !(start(v) >= end(values[i]) - 1e-6) : !(end(v) <= start(values[i]) + 1e-6)) {
        continue;
      }
      // Forward: min over (start, k). Backward: max over (end, -k).
      if (j < 0 || (forward ? start(v) < start(values[j]) : end(v) > end(values[j]))) j = k;
    }
    if (j < 0) return -1;
    const int a = forward ? i : j;
    const int b = forward ? j : i;
    const Box corridor = between(values[a].box, values[b].box, axis);
    for (int k = 0; k < n; ++k) {
      if (k != a && k != b && intersection_area(values[k].box, corridor) > 0) return -1;
    }
    return j;
  };
  std::map<int, int> pairs;
  for (int i = 0; i < n; ++i) {
    if (!values[i].scope.eligible()) continue;
    const int j = nearest(i, true);
    if (j >= 0 && nearest(j, false) == i) pairs[i] = j;
  }
  return pairs;
}

// Lettered text atoms whose centre lies in the corridor between a and b.
std::set<int> texts_between(const Value& a, const Value& b, Axis axis,
                            const std::vector<KeyText>& key_texts) {
  const Box corridor = between(a.box, b.box, axis);
  std::set<int> found;
  for (const KeyText& key_text : key_texts) {
    if (key_text.atoms.size() != 1 || !lettered(key_text.text)) continue;
    const double x = (key_text.box.l + key_text.box.r) / 2;
    const double y = (key_text.box.t + key_text.box.b) / 2;
    if (corridor.l <= x && x <= corridor.r && corridor.t <= y && y <= corridor.b) {
      found.insert(key_text.atoms.sorted().front());
    }
  }
  return found;
}

bool subset(const std::set<int>& inner, const std::set<int>& outer) {
  return std::ranges::includes(outer, inner);
}

// The key side of a run with text at both ends, when two signs agree: the
// inner texts all sitting nearer the field before them (keys after) or
// after them (keys before), and the layout convention of the fields. Along
// a row, options read the key after them and text boxes the one before;
// down a column, text boxes read the key above and options have no
// convention. An inner text within half a text line of both its fields
// says nothing about which one it keys.
std::optional<Side> leftover(const std::vector<int>& run, const Reaches& reach, Axis axis,
                             const std::vector<Value>& values, double h) {
  const Side after = after_side(axis);
  const Side before = before_side(axis);
  bool all_after = true;
  bool all_before = true;
  for (size_t k = 0; k + 1 < run.size(); ++k) {
    const double forward = reach.at({run[k], after}).gap;
    const double backward = reach.at({run[k + 1], before}).gap;
    if (forward <= 0.5 * h && backward <= 0.5 * h) return std::nullopt;
    all_after = all_after && forward < backward;
    all_before = all_before && forward > backward;
  }
  Side lean;
  if (all_after) {
    lean = after;
  } else if (all_before) {
    lean = before;
  } else {
    return std::nullopt;
  }
  const bool checkbox = values[run.front()].checkbox;
  std::optional<Side> convention;
  if (axis == Axis::kRow) {
    convention = checkbox ? after : before;
  } else if (!checkbox) {
    convention = before;
  }
  return convention == lean ? std::optional<Side>(lean) : std::nullopt;
}

}  // namespace

std::map<int, Side> sequences(const std::vector<Value>& values,
                              const std::vector<KeyText>& key_texts,
                              const std::vector<const Candidate*>& candidates, double null_cost,
                              double h) {
  const Reaches reach = reaches(candidates, key_texts, values, null_cost);
  std::map<int, double> best;
  std::map<std::pair<int, Side>, double> best_on;
  for (const Candidate* c : candidates) {
    const double cost = c->cost();
    if (!c->side.has_value() || c->members.size() != 1 || !(cost < null_cost)) continue;
    const int i = c->members.front();
    const auto [any, first] = best.try_emplace(i, cost);
    if (!first) any->second = std::min(any->second, cost);
    const auto [on, first_on] = best_on.try_emplace({i, *c->side}, cost);
    if (!first_on) on->second = std::min(on->second, cost);
  }
  std::map<int, Side> decided;
  std::set<int> conflicts;
  for (const Axis axis : {Axis::kRow, Axis::kColumn}) {
    const Side after = after_side(axis);
    const Side before = before_side(axis);
    std::map<int, int> links;
    std::set<int> linked_to;
    for (const auto& [i, j] : neighbours(values, axis)) {
      const auto forward = reach.find({i, after});
      const auto backward = reach.find({j, before});
      if (forward == reach.end() || backward == reach.end()) continue;
      std::set<int> shared;
      std::ranges::set_intersection(forward->second.atoms, backward->second.atoms,
                                    std::inserter(shared, shared.end()));
      if (!shared.empty() &&
          subset(texts_between(values[i], values[j], axis, key_texts), shared)) {
        links[i] = j;
        linked_to.insert(j);
      }
    }
    for (const auto& [first, unused] : links) {
      if (linked_to.contains(first)) continue;
      std::vector<int> run{first};
      for (auto next = links.find(first); next != links.end() && run.size() <= values.size();
           next = links.find(run.back())) {
        run.push_back(next->second);
      }
      // A key line only when every field's best key lies along it.
      const auto off_line = [&](int i) {
        double along = std::numeric_limits<double>::infinity();
        for (const Side side : {after, before}) {
          const auto found = best_on.find({i, side});
          if (found != best_on.end()) along = std::min(along, found->second);
        }
        return along > best.at(i);
      };
      if (std::ranges::any_of(run, off_line)) continue;
      const bool lead = reach.contains({run.front(), before});
      const bool trail = reach.contains({run.back(), after});
      std::optional<Side> side;
      if (lead && !trail) {
        side = before;
      } else if (trail && !lead) {
        side = after;
      } else if (lead && trail) {
        side = leftover(run, reach, axis, values, h);
      }
      if (!side.has_value()) continue;
      for (const int i : run) {
        const auto [entry, inserted] = decided.try_emplace(i, *side);
        if (!inserted && entry->second != *side) conflicts.insert(i);
        entry->second = *side;
      }
    }
  }
  for (const int i : conflicts) decided.erase(i);
  return decided;
}

void mark_sequences(const std::vector<Candidate*>& candidates, const std::map<int, Side>& sides) {
  for (Candidate* c : candidates) {
    if (c->kind == Kind::kChoiceGroup) continue;
    int off = 0;
    for (const int i : c->members) {
      const auto found = sides.find(i);
      if (found != sides.end() && !(c->members.size() == 1 && c->side == found->second)) ++off;
    }
    if (off > 0) c->features.set("sequence", kSequenceCost * off);
  }
}

std::vector<std::vector<int>> union_groups(const std::vector<int>& elements,
                                           const std::vector<std::pair<int, int>>& unions) {
  std::map<int, int> parent;
  for (const int element : elements) parent[element] = element;
  const auto find = [&parent](int x) {
    while (parent[x] != x) x = parent[x] = parent[parent[x]];
    return x;
  };
  for (const auto& [x, y] : unions) {
    const int a = find(x);
    const int b = find(y);
    if (a != b) parent[b] = a;
  }
  std::vector<std::vector<int>> groups;
  std::map<int, size_t> position;
  for (const int element : elements) {
    const auto [found, inserted] = position.try_emplace(find(element), groups.size());
    if (inserted) groups.emplace_back();
    groups[found->second].push_back(element);
  }
  return groups;
}

std::vector<std::vector<int>> structures(const std::vector<Value>& values,
                                         const std::vector<KeyText>& key_texts,
                                         const std::vector<const Candidate*>& candidates,
                                         double null_cost) {
  const Reaches reach = reaches(candidates, key_texts, values, null_cost);
  std::vector<int> elements(values.size());
  for (size_t i = 0; i < values.size(); ++i) elements[i] = static_cast<int>(i);
  std::vector<std::pair<int, int>> unions;
  for (const Axis axis : {Axis::kRow, Axis::kColumn}) {
    for (const auto& [i, j] : neighbours(values, axis)) {
      // Two neighbouring like fields belong together when the only text
      // between them is what they themselves see (their own keys).
      std::set<int> own;
      if (const auto found = reach.find({i, after_side(axis)}); found != reach.end()) {
        own.insert(found->second.atoms.begin(), found->second.atoms.end());
      }
      if (const auto found = reach.find({j, before_side(axis)}); found != reach.end()) {
        own.insert(found->second.atoms.begin(), found->second.atoms.end());
      }
      if (subset(texts_between(values[i], values[j], axis, key_texts), own)) {
        unions.emplace_back(i, j);
      }
    }
  }
  std::vector<std::vector<int>> groups;
  for (std::vector<int>& group : union_groups(elements, unions)) {
    if (group.size() >= 3 && values[group.front()].scope.eligible()) {
      groups.push_back(std::move(group));
    }
  }
  return groups;
}

}  // namespace grparse::form_keying
