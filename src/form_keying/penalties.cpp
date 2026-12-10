// Pairwise penalties between candidates: key lines that cross, and keys
// that move against their values (docling keying/solver.py, crossing,
// transition_penalty and penalized_pairs).

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

#include "form_keying/geometry.h"
#include "form_keying/program.h"

namespace grparse::form_keying {
namespace {

double turn(const Point& p, const Point& q, const Point& r) {
  return (q[0] - p[0]) * (r[1] - p[1]) - (q[1] - p[1]) * (r[0] - p[0]);
}

bool crossing(const Candidate& a, const Candidate& b, const std::vector<Value>& values,
              const std::vector<KeyText>& key_texts) {
  if (a.kind == Kind::kChoiceGroup || b.kind == Kind::kChoiceGroup) return false;
  for (const int i : a.members) {
    if (std::ranges::find(b.members, i) != b.members.end()) return false;
  }
  for (const int i : a.members) {
    for (const int j : b.members) {
      const auto [p, q] = anchors(key_texts[a.key].box, values[i].box);
      const auto [r, s] = anchors(key_texts[b.key].box, values[j].box);
      if (turn(p, q, r) * turn(p, q, s) < -1e-9 && turn(r, s, p) * turn(r, s, q) < -1e-9) {
        return true;
      }
    }
  }
  return false;
}

// Compares key movement to the fixed adjacent value movement in one lane.
// A two-column reset is not comparable within a lane and has no penalty.
double transition_penalty(const Candidate* a, const Candidate* b,
                          const std::vector<Value>& values,
                          const std::vector<KeyText>& key_texts, double h) {
  if (a->kind == Kind::kChoiceGroup || b->kind == Kind::kChoiceGroup) return 0.0;
  if (a->members.front() > b->members.front()) std::swap(a, b);
  if (a->members.back() + 1 != b->members.front()) return 0.0;
  const Box& va = values[a->members.back()].box;
  const Box& vb = values[b->members.front()].box;
  const Box& la = key_texts[a->key].box;
  const Box& lb = key_texts[b->key].box;
  if (std::fabs(va.t - vb.t) <= h) {
    return (vb.l - va.l) * (lb.l - la.l) < -(h * h) ? 3.0 : 0.0;
  }
  if (std::min(va.r, vb.r) > std::max(va.l, vb.l)) {
    return (vb.t - va.t) * (lb.t - la.t) < -(h * h) ? 3.0 : 0.0;
  }
  return 0.0;
}

}  // namespace

// Gives the same pairs as scoring every pair, without scoring every pair.
// Every anchor segment lies in the box around its candidate's key and
// values, so two candidates can only cross where those boxes meet; a
// transition needs one candidate's first value right after the other's
// last. Choice groups take neither penalty.
std::vector<PenalizedPair> penalized_pairs(const std::vector<int>& active,
                                           const std::vector<const Candidate*>& proposed,
                                           const std::vector<Value>& values,
                                           const std::vector<KeyText>& key_texts, double h) {
  std::vector<int> scored;
  std::map<int, Box> boxes;
  for (size_t column = 0; column < active.size(); ++column) {
    const Candidate& c = *proposed[active[column]];
    if (c.kind == Kind::kChoiceGroup) continue;
    scored.push_back(static_cast<int>(column));
    std::vector<Box> around{key_texts[c.key].box};
    for (const int i : c.members) around.push_back(values[i].box);
    boxes[static_cast<int>(column)] = enclosing(around);
  }
  std::set<std::pair<int, int>> pairs;
  std::vector<int> by_left = scored;
  std::ranges::stable_sort(by_left, [&](int x, int y) { return boxes[x].l < boxes[y].l; });
  for (size_t n = 0; n < by_left.size(); ++n) {
    const Box& x = boxes[by_left[n]];
    for (size_t m = n + 1; m < by_left.size(); ++m) {
      const Box& y = boxes[by_left[m]];
      if (y.l > x.r) break;
      if (y.t <= x.b && x.t <= y.b) pairs.insert(std::minmax(by_left[n], by_left[m]));
    }
  }
  std::map<int, std::vector<int>> by_first;
  for (const int column : scored) {
    by_first[proposed[active[column]]->members.front()].push_back(column);
  }
  for (const int x : scored) {
    const auto next = by_first.find(proposed[active[x]]->members.back() + 1);
    if (next == by_first.end()) continue;
    for (const int y : next->second) {
      if (x != y) pairs.insert(std::minmax(x, y));
    }
  }
  std::vector<PenalizedPair> found;
  for (const auto& [a, b] : pairs) {
    const Candidate* ca = proposed[active[a]];
    const Candidate* cb = proposed[active[b]];
    if (key_texts[ca->key].scope != key_texts[cb->key].scope) continue;
    const double penalty = 3.0 * (crossing(*ca, *cb, values, key_texts) ? 1 : 0) +
                           transition_penalty(ca, cb, values, key_texts, h);
    if (penalty != 0.0) found.push_back({a, b, penalty});
  }
  return found;
}

}  // namespace grparse::form_keying
