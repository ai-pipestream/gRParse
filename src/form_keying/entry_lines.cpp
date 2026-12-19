#include "form_keying/entry_lines.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <vector>

#include "form_keying/geometry.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

bool free_text(const Value& value) { return !value.checkbox && !value.scope.table.has_value(); }

// Whether `lower` is set right under `upper` as the next line of its entry.
bool under(const Value& upper, const Value& lower, double h) {
  return std::fabs(lower.box.t - upper.box.b) <= kEntryGap * h &&
         std::fabs(lower.box.r - upper.box.r) <= kEntryEdge &&
         lower.box.l <= upper.box.l + kEntryEdge;
}

// Whether no lettered text stands in the value or before it on its line.
bool bare(const Value& value, const std::vector<KeyText>& key_texts) {
  return std::ranges::none_of(key_texts, [&](const KeyText& text) {
    if (text.atoms.size() != 1 || !lettered(text.text)) return false;
    if (y_overlap(text.box, value.box) < 0.5 * std::min(text.box.height(), value.box.height())) {
      return false;
    }
    return text.box.l < value.box.r - kEntryEdge;
  });
}

// The selected field candidate that holds `value`; -1 when there is none.
int field_of(const Assignment& a, int value) {
  for (const int index : a.selected) {
    const Candidate& candidate = a.candidates[static_cast<size_t>(index)];
    if (candidate.kind != Kind::kChoiceGroup &&
        std::ranges::find(candidate.members, value) != candidate.members.end()) {
      return index;
    }
  }
  return -1;
}

}  // namespace

void name_entry_lines(Assignment* assignment) {
  Assignment& a = *assignment;
  const int count = static_cast<int>(a.values.size());
  // The line each value continues; -1 for a first line.
  std::vector<int> over(static_cast<size_t>(count), -1);
  for (int lower = 0; lower < count; ++lower) {
    const Value& line = a.values[static_cast<size_t>(lower)];
    if (!free_text(line) || !bare(line, a.key_texts)) continue;
    for (int upper = 0; upper < count; ++upper) {
      const Value& first = a.values[static_cast<size_t>(upper)];
      if (upper != lower && free_text(first) && first.scope == line.scope &&
          under(first, line, a.h)) {
        over[static_cast<size_t>(lower)] = upper;
        break;
      }
    }
  }
  // The lines of each entry, by its first line, in page order.
  std::map<int, std::vector<int>> entries;
  for (int value = 0; value < count; ++value) {
    int first = value;
    for (int steps = 0; over[static_cast<size_t>(first)] >= 0 && steps < count; ++steps) {
      first = over[static_cast<size_t>(first)];
    }
    if (first != value) entries[first].push_back(value);
  }
  for (const auto& [first, lines] : entries) {
    const int named = field_of(a, first);
    if (named < 0 || a.candidates[static_cast<size_t>(named)].kind == Kind::kTableCell) continue;
    const Candidate entry = a.candidates[static_cast<size_t>(named)];
    // Each line a field of its own under the entry's key, as fields that
    // share a key are: a widget keeps its name and its state.
    std::vector<int> dropped;
    std::vector<int> added;
    for (const int line : lines) {
      const int own = field_of(a, line);
      if (own == named) continue;
      if (own >= 0) {
        const Candidate& candidate = a.candidates[static_cast<size_t>(own)];
        if (candidate.members.size() != 1 || candidate.key == entry.key) continue;
        dropped.push_back(own);
      }
      Candidate named_line;
      named_line.members = {line};
      named_line.key = entry.key;
      named_line.kind = Kind::kFieldKey;
      named_line.features = entry.features;
      named_line.side = entry.side;
      added.push_back(static_cast<int>(a.candidates.size()));
      a.candidates.push_back(std::move(named_line));
    }
    if (added.empty()) continue;
    // The lines stand right after the first line.
    std::vector<int> selected;
    for (const int index : a.selected) {
      if (std::ranges::find(dropped, index) != dropped.end()) continue;
      selected.push_back(index);
      if (index == named) selected.insert(selected.end(), added.begin(), added.end());
    }
    a.selected = std::move(selected);
  }
}

}  // namespace grparse::form_keying
