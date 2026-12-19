#include "form_keying/candidates.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "form_keying/geometry.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

// log1p of the distance, in line heights, at which the distance cost stops
// growing.
constexpr double kDistanceCap = 2.0;
// CandidateRules::passing_lines: how far left of a field, in line heights,
// a text over it may start and still be the label of the field's cell.
constexpr double kPassingStart = 3.0;
// CandidateRules::nearer_keys: the cost of each unit past the cap. Small
// enough to settle nothing but a tie.
constexpr double kNearer = 0.001;
// CandidateRules::option_entries: how far after the end of a check box
// label, in line heights, the blank for that option's entry may start.
constexpr double kEntryReach = 2.0;
// CandidateRules::label_blanks: how far after the end of a label, in line
// heights, the blank the label runs into may start.
constexpr double kBlankReach = 2.0;
// What a page header, a page footer or a footnote pays as a key.
constexpr double kFurniture = 3.0;

// The box a blank set in parts starts with: the leftmost of the text
// fields that stand side by side with `value` on its line, each no farther
// from the next than they are tall.
Box first_part(const Value& value, const std::vector<Value>& values) {
  Box first = value.box;
  for (bool moved = true; moved;) {
    moved = false;
    for (const Value& other : values) {
      if (other.checkbox || !(other.box.r <= first.l + 1e-6)) continue;
      const double height = std::min(other.box.height(), first.height());
      if (y_overlap(other.box, first) >= 0.8 * std::max(other.box.height(), first.height()) &&
          first.l - other.box.r <= height && other.box.l < first.l) {
        first = other.box;
        moved = true;
      }
    }
  }
  return first;
}

// Cost of one candidate key for one value: cell, then alignment, then
// distance. A key in the value's own printed cell (inside, or touching it
// above or below) is preferred over an aligned key along the same line,
// which is preferred over an aligned key farther up or down. A key below
// costs a little more than one above, and text after the value on its line
// only keys it when adjacent. Proximity only breaks ties.
Features slot_features(const KeyText& key_text, const Value& value, Side side, double alignment,
                       const std::vector<Value>& values, double h, const CandidateRules& rules) {
  const double gap_h = gap(key_text.box, value.box) / h;
  const bool column = side == Side::kUp || side == Side::kDown;
  // A line that starts well left of the field passes over it.
  const bool passes =
      rules.passing_lines && key_text.box.l < value.box.l - kPassingStart * h;
  // The blank a check box label runs into is in that label's cell.
  const bool entry = rules.option_entries && !value.checkbox && side == Side::kLeft &&
                     (key_text.label == Label::kCheckboxSelected ||
                      key_text.label == Label::kCheckboxUnselected) &&
                     gap_h <= kEntryReach;
  // The blank a whole label runs into at its end is in that label's cell,
  // every box of it when it is set in parts. A field beside an earlier
  // line of a text set in several lines does not follow that text.
  const bool blank = rules.label_blanks && !value.checkbox && side == Side::kLeft &&
                     !key_text.fragment && alignment >= 0.5 &&
                     value.box.b >= key_text.box.b - 0.5 * h &&
                     gap(key_text.box, first_part(value, values)) / h <= kBlankReach;
  // A text in the field's printed cell, however far over or under it. In a
  // cell open on a side a line may still pass over the field.
  bool ruled = false;
  if (column && rules.printed_cells != nullptr) {
    const auto around = rules.printed_cells->around(key_text.box, value.box);
    ruled = around.has_value() && (around->closed || !passes) &&
            one_line_of_fields(around->box, value.box, values);
  }
  // The label of another check box is not in this field's cell, however
  // near it is printed.
  bool anothers = false;
  if (rules.option_labels && column) {
    const int labelled = box_before(key_text.box, values, h);
    anothers = labelled >= 0 && &values[static_cast<size_t>(labelled)] != &value;
  }
  double cell = 0.0;
  if (side == Side::kInside || entry || blank || ruled ||
      (column && gap_h <= 0.5 && !passes && !anothers)) {
    cell = 0.0;
  } else {
    cell = (side == Side::kLeft || side == Side::kRight) ? 1.0 : 1.5;
  }
  const double after =
      0.5 * (side == Side::kDown ? 1 : 0) + 1.0 * (side == Side::kRight && gap_h > 1.0 ? 1 : 0);
  Features features;
  features.set("cell", cell + after);
  features.set("misaligned", std::max(0.0, 1.0 - alignment / 0.5));
  const double far = std::max(0.0, std::log1p(gap_h) - kDistanceCap);
  features.set("distance", 0.25 * std::min(std::log1p(gap_h), kDistanceCap) +
                               (rules.nearer_keys ? kNearer * far : 0.0));
  double role = role_cost(key_text, values, h);
  // A text set over a field in the field's own cell, or tied to a field on
  // its line by a leader of dots, is no page furniture, whatever the
  // layout took it for: it does not pay furniture's cost.
  const bool over = rules.furniture_labels && side == Side::kUp && cell == 0.0;
  const bool led = rules.leaders != nullptr && side == Side::kLeft && alignment >= 0.5 &&
                   rules.leaders->ties(key_text.box, value.box);
  if ((over || led) &&
      (key_text.label == Label::kPageHeader || key_text.label == Label::kPageFooter)) {
    role -= kFurniture;
  }
  features.set("role", role);
  features.set("fragment", 0.5 * (key_text.fragment ? 1 : 0));
  return features;
}

// Whether other lettered text lies in a corridor, hiding a key behind it.
// Only the first text met on each side of a value is a candidate. Digits,
// codes and symbols are transparent, as are other values.
class Blockers {
 public:
  explicit Blockers(const std::vector<KeyText>& key_texts) {
    std::map<int, size_t> position;
    for (const KeyText& key_text : key_texts) {
      if (key_text.atoms.size() != 1 || !lettered(key_text.text)) continue;
      const int atom = key_text.atoms.sorted().front();
      const auto [found, inserted] = position.try_emplace(atom, atoms_.size());
      if (inserted) {
        atoms_.push_back(atom);
        boxes_.push_back(key_text.box);
      } else {
        boxes_[found->second] = key_text.box;
      }
    }
  }

  size_t size() const { return atoms_.size(); }

  bool blocked(const KeyText& key_text, const std::optional<Box>& lane) const {
    if (!lane.has_value()) return false;
    for (size_t i = 0; i < atoms_.size(); ++i) {
      const Box& box = boxes_[i];
      const double width = std::min(box.r, lane->r) - std::max(box.l, lane->l);
      const double height = std::min(box.b, lane->b) - std::max(box.t, lane->t);
      // Text inside the corridor, or a line crossing it: the overlap covers
      // half of the smaller extent along both axes.
      if (width >= 0.5 * std::min(box.r - box.l, lane->width()) && width > 0 &&
          height >= 0.5 * std::min(box.b - box.t, lane->height()) && height > 0 &&
          !key_text.atoms.contains(atoms_[i])) {
        return true;
      }
    }
    return false;
  }

 private:
  std::vector<int> atoms_;
  std::vector<Box> boxes_;
};

// Whether a different kind of field sits in a column corridor. Walking up
// or down a column passes only the value's siblings; another field there is
// another cell, with its own key.
bool foreign(int i, const std::optional<Box>& lane, Side side, const std::vector<Value>& values) {
  if (!lane.has_value() || (side != Side::kUp && side != Side::kDown)) return false;
  for (size_t j = 0; j < values.size(); ++j) {
    const Value& v = values[j];
    if (static_cast<int>(j) != i &&
        x_overlap(v.box, *lane) >= 0.5 * std::min(v.box.width(), lane->width()) &&
        y_overlap(v.box, *lane) >= 0.5 * std::min(v.box.height(), lane->height()) &&
        !siblings(values[i], v, side)) {
      return true;
    }
  }
  return false;
}

}  // namespace

bool printed_in(const Box& key_text, const Value& value) {
  return std::ranges::any_of(value.printed, [&](const Box& word) {
    return word.area() > 0 && x_overlap(word, key_text) >= 0.5 * word.width() &&
           y_overlap(word, key_text) >= 0.5 * word.height();
  });
}

bool siblings(const Value& a, const Value& b, Side side) {
  if (side == Side::kInside || a.checkbox != b.checkbox) return false;
  const Box& x = a.box;
  const Box& y = b.box;
  if (std::min(x.width(), y.width()) < 0.8 * std::max(x.width(), y.width())) return false;
  if (std::min(x.height(), y.height()) < 0.8 * std::max(x.height(), y.height())) return false;
  if (side == Side::kLeft || side == Side::kRight) {
    return y_overlap(x, y) >= 0.5 * std::min(x.height(), y.height());
  }
  return x_overlap(x, y) >= 0.5 * std::min(x.width(), y.width());
}

double role_cost(const KeyText& key_text, const std::vector<Value>& values, double h) {
  double role = 3.0 * (lettered(key_text.text) ? 0 : 1);
  role += kFurniture * (key_text.label == Label::kPageHeader || key_text.label == Label::kPageFooter ||
                         key_text.label == Label::kFootnote
                     ? 1
                     : 0);
  // A short printed component between two text boxes is weak key evidence.
  const bool component =
      code_points(strip(key_text.text)) <= 3 &&
      std::ranges::any_of(values,
                          [&](const Value& v) {
                            return !v.checkbox && v.box.r <= key_text.box.l &&
                                   gap(v.box, key_text.box) < h;
                          }) &&
      std::ranges::any_of(values, [&](const Value& v) {
        return !v.checkbox && v.box.l >= key_text.box.r && gap(v.box, key_text.box) < h;
      });
  return role + 3.0 * (component ? 1 : 0);
}

Features local_features(const KeyText& key_text, const std::vector<int>& members,
                        const std::vector<Value>& values, double h) {
  double distance = 0.0;
  double misalignment = 0.0;
  double obstacles = 0.0;
  std::vector<bool> own(values.size(), false);
  for (const int i : members) own[static_cast<size_t>(i)] = true;
  for (const int i : members) {
    const Box& a = key_text.box;
    const Box& b = values[i].box;
    distance += std::log1p(gap(a, b) / h);
    const double xover = x_overlap(a, b) / std::max(1e-6, std::min(a.width(), b.width()));
    const double yover = y_overlap(a, b) / std::max(1e-6, std::min(a.height(), b.height()));
    misalignment += 0.5 * (1 - std::max(xover, yover));
    const auto [start, end] = anchors(a, b);
    int crossed = 0;
    for (size_t j = 0; j < values.size(); ++j) {
      if (own[j]) continue;
      if (obstructs(start, end, values[j].box, h * 0.05)) ++crossed;
    }
    obstacles += 4 * crossed;
  }
  const double count = static_cast<double>(members.size());
  Features features;
  features.set("distance", distance);
  features.set("alignment", misalignment);
  features.set("obstruction", obstacles);
  features.set("role", count * role_cost(key_text, values, h));
  features.set("fragment", 0.5 * count * (key_text.fragment ? 1 : 0));
  return features;
}

std::optional<std::vector<Candidate>> candidates_for(const std::vector<Value>& values,
                                                     const std::vector<KeyText>& key_texts,
                                                     double h, const CandidateRules& rules,
                                                     size_t max_steps) {
  SearchSteps steps(max_steps);
  std::vector<Candidate> candidates;
  const Blockers blockers(key_texts);
  for (size_t li = 0; li < key_texts.size(); ++li) {
    const KeyText& key_text = key_texts[li];
    const bool has_letters = lettered(key_text.text);
    if (!steps.take(values.size())) return std::nullopt;
    std::vector<int> eligible;
    for (size_t i = 0; i < values.size(); ++i) {
      if (values[i].scope.eligible() && values[i].scope == key_text.scope) {
        eligible.push_back(static_cast<int>(i));
      }
    }
    for (const int i : eligible) {
      auto facing = side_of(key_text.box, values[i].box);
      if (rules.printed_across && printed_in(key_text.box, values[i])) {
        facing = std::pair{Side::kInside, 1.0};
      }
      if (!facing.has_value() && rules.printed_cells != nullptr) {
        // The head of a divided cell names every field of the tier under
        // it, also one it does not stand over.
        if (!steps.take(rules.printed_cells->reach(key_text.box, values[i].box) + values.size())) {
          return std::nullopt;
        }
        const auto around = rules.printed_cells->around(key_text.box, values[i].box);
        if (around.has_value() && around->closed && around->divided &&
            one_line_of_fields(around->box, values[i].box, values)) {
          facing = std::pair{key_text.box.b <= values[i].box.t ? Side::kUp : Side::kDown, 1.0};
        }
      }
      if (!facing.has_value() || !has_letters) continue;
      // The texts and fields in the corridor, then the fields around the text.
      if (!steps.take(blockers.size() + 2 * values.size())) return std::nullopt;
      const auto lane = corridor(key_text.box, values[i].box, facing->first);
      if (blockers.blocked(key_text, lane) || foreign(i, lane, facing->first, values)) continue;
      Candidate candidate;
      candidate.members = {i};
      candidate.key = static_cast<int>(li);
      candidate.kind = values[i].checkbox ? Kind::kOptionKey : Kind::kFieldKey;
      candidate.features =
          slot_features(key_text, values[i], facing->first, facing->second, values, h, rules);
      candidate.side = facing->first;
      candidates.push_back(std::move(candidate));
    }
    if (!add_multi_value_candidates(values, key_texts, h, static_cast<int>(li), eligible, &steps,
                                    &candidates)) {
      return std::nullopt;
    }
  }
  if (!add_choice_groups(values, key_texts, h, rules.option_labels, &steps, &candidates)) {
    return std::nullopt;
  }

  // Within a key, the whole text is the key, not one of its lines: a line
  // seen from the same side as its whole stacked key pays extra.
  std::map<std::pair<std::vector<int>, Side>, std::vector<const AtomSet*>> whole;
  for (const Candidate& c : candidates) {
    if (c.side.has_value() && key_texts[c.key].stack) {
      whole[{c.members, *c.side}].push_back(&key_texts[c.key].atoms);
    }
  }
  for (Candidate& c : candidates) {
    if (!c.side.has_value()) continue;
    const auto found = whole.find({c.members, *c.side});
    if (found == whole.end()) continue;
    const AtomSet& own = key_texts[c.key].atoms;
    if (std::ranges::any_of(found->second,
                            [&](const AtomSet* atoms) { return own.proper_subset_of(*atoms); })) {
      c.features.set("partial", 0.5);
    }
  }
  return candidates;
}

}  // namespace grparse::form_keying
