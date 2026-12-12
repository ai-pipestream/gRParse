#include "form_keying/grid_lines.h"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include "form_keying/candidates.h"
#include "form_keying/geometry.h"
#include "form_keying/program.h"
#include "form_keying/tables.h"

namespace grparse::form_keying {
namespace {

bool upright(Side side) { return side == Side::kUp || side == Side::kDown; }

// A candidate that keys fields outside a detected table.
bool keys_fields(const Candidate& candidate) {
  return candidate.kind != Kind::kChoiceGroup && candidate.kind != Kind::kTableCell;
}

// The side the key faces the candidate's fields from: its own for a single
// key, the side of the first field it faces for a key over several.
std::optional<Side> facing(const Assignment& a, const Candidate& candidate) {
  if (candidate.side.has_value()) return candidate.side;
  if (candidate.members.size() < 2) return std::nullopt;
  const Box& key = a.key_texts[static_cast<size_t>(candidate.key)].box;
  for (const int member : candidate.members) {
    if (const auto side = side_of(key, a.values[static_cast<size_t>(member)].box)) {
      return side->first;
    }
  }
  return std::nullopt;
}

// Whether the other selected fields of the head's line carry the head as
// their hint and none of them as its key.
bool heads_the_line(const Assignment& a, const Candidate& field, Side faces) {
  const Side along = upright(faces) ? Side::kUp : Side::kLeft;
  bool carried = false;
  for (const int index : a.selected) {
    const Candidate& other = a.candidates[static_cast<size_t>(index)];
    if (&other == &field || !keys_fields(other)) continue;
    const bool on_line = std::ranges::any_of(other.members, [&](int theirs) {
      return std::ranges::any_of(field.members, [&](int own) {
        return siblings(a.values[static_cast<size_t>(theirs)], a.values[static_cast<size_t>(own)],
                        along);
      });
    });
    if (!on_line) continue;
    if (other.key == field.key) return false;
    carried = carried || (other.hint == field.key && other.side.has_value() &&
                          upright(*other.side) != upright(faces));
  }
  return carried;
}

// The fields of `field`, each under the label of its own line across the
// head's, with the head as hint. Empty when one of them has no such label.
std::vector<Candidate> named_by_lines(const Assignment& a, const Candidate& field, Side faces) {
  std::vector<const Candidate*> proposed;
  for (const Candidate& candidate : a.candidates) proposed.push_back(&candidate);
  const Side first = upright(faces) ? Side::kLeft : Side::kUp;
  const Side second = upright(faces) ? Side::kRight : Side::kDown;
  // A single field's hint is its line's label; the fields of one key over
  // several share the label of the first of them that has one.
  std::optional<int> label = field.hint;
  std::vector<Candidate> fields;
  for (const int member : field.members) {
    const std::vector<int> alone{member};
    if (!label.has_value()) {
      const Candidate* head =
          line_head(alone, field.key, first, second, proposed, a.values, kNullCost);
      if (head == nullptr) return {};
      label = head->key;
    }
    const auto own = std::ranges::find_if(a.candidates, [&](const Candidate& candidate) {
      return candidate.members == alone && candidate.key == *label &&
             (candidate.side == first || candidate.side == second);
    });
    if (own == a.candidates.end() && field.members.size() > 1) return {};
    Candidate named = own == a.candidates.end() ? field : *own;
    named.key = *label;
    named.hint = field.key;
    fields.push_back(std::move(named));
  }
  return fields;
}

}  // namespace

void name_grid_lines(Assignment* assignment) {
  Assignment& a = *assignment;
  // (position in `selected`, the fields that replace the candidate there)
  std::vector<std::pair<size_t, std::vector<Candidate>>> renamed;
  for (size_t at = 0; at < a.selected.size(); ++at) {
    const Candidate& field = a.candidates[static_cast<size_t>(a.selected[at])];
    if (!keys_fields(field) || (field.members.size() == 1 && !field.hint.has_value())) continue;
    const std::optional<Side> faces = facing(a, field);
    if (!faces.has_value() || *faces == Side::kInside || !heads_the_line(a, field, *faces)) {
      continue;
    }
    std::vector<Candidate> fields = named_by_lines(a, field, *faces);
    if (!fields.empty()) renamed.emplace_back(at, std::move(fields));
  }
  // From the last position to the first, so the positions before it hold.
  for (auto entry = renamed.rbegin(); entry != renamed.rend(); ++entry) {
    std::vector<int> added;
    for (Candidate& candidate : entry->second) {
      added.push_back(static_cast<int>(a.candidates.size()));
      a.candidates.push_back(std::move(candidate));
    }
    const auto where = a.selected.begin() + static_cast<std::ptrdiff_t>(entry->first);
    a.selected.insert(a.selected.erase(where), added.begin(), added.end());
  }
}

}  // namespace grparse::form_keying
