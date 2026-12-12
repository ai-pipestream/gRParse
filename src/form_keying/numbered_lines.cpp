#include "form_keying/numbered_lines.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "form_keying/geometry.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

// A line ends before the number when it stops at most this far (in line
// heights) past the number's left edge.
constexpr double kMeet = 0.25;
// The line and the number share this much of the lower of their heights.
constexpr double kOnRow = 0.5;

bool only_dots(std::string_view word) {
  return std::ranges::all_of(word, [](char c) { return c == '.'; });
}

std::string_view without_last_dots(std::string_view word) {
  while (!word.empty() && word.back() == '.') word.remove_suffix(1);
  return word;
}

// The words of a text, the dots of a leader left out.
std::vector<std::string_view> printed_words(std::string_view text) {
  std::vector<std::string_view> words;
  for (const std::string_view word : split(text)) {
    if (!only_dots(word)) words.push_back(word);
  }
  return words;
}

// The one word of a text that is a line's number; empty when it is none.
std::string_view number_of(std::string_view text) {
  const std::vector<std::string_view> words = printed_words(text);
  if (words.size() != 1) return {};
  const std::string_view word = without_last_dots(words.front());
  const bool digit = std::ranges::any_of(word, [](char c) { return c >= '0' && c <= '9'; });
  return digit ? word : std::string_view{};
}

// A line starts with `number`, in one word or several, and goes on.
bool starts_with(std::string_view line, std::string_view number) {
  const std::vector<std::string_view> words = printed_words(line);
  std::string spelled;
  size_t used = 0;
  while (used < words.size() && spelled.size() < number.size()) {
    spelled += without_last_dots(words[used++]);
  }
  return spelled == number && used < words.size();
}

KeyText together(const KeyText& line, const KeyText& number) {
  KeyText key_text;
  key_text.text = line.text + ' ' + number.text;
  key_text.box = enclosing(std::vector<Box>{line.box, number.box});
  const AtomSet* parts[] = {&line.atoms, &number.atoms};
  key_text.atoms = AtomSet::joined(parts);
  key_text.scope = line.scope;
  key_text.label = line.label;
  key_text.stack = true;
  return key_text;
}

class Namer {
 public:
  Namer(std::span<const Region> regions, Assignment* assignment)
      : regions_(regions), a_(*assignment) {}

  void run() {
    // A key that was renamed is no longer selected, so each number is
    // looked at once.
    const std::vector<int> selected = a_.selected;
    for (const int index : selected) {
      if (std::ranges::find(a_.selected, index) == a_.selected.end()) continue;
      const Candidate& candidate = a_.candidates[static_cast<size_t>(index)];
      if (!candidate.side.has_value()) continue;
      rename(candidate.key);
    }
  }

 private:
  // The cell a one-line block's key text was read from.
  std::optional<CellRef> one_line(const KeyText& key_text) const {
    if (key_text.stack || key_text.fragment || key_text.atoms.size() != 1) return std::nullopt;
    const auto found = a_.sources.find(key_text.atoms.sorted().front());
    if (found == a_.sources.end() || found->second.size() != 1) return std::nullopt;
    return *found->second.begin();
  }

  // The region with a line that `number` repeats, nearest on its row.
  const Region* line_of(std::string_view number, const Box& box, int own) const {
    const Region* best = nullptr;
    double reach = 0.0;
    for (const Region& region : regions_) {
      if (region.id == own) continue;
      for (const TextCell& line : region.cells) {
        if (line.box.area() <= 0 || line.box.l >= box.l ||
            line.box.r > box.l + kMeet * a_.h ||
            y_overlap(line.box, box) < kOnRow * std::min(line.box.height(), box.height()) ||
            !starts_with(line.text, number)) {
          continue;
        }
        if (best == nullptr || line.box.r > reach) {
          best = &region;
          reach = line.box.r;
        }
      }
    }
    return best;
  }

  // The key text that is all of a region's text; -1 when there is none.
  int whole(const Region& region, const Scope& scope) const {
    std::vector<int> atoms;
    for (const auto& [atom, cells] : a_.sources) {
      if (std::ranges::any_of(cells, [&](const CellRef& ref) { return ref.first == region.id; })) {
        atoms.push_back(atom);
      }
    }
    if (atoms.empty()) return -1;
    for (size_t k = 0; k < a_.key_texts.size(); ++k) {
      const KeyText& key_text = a_.key_texts[k];
      if (!key_text.stack && key_text.scope == scope && key_text.atoms.sorted() == atoms) {
        return static_cast<int>(k);
      }
    }
    return -1;
  }

  void rename(int number_key) {
    const KeyText number = a_.key_texts[static_cast<size_t>(number_key)];
    const std::optional<CellRef> cell = one_line(number);
    const std::string_view word = number_of(number.text);
    if (!cell.has_value() || word.empty()) return;
    const Region* region = line_of(word, number.box, cell->first);
    if (region == nullptr) return;
    const int line_key = whole(*region, number.scope);
    if (line_key < 0) return;
    const KeyText line = a_.key_texts[static_cast<size_t>(line_key)];

    // The fields of the number, and the fields the line names already.
    std::vector<int> of_line;
    std::vector<int> of_number;
    for (const int index : a_.selected) {
      const Candidate& candidate = a_.candidates[static_cast<size_t>(index)];
      // The prompt of a choice group stays ordinary text and makes no
      // field, so a line that is one is free to name its own box.
      const bool field = candidate.kind != Kind::kChoiceGroup;
      if (candidate.key == number_key) {
        if (!field) return;
        of_number.push_back(index);
      } else if (!field) {
        continue;
      } else if (candidate.key == line_key) {
        of_line.push_back(index);
      } else if (!a_.key_texts[static_cast<size_t>(candidate.key)].atoms.disjoint(line.atoms)) {
        return;
      }
    }

    Candidate named = a_.candidates[static_cast<size_t>(
        of_line.empty() ? of_number.front() : of_line.front())];
    named.members.clear();
    for (const std::vector<int>* group : {&of_line, &of_number}) {
      for (const int index : *group) {
        for (const int member : a_.candidates[static_cast<size_t>(index)].members) {
          if (std::ranges::find(named.members, member) == named.members.end()) {
            named.members.push_back(member);
          }
        }
      }
    }
    named.key = static_cast<int>(a_.key_texts.size());
    a_.key_texts.push_back(together(line, number));
    const int added = static_cast<int>(a_.candidates.size());
    a_.candidates.push_back(std::move(named));
    // The new field stands where the first of the old ones stood.
    bool placed = false;
    std::vector<int> selected;
    for (const int index : a_.selected) {
      const bool old = std::ranges::find(of_line, index) != of_line.end() ||
                       std::ranges::find(of_number, index) != of_number.end();
      if (!old) {
        selected.push_back(index);
      } else if (!placed) {
        selected.push_back(added);
        placed = true;
      }
    }
    a_.selected = std::move(selected);
  }

  std::span<const Region> regions_;
  Assignment& a_;
};

}  // namespace

void name_numbered_lines(std::span<const Region> regions, Assignment* assignment) {
  Namer(regions, assignment).run();
}

}  // namespace grparse::form_keying
