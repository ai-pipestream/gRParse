// Candidates that key several values at once: inline clauses, composite
// fields and the shared prompts of choice groups.

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <set>

#include "form_keying/candidates.h"
#include "form_keying/geometry.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

// Checkboxes in a clause that are options of it, not blanks within it. An
// option has its own key: a separate piece of the clause's text on its
// line, beside it within a text line. Two or more such checkboxes answer
// the clause, so each keeps its own key; a single one stays a blank of it.
std::set<int> answers(const std::vector<int>& members, const KeyText& clause,
                      const std::vector<KeyText>& key_texts, const std::vector<Value>& values,
                      double h) {
  std::set<int> found;
  for (const int i : members) {
    if (!values[i].checkbox) continue;
    const Box& box = values[i].box;
    if (std::ranges::any_of(key_texts, [&](const KeyText& key_text) {
          return key_text.atoms.size() == 1 && key_text.atoms.proper_subset_of(clause.atoms) &&
                 lettered(key_text.text) &&
                 y_overlap(key_text.box, box) >=
                     0.5 * std::min(key_text.box.height(), box.height()) &&
                 (key_text.box.r <= box.l || key_text.box.l >= box.r) &&
                 gap(key_text.box, box) <= h;
        })) {
      found.insert(i);
    }
  }
  if (found.size() <= 1) found.clear();
  return found;
}

std::vector<Box> boxes_of(const std::vector<int>& members, const std::vector<Value>& values) {
  std::vector<Box> boxes;
  boxes.reserve(members.size());
  for (const int i : members) boxes.push_back(values[i].box);
  return boxes;
}

// Any member with its own key above it is a separate field.
bool has_sibling_key(const KeyText& key_text, const std::vector<int>& members,
                     const std::vector<KeyText>& key_texts, const std::vector<Value>& values,
                     double h) {
  for (const KeyText& other : key_texts) {
    if (other.scope != key_text.scope || !other.atoms.disjoint(key_text.atoms) ||
        !lettered(other.text) || !(other.box.t >= key_text.box.t - h)) {
      continue;
    }
    for (const int i : members) {
      const Box& member = values[i].box;
      if (other.box.b <= member.t && x_overlap(other.box, member) >= 0.5 * other.box.width()) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

bool add_multi_value_candidates(const std::vector<Value>& values,
                                const std::vector<KeyText>& key_texts, double h, int li,
                                const std::vector<int>& eligible, SearchSteps* steps,
                                std::vector<Candidate>* candidates) {
  const KeyText& key_text = key_texts[li];
  std::vector<int> contained;
  for (const int i : eligible) {
    if (intersection_over_self(values[i].box, key_text.box) >= kWidgetCoverage) {
      contained.push_back(i);
    }
  }
  if (contained.size() > 1) {
    if (!steps->take(contained.size() * (key_texts.size() + values.size()))) return false;
    const std::set<int> options = answers(contained, key_text, key_texts, values, h);
    std::vector<int> clause;
    for (const int i : contained) {
      if (!options.contains(i)) clause.push_back(i);
    }
    if (clause.size() > 1) {
      Candidate candidate;
      candidate.key = li;
      candidate.kind = Kind::kInlineClause;
      candidate.features = local_features(key_text, clause, values, h);
      candidate.members = std::move(clause);
      candidates->push_back(std::move(candidate));
    }
  }
  // A common key over adjacent components, with no full intervening key.
  // Arbitrary runs of checkboxes are never one field.
  std::vector<int> text_values;
  for (const int i : eligible) {
    if (!values[i].checkbox) text_values.push_back(i);
  }
  for (size_t start = 0; start < text_values.size(); ++start) {
    std::vector<int> members{text_values[start]};
    Box all = values[text_values[start]].box;
    for (size_t next = start + 1; next < text_values.size(); ++next) {
      if (!steps->take(1)) return false;
      const Box& prev = values[members.back()].box;
      const Box& curr = values[text_values[next]].box;
      if (std::fabs(prev.t - curr.t) > h || gap(prev, curr) > 2 * h) break;
      members.push_back(text_values[next]);
      all = enclosing(std::array{all, curr});
      const Box above{all.l, key_text.box.t, all.r, key_text.box.b};
      if (!(key_text.box.b <= all.t && all.t - key_text.box.b <= 5 * h &&
            intersection_area(above, key_text.box) > 0)) {
        continue;
      }
      if (!steps->take(members.size() * (key_texts.size() + values.size()))) return false;
      if (has_sibling_key(key_text, members, key_texts, values, h)) break;
      Candidate candidate;
      candidate.members = members;
      candidate.key = li;
      candidate.kind = Kind::kCompositeField;
      candidate.features = local_features(key_text, members, values, h);
      // The key describes the composite envelope. Its distance is charged
      // once per value, so a big group is not a free link.
      candidate.features.set("distance", static_cast<double>(members.size()) *
                                             std::log1p(gap(key_text.box, all) / h));
      candidate.features.set("alignment", 0.0);
      candidate.features.set("group", 0.5);
      candidates->push_back(std::move(candidate));
    }
  }
  return true;
}

int box_before(const Box& text, const std::vector<Value>& values, double h) {
  for (size_t i = 0; i < values.size(); ++i) {
    const Box& box = values[i].box;
    const double after = text.l - box.r;
    if (values[i].checkbox && after >= 0 && after <= h &&
        y_overlap(box, text) >= 0.5 * std::min(box.height(), text.height())) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

bool add_choice_groups(const std::vector<Value>& values, const std::vector<KeyText>& key_texts,
                       double h, bool option_labels, SearchSteps* steps,
                       std::vector<Candidate>* candidates) {
  // Shared PDF names are corroboration, not an assertion of field identity.
  // Contiguous native checkbox runs are kept as alternatives when keys form
  // a repeated, compact arrangement (including a column reset).
  std::set<std::vector<int>> groups;
  std::map<std::pair<Scope, std::string>, std::vector<int>> names;
  std::vector<int> run;
  const auto close_run = [&] {
    if (run.size() > 1) groups.insert(run);
    run.clear();
  };
  for (size_t i = 0; i < values.size(); ++i) {
    const Value& value = values[i];
    if (!(value.checkbox && value.scope.eligible())) {
      close_run();
      continue;
    }
    if (!run.empty()) {
      const bool column_reset = value.box.t <= values[run.front()].box.t + h;
      if (value.scope != values[run.back()].scope ||
          (gap(value.box, values[run.back()].box) > 4 * h && !column_reset)) {
        close_run();
      }
    }
    run.push_back(static_cast<int>(i));
    if (!value.field_name.empty()) {
      names[{value.scope, value.field_name}].push_back(static_cast<int>(i));
    }
  }
  close_run();
  for (const auto& [name, members] : names) {
    if (members.size() > 1) groups.insert(members);
  }
  for (const std::vector<int>& members : groups) {
    const Scope& scope = values[members.front()].scope;
    const Box all = enclosing(boxes_of(members, values));
    const Box& first_box = values[members.front()].box;
    if (!steps->take(key_texts.size())) return false;
    for (size_t li = 0; li < key_texts.size(); ++li) {
      const KeyText& key_text = key_texts[li];
      if (key_text.scope != scope || !lettered(key_text.text)) continue;
      // Common prompts sit above the group or alongside its first option;
      // individual short option keys are not plausible common prompts.
      const bool above = key_text.box.b <= all.t - 0.2 * h;
      const bool beside = key_text.box.r <= first_box.l - h && key_text.box.t <= first_box.b;
      if (!(above || beside) || gap(key_text.box, first_box) > 10 * h) continue;
      if (split(key_text.text).size() < 2) continue;
      if (!steps->take(values.size() + members.size())) return false;
      // The label of a check box is no prompt of boxes that box is not among.
      if (option_labels) {
        const int labelled = box_before(key_text.box, values, h);
        if (labelled >= 0 && std::ranges::find(members, labelled) == members.end()) continue;
      }
      Candidate candidate;
      candidate.members = members;
      candidate.key = static_cast<int>(li);
      candidate.kind = Kind::kChoiceGroup;
      candidate.features.set("prompt_distance", std::log1p(gap(key_text.box, all) / h));
      candidate.features.set("prompt_prior", -2.5);
      candidate.features.set("fragment", 0.5 * (key_text.fragment ? 1 : 0));
      candidates->push_back(std::move(candidate));
    }
  }
  return true;
}

}  // namespace grparse::form_keying
