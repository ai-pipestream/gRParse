#include "form_keying/line_end_boxes.h"

#include <algorithm>
#include <string_view>
#include <vector>

#include "form_keying/candidates.h"
#include "form_keying/geometry.h"
#include "form_keying/numbered_lines.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

// How far past a box's edge its own frame may be drawn, in points.
constexpr double kFrame = 2.0;

bool on_row(const Box& a, const Box& b) {
  return y_overlap(a, b) >= 0.5 * std::min(a.height(), b.height());
}

// Whether two check boxes stand one under the other on neighbouring lines,
// as the options of a list do.
bool stacked(const Box& a, const Box& b, double h) {
  const double apart = std::max(a.t - b.b, b.t - a.b);
  return apart >= 0 && apart <= kListLead * h &&
         x_overlap(a, b) >= 0.5 * std::min(a.width(), b.width());
}

class Namer {
 public:
  Namer(std::span<const Region> regions, std::span<const Rule> rules, Assignment* assignment)
      : regions_(regions), rules_(rules), a_(*assignment) {}

  void run() {
    for (int& index : a_.selected) {
      const Candidate& candidate = a_.candidates[static_cast<size_t>(index)];
      if ((candidate.kind != Kind::kFieldKey && candidate.kind != Kind::kOptionKey) ||
          candidate.members.size() != 1 || candidate.hint.has_value()) {
        continue;
      }
      const int member = candidate.members.front();
      const Value& value = a_.values[static_cast<size_t>(member)];
      if (!value.checkbox || value.scope.table.has_value() || !alone(value)) continue;
      const KeyText& key = a_.key_texts[static_cast<size_t>(candidate.key)];
      if (box_before(key.box, a_.values, a_.h) != member) continue;
      const int line = line_of(value);
      if (line < 0 || line == candidate.key || taken(line, index)) continue;
      Candidate named = candidate;
      named.key = line;
      named.side = Side::kLeft;
      index = static_cast<int>(a_.candidates.size());
      a_.candidates.push_back(std::move(named));
    }
  }

 private:
  // Whether no other check box stands on the row of `value` or right over
  // or under it.
  bool alone(const Value& value) const {
    return std::ranges::none_of(a_.values, [&](const Value& other) {
      return &other != &value && other.checkbox && other.scope == value.scope &&
             (on_row(other.box, value.box) || stacked(other.box, value.box, a_.h));
    });
  }

  // The key text of the numbered block whose last line runs up to the
  // box; -1 when there is none.
  int line_of(const Value& value) const {
    // The lettered text nearest before the box on its row.
    const KeyText* before = nullptr;
    for (const KeyText& text : a_.key_texts) {
      if (text.atoms.size() != 1 || text.stack || text.scope != value.scope ||
          !lettered(text.text) || text.box.r > value.box.l + 0.25 * a_.h ||
          !on_row(text.box, value.box)) {
        continue;
      }
      if (before == nullptr || text.box.r > before->box.r) before = &text;
    }
    if (before == nullptr) return -1;
    const double middle = 0.5 * (value.box.t + value.box.b);
    const bool field_between = std::ranges::any_of(a_.values, [&](const Value& other) {
      return &other != &value && on_row(other.box, value.box) && other.box.r > before->box.r &&
             other.box.l < value.box.l;
    });
    const bool rule_between = std::ranges::any_of(rules_, [&](const Rule& rule) {
      return !rule.horizontal && rule.at > before->box.r && rule.at < value.box.l - kFrame &&
             rule.start <= middle && rule.end >= middle;
    });
    if (field_between || rule_between) return -1;
    const auto source = a_.sources.find(before->atoms.sorted().front());
    if (source == a_.sources.end() || source->second.size() != 1) return -1;
    const int id = source->second.begin()->first;
    const auto region = std::ranges::find(regions_, id, &Region::id);
    if (region == regions_.end() || region->cells.empty() ||
        !on_row(region->cells.back().box, before->box)) {
      return -1;
    }
    const std::vector<std::string_view> words = split(region->cells.front().text);
    if (words.size() < 2 || line_number(words.front()).empty()) return -1;
    return whole_block(a_, *region, value.scope);
  }

  // Whether a selected candidate other than `own` is keyed or hinted by a
  // piece of key text `line`.
  bool taken(int line, int own) const {
    const AtomSet& atoms = a_.key_texts[static_cast<size_t>(line)].atoms;
    return std::ranges::any_of(a_.selected, [&](int index) {
      if (index == own) return false;
      const Candidate& candidate = a_.candidates[static_cast<size_t>(index)];
      const auto piece = [&](int k) {
        return !a_.key_texts[static_cast<size_t>(k)].atoms.disjoint(atoms);
      };
      return piece(candidate.key) || (candidate.hint.has_value() && piece(*candidate.hint));
    });
  }

  std::span<const Region> regions_;
  std::span<const Rule> rules_;
  Assignment& a_;
};

}  // namespace

void name_line_end_boxes(std::span<const Region> regions, std::span<const Rule> rules,
                         Assignment* assignment) {
  Namer(regions, rules, assignment).run();
}

}  // namespace grparse::form_keying
