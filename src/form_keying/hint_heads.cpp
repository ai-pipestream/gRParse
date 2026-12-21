#include "form_keying/hint_heads.h"

#include <algorithm>
#include <optional>
#include <vector>

#include "form_keying/candidates.h"
#include "form_keying/geometry.h"

namespace grparse::form_keying {
namespace {

// The blank with the blanks set side by side with it on its line, each no
// farther from the next than they are tall: the parts of one entry, the
// cells of one row.
Box with_parts(const Value& value, const std::vector<Value>& values) {
  Box whole = value.box;
  if (value.checkbox) return whole;
  for (bool grown = true; grown;) {
    grown = false;
    for (const Value& other : values) {
      const Box& box = other.box;
      if (other.checkbox || (box.l >= whole.l && box.r <= whole.r)) continue;
      if (y_overlap(box, value.box) < 0.8 * std::max(box.height(), value.box.height())) continue;
      const double apart = std::max(box.l - whole.r, whole.l - box.r);
      if (apart > std::min(box.height(), value.box.height())) continue;
      whole.l = std::min(whole.l, box.l);
      whole.r = std::max(whole.r, box.r);
      grown = true;
    }
  }
  return whole;
}

// The side a head at `text` stands on for a field at `box`: over it or
// left of it. nullopt when it stands under or after the field, or apart.
std::optional<Side> stands(const Box& text, const Box& box, double h) {
  if (text.b <= box.t + 0.5 * h && x_overlap(text, box) > 0) return Side::kUp;
  if (text.r <= box.l + 0.5 * h && y_overlap(text, box) > 0) return Side::kLeft;
  return std::nullopt;
}

class Heads {
 public:
  explicit Heads(const Assignment& a) : a_(a) {
    for (const int index : a.selected) {
      selected_.push_back(&a.candidates[static_cast<size_t>(index)]);
    }
  }

  // Whether key text `head` is the head of the row or column of `field`'s
  // one value.
  bool heads(int head, const Candidate& field) const {
    const KeyText& text = a_.key_texts[static_cast<size_t>(head)];
    const Value& value = a_.values[static_cast<size_t>(field.members.front())];
    const Box whole = with_parts(value, a_.values);
    const std::optional<Side> side = stands(text.box, whole, a_.h);
    if (!side.has_value()) return false;
    if (!value.checkbox) {
      const double reach = kHeadReach * a_.h;
      const bool with_line = *side == Side::kUp
                                 ? text.box.l >= whole.l - reach && text.box.r <= whole.r + reach
                                 : text.box.t >= whole.t - reach && text.box.b <= whole.b + reach;
      if (!with_line) return false;
    }
    return std::ranges::none_of(selected_, [&](const Candidate* other) {
      if (other == &field || text.atoms.disjoint(key_of(*other).atoms)) return false;
      const auto mine = std::ranges::find(other->members, field.members.front());
      if (other->kind == Kind::kChoiceGroup) return mine == other->members.end();
      // The head of a line whose other fields it keys from the same side.
      return !std::ranges::all_of(other->members, [&](int member) {
        const Value& theirs = a_.values[static_cast<size_t>(member)];
        return siblings(theirs, value, *side) &&
               stands(text.box, with_parts(theirs, a_.values), a_.h) == side;
      });
    });
  }

 private:
  const KeyText& key_of(const Candidate& candidate) const {
    return a_.key_texts[static_cast<size_t>(candidate.key)];
  }

  const Assignment& a_;
  std::vector<const Candidate*> selected_;
};

}  // namespace

void keep_heads(Assignment* assignment) {
  const Heads heads(*assignment);
  // Decided for every field before any hint goes: one field's hint does
  // not bear on another's.
  std::vector<int> headless;
  for (const int index : assignment->selected) {
    const Candidate& field = assignment->candidates[static_cast<size_t>(index)];
    if (!field.hint.has_value() || field.members.size() != 1 ||
        field.kind == Kind::kChoiceGroup || field.kind == Kind::kTableCell) {
      continue;
    }
    if (!heads.heads(*field.hint, field)) headless.push_back(index);
  }
  for (const int index : headless) {
    assignment->candidates[static_cast<size_t>(index)].hint.reset();
  }
}

}  // namespace grparse::form_keying
