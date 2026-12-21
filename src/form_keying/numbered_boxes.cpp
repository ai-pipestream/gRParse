#include "form_keying/numbered_boxes.h"

#include <algorithm>
#include <string_view>
#include <vector>

#include "form_keying/geometry.h"
#include "form_keying/numbered_lines.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

// A text without the brace that ties the lines before it to a box.
std::string_view without_brace(std::string_view text) {
  const std::vector<std::string_view> words = split(text);
  if (words.size() < 2 || (words.front() != "}" && words.front() != "{")) return text;
  return text.substr(static_cast<size_t>(words[1].data() - text.data()));
}

class Namer {
 public:
  Namer(std::span<const Region> regions, Assignment* assignment)
      : regions_(regions), a_(*assignment) {}

  void run() {
    for (int& index : a_.selected) {
      const Candidate& candidate = a_.candidates[static_cast<size_t>(index)];
      if (candidate.kind != Kind::kFieldKey || candidate.members.size() != 1) continue;
      const Value& value = a_.values[static_cast<size_t>(candidate.members.front())];
      if (value.checkbox || value.scope.table.has_value()) continue;
      const KeyText* number = number_before(value);
      if (number == nullptr) continue;
      const std::string_view word = line_number(without_brace(number->text));
      const KeyText& key = a_.key_texts[static_cast<size_t>(candidate.key)];
      if (begins_with_number(key.text, word)) continue;
      const int line = line_of(word, *number, value);
      if (line < 0 || line == candidate.key || taken(line, index)) continue;
      Candidate named = candidate;
      named.key = line;
      index = static_cast<int>(a_.candidates.size());
      a_.candidates.push_back(std::move(named));
    }
  }

 private:
  // The text nearest before a blank on its row, when it is a line's
  // number; null when there is none or it is something else.
  const KeyText* number_before(const Value& value) const {
    const KeyText* nearest = nullptr;
    for (const KeyText& text : a_.key_texts) {
      if (text.atoms.size() != 1 || text.stack || text.scope != value.scope ||
          text.box.r > value.box.l + 0.25 * a_.h ||
          value.box.l - text.box.r > kBoxReach * a_.h ||
          y_overlap(text.box, value.box) <
              0.5 * std::min(text.box.height(), value.box.height())) {
        continue;
      }
      if (nearest == nullptr || text.box.r > nearest->box.r) nearest = &text;
    }
    if (nearest == nullptr || line_number(without_brace(nearest->text)).empty()) return nullptr;
    return nearest;
  }

  // The key text of the one block that begins with `word`, left of the
  // number and over the blank's lower edge; -1 when there is none or more
  // than one.
  int line_of(std::string_view word, const KeyText& number, const Value& value) const {
    const Region* found = nullptr;
    for (const Region& region : regions_) {
      if (region.cells.empty()) continue;
      const TextCell& first = region.cells.front();
      if (first.box.area() <= 0 || !begins_with_number(first.text, word)) continue;
      if (found != nullptr) return -1;
      found = &region;
    }
    if (found == nullptr) return -1;
    const Box& first = found->cells.front().box;
    if (first.l >= number.box.l || first.t >= value.box.b) return -1;
    return whole_block(a_, *found, value.scope);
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
  Assignment& a_;
};

}  // namespace

void name_numbered_boxes(std::span<const Region> regions, Assignment* assignment) {
  Namer(regions, assignment).run();
}

}  // namespace grparse::form_keying
