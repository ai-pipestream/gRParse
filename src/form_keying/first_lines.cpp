#include "form_keying/first_lines.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "form_keying/geometry.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

// How far past a blank's edge its own frame may be drawn.
constexpr double kFrame = 2.0;

bool heading_or_furniture(const KeyText& text) {
  return text.label == Label::kSectionHeader || text.label == Label::kPageHeader ||
         text.label == Label::kPageFooter || text.label == Label::kTitle;
}

bool one_line(const KeyText& text, double h) {
  return text.atoms.size() == 1 && !text.stack && text.box.height() <= 1.5 * h;
}

class Namer {
 public:
  Namer(std::span<const Rule> rules, Assignment* assignment) : rules_(rules), a_(*assignment) {}

  void run() {
    for (int& index : a_.selected) {
      const Candidate& candidate = a_.candidates[static_cast<size_t>(index)];
      if (candidate.kind != Kind::kFieldKey || candidate.members.size() != 1 ||
          candidate.side != Side::kLeft || shared(candidate.key, index)) {
        continue;
      }
      const Value& value = a_.values[static_cast<size_t>(candidate.members.front())];
      if (value.checkbox || value.scope.table.has_value()) continue;
      const int line = first_line(candidate.key, value);
      if (line < 0) continue;
      Candidate named = candidate;
      named.key = static_cast<int>(a_.key_texts.size());
      a_.key_texts.push_back(together(a_.key_texts[static_cast<size_t>(line)],
                                      a_.key_texts[static_cast<size_t>(candidate.key)]));
      index = static_cast<int>(a_.candidates.size());
      a_.candidates.push_back(std::move(named));
    }
  }

 private:
  static KeyText together(const KeyText& line, const KeyText& key) {
    KeyText text;
    text.text = line.text + ' ' + key.text;
    text.box = enclosing(std::vector<Box>{line.box, key.box});
    const AtomSet* parts[] = {&line.atoms, &key.atoms};
    text.atoms = AtomSet::joined(parts);
    text.scope = key.scope;
    text.label = key.label;
    text.stack = true;
    return text;
  }

  // Whether another selected candidate has key text `key`.
  bool shared(int key, int own) const {
    return std::ranges::any_of(a_.selected, [&](int index) {
      return index != own && a_.candidates[static_cast<size_t>(index)].key == key;
    });
  }

  // Whether a selected candidate is keyed or hinted by a piece of `text`.
  bool taken(const KeyText& text) const {
    return std::ranges::any_of(a_.selected, [&](int index) {
      const Candidate& candidate = a_.candidates[static_cast<size_t>(index)];
      const auto piece = [&](int k) {
        return !a_.key_texts[static_cast<size_t>(k)].atoms.disjoint(text.atoms);
      };
      return piece(candidate.key) || (candidate.hint.has_value() && piece(*candidate.hint));
    });
  }

  // The box of the topmost line of a key text.
  Box top_line(const KeyText& key) const {
    Box top = key.box;
    bool found = false;
    for (const KeyText& piece : a_.key_texts) {
      if (piece.atoms.size() != 1 || !piece.atoms.subset_of(key.atoms)) continue;
      if (!found || piece.box.t < top.t) top = piece.box;
      found = true;
    }
    return top;
  }

  // Whether a printed rule across runs between heights `from` and `to`
  // over the span l to r, the frame of `own` left out.
  bool ruled(double from, double to, double l, double r, const Box* own) const {
    return std::ranges::any_of(rules_, [&](const Rule& rule) {
      if (!rule.horizontal || rule.at <= from || rule.at >= to) return false;
      if (span_overlap(rule.start, rule.end, l, r) <= kFrame) return false;
      return own == nullptr || rule.start < own->l - kFrame || rule.end > own->r + kFrame;
    });
  }

  // The key text that is the first line of key text `key` of the blank
  // `value`; -1 when there is none.
  int first_line(int key, const Value& value) const {
    const double h = a_.h;
    const KeyText& label = a_.key_texts[static_cast<size_t>(key)];
    if (label.box.r > value.box.l + 0.25 * h || !(y_overlap(label.box, value.box) > 0)) return -1;
    const Box top = top_line(label);
    for (size_t k = 0; k < a_.key_texts.size(); ++k) {
      const KeyText& line = a_.key_texts[k];
      if (line.scope != label.scope || line.fragment || !one_line(line, h) ||
          !lettered(line.text) || heading_or_furniture(line) ||
          !line.atoms.disjoint(label.atoms)) {
        continue;
      }
      const double lead = top.t - line.box.b;
      const double under = value.box.t - line.box.b;
      if (lead < -0.25 * h || lead > kFirstLead * h ||
          std::fabs(line.box.l - label.box.l) > kFirstEdge * h ||
          std::min(line.box.height(), top.height()) <
              0.8 * std::max(line.box.height(), top.height()) ||
          under < -0.25 * h || under > kFirstReach * h ||
          x_overlap(line.box, value.box) < 0.5 * std::min(line.box.width(), value.box.width())) {
        continue;
      }
      // Between the line and the blank, and between the line and the key.
      const Box gap{value.box.l, line.box.b, value.box.r, value.box.t};
      const bool text_between = std::ranges::any_of(a_.key_texts, [&](const KeyText& other) {
        return other.atoms.size() == 1 && other.atoms.disjoint(line.atoms) &&
               other.atoms.disjoint(label.atoms) && lettered(other.text) &&
               intersection_area(other.box, gap) > 0;
      });
      // A field on the line's own row is the line's, and the line is its
      // label, whatever that field is keyed by.
      const bool field_between = std::ranges::any_of(a_.values, [&](const Value& other) {
        return &other != &value &&
               (intersection_area(other.box, gap) > 0 ||
                y_overlap(other.box, line.box) >=
                    0.5 * std::min(other.box.height(), line.box.height()));
      });
      const double middle = 0.5 * (line.box.t + line.box.b);
      if (text_between || field_between ||
          ruled(middle, value.box.t, value.box.l, value.box.r, &value.box) ||
          ruled(middle, 0.5 * (top.t + top.b), std::max(line.box.l, top.l),
                std::min(line.box.r, top.r), nullptr) ||
          taken(line)) {
        continue;
      }
      return static_cast<int>(k);
    }
    return -1;
  }

  std::span<const Rule> rules_;
  Assignment& a_;
};

}  // namespace

void name_first_lines(std::span<const Rule> rules, Assignment* assignment) {
  Namer(rules, assignment).run();
}

}  // namespace grparse::form_keying
