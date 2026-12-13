#include "form_keying/program.h"

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>

#include "form_keying/candidates.h"
#include "form_keying/geometry.h"
#include "form_keying/symmetry.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

constexpr double kInfinity = std::numeric_limits<double>::infinity();
using Row = std::vector<std::pair<int, double>>;

// A dict of rows keyed by an integer, in first-insertion order.
class OrderedRows {
 public:
  Row& operator[](int key) {
    const auto [found, inserted] = position_.try_emplace(key, rows_.size());
    if (inserted) rows_.emplace_back();
    return rows_[found->second];
  }
  const std::vector<Row>& rows() const { return rows_; }

 private:
  std::map<int, size_t> position_;
  std::vector<Row> rows_;
};

class Builder {
 public:
  Builder(const std::vector<int>& active, const std::vector<const Candidate*>& proposed,
          const std::vector<Value>& values, const std::vector<KeyText>& key_texts, double h,
          const ProgramRules& rules)
      : active_(active),
        proposed_(proposed),
        values_(values),
        key_texts_(key_texts),
        h_(h),
        rules_(rules) {
    for (const int index : active) program_.costs.push_back(proposed[index]->cost());
  }

  const Candidate& at(int column) const { return *proposed_[active_[column]]; }

  int add_column(double cost) {
    program_.costs.push_back(cost);
    return static_cast<int>(program_.costs.size()) - 1;
  }

  void constraint(Row row, double lo, double hi) {
    program_.rows.push_back(std::move(row));
    program_.lower.push_back(lo);
    program_.upper.push_back(hi);
  }

  // Partitions the candidates using one text atom into groups that may
  // co-own it: single-value keys reaching the same key from the same side
  // join a group when their values are siblings (transitively, along the
  // line). So do, whatever their sizes, the fields of one line that each
  // hold a word of the key ("MM / DD / YYYY" across three date boxes,
  // ProgramRules::printed_across) and the boxes of one value set side by
  // side (dollars and cents, ProgramRules::parts), the fields under the
  // head of one printed cell when the key is that head
  // (ProgramRules::printed_cells), and the text boxes of one line that
  // follow one label with nothing lettered between them
  // (ProgramRules::label_runs). Every other candidate is a group of its own.
  std::vector<std::vector<int>> share_groups(const std::vector<int>& columns) const {
    std::vector<std::pair<int, int>> unions;
    for (size_t x = 0; x < columns.size(); ++x) {
      const Candidate& cx = at(columns[x]);
      if (!cx.side.has_value()) continue;
      for (size_t y = x + 1; y < columns.size(); ++y) {
        const Candidate& cy = at(columns[y]);
        if (cx.side != cy.side || cx.key != cy.key) continue;
        const Value& vx = values_[cx.members.front()];
        const Value& vy = values_[cy.members.front()];
        if (siblings(vx, vy, *cx.side) || across(vx, vy, cx.key) || parts(vx, vy) ||
            cell_mates(vx, vy, cx.key) || run(vx, vy, *cx.side)) {
          unions.emplace_back(columns[x], columns[y]);
        }
      }
    }
    return union_groups(columns, unions);
  }

  // A checkbox and a text value of one row reading the same key. A row's
  // flags and amounts form two lines under one row key, and a printed
  // cell's key keys both its text box (below) and its checkbox (beside).
  // The same key in a column keys both kinds from the same side.
  bool co_owners(const Candidate& a, const Candidate& b) const {
    if (!a.side.has_value() || !b.side.has_value() || a.key != b.key) return false;
    const Value& va = values_[a.members.front()];
    const Value& vb = values_[b.members.front()];
    if (va.checkbox == vb.checkbox) return false;
    const Box& x = va.box;
    const Box& y = vb.box;
    if (y_overlap(x, y) >= 0.5 * std::min(x.height(), y.height())) return true;
    return a.side == b.side && (a.side == Side::kUp || a.side == Side::kDown) &&
           x_overlap(x, y) >= 0.5 * std::min(x.width(), y.width());
  }

  Program take() { return std::move(program_); }

 private:
  // Two fields of one kind on one printed line, a word of the key in each.
  bool across(const Value& a, const Value& b, int key) const {
    if (!rules_.printed_across || a.checkbox != b.checkbox) return false;
    const Box& text = key_texts_[static_cast<size_t>(key)].box;
    return y_overlap(a.box, b.box) >= 0.5 * std::min(a.box.height(), b.box.height()) &&
           printed_in(text, a) && printed_in(text, b);
  }

  // Two text boxes of one value: on one line (the lower covers four fifths
  // of the taller's height), no farther apart than the lower is tall, and
  // no lettered line of text over them: a label of their own, ending at
  // most a box height above them and at least half over them, makes them a
  // field with its own name, which a text beside them does not name twice.
  bool parts(const Value& a, const Value& b) const {
    if (!rules_.parts || a.checkbox || b.checkbox) return false;
    const double height = std::min(a.box.height(), b.box.height());
    if (y_overlap(a.box, b.box) < 0.8 * std::max(a.box.height(), b.box.height())) return false;
    if (std::max(a.box.l - b.box.r, b.box.l - a.box.r) > height) return false;
    const Box both{std::min(a.box.l, b.box.l), std::min(a.box.t, b.box.t),
                   std::max(a.box.r, b.box.r), std::max(a.box.b, b.box.b)};
    return std::ranges::none_of(key_texts_, [&](const KeyText& text) {
      return text.atoms.size() == 1 && lettered(text.text) &&
             text.box.b <= both.t + 0.25 * height && text.box.b >= both.t - height &&
             x_overlap(text.box, both) >= 0.5 * text.box.width();
    });
  }

  // Two text boxes of one line that read one label from the left, with no
  // lettered text printed between them and no caption over either: a text
  // that ends no more than a line height above the box and lies at least
  // half over it. A box much taller than the other stands on more lines
  // than that one.
  bool run(const Value& a, const Value& b, Side side) const {
    if (!rules_.label_runs || side != Side::kLeft || a.checkbox || b.checkbox) return false;
    if (y_overlap(a.box, b.box) < 0.5 * std::max(a.box.height(), b.box.height())) return false;
    const Box& first = a.box.l <= b.box.l ? a.box : b.box;
    const Box& second = a.box.l <= b.box.l ? b.box : a.box;
    if (second.l < first.r) return false;
    const Box between{first.r, std::max(first.t, second.t), second.l,
                      std::min(first.b, second.b)};
    const auto captions = [&](const KeyText& text, const Box& box) {
      return text.box.b <= box.t + 0.25 * box.height() && text.box.b >= box.t - h_ &&
             x_overlap(text.box, box) >= 0.5 * text.box.width();
    };
    return std::ranges::none_of(key_texts_, [&](const KeyText& text) {
      if (text.atoms.size() != 1 || !lettered(text.text)) return false;
      return captions(text, a.box) || captions(text, b.box) ||
             (x_overlap(text.box, between) > 0 &&
              y_overlap(text.box, between) >= 0.5 * std::min(text.box.height(), between.height()));
    });
  }

  // Two fields of one kind in the tier under the head of one printed cell,
  // the key being that head.
  bool cell_mates(const Value& a, const Value& b, int key) const {
    if (rules_.printed_cells == nullptr || a.checkbox != b.checkbox) return false;
    const Box& text = key_texts_[static_cast<size_t>(key)].box;
    const auto first = rules_.printed_cells->around(text, a.box);
    const auto second = rules_.printed_cells->around(text, b.box);
    return first.has_value() && second.has_value() && first->closed && first->divided &&
           same_cell(*first, *second);
  }

  const std::vector<int>& active_;
  const std::vector<const Candidate*>& proposed_;
  const std::vector<Value>& values_;
  const std::vector<KeyText>& key_texts_;
  // Median height of the page's text lines.
  double h_;
  ProgramRules rules_;
  Program program_;
};

// The groups that use one text atom exclude each other, but for a row's
// flags and amounts, which co-own it. When no two of them co-own it, one
// row keeps them apart, else one row per pair that does not. A row that an
// atom before already gave is not given again: the program allows the same
// choices, and the solver's presolve need not find that out
// (AssignOptions::compact_program).
void exclude(const std::vector<std::vector<int>>& groups, const std::vector<int>& switches,
             Builder* builder, std::set<std::vector<int>>* excluded) {
  std::vector<std::pair<size_t, size_t>> apart;
  for (size_t a = 0; a < groups.size(); ++a) {
    for (size_t b = a + 1; b < groups.size(); ++b) {
      if (!builder->co_owners(builder->at(groups[a].front()), builder->at(groups[b].front()))) {
        apart.emplace_back(a, b);
      }
    }
  }
  const auto add = [&](std::vector<int> columns) {
    std::ranges::sort(columns);
    if (!excluded->insert(columns).second) return;
    Row row;
    for (const int column : columns) row.emplace_back(column, 1.0);
    builder->constraint(std::move(row), 0, 1);
  };
  if (groups.size() > 2 && apart.size() == groups.size() * (groups.size() - 1) / 2) {
    add(switches);
    return;
  }
  for (const auto& [a, b] : apart) add({switches[a], switches[b]});
}

// A repeated structure of like fields reads its keys from one side. The
// structure picks one side (one switch per side seen, exactly one on), and
// each field reading another side pays kSideCost. The side is not fixed in
// advance: the majority sets it.
void one_side_per_structure(const std::vector<std::vector<int>>& groups,
                            const std::map<int, std::vector<int>>& facing, Builder* builder) {
  for (const std::vector<int>& group : groups) {
    // Keyed by the side's name, so the sides come out in a fixed order.
    std::map<std::string_view, std::vector<int>> by_side;
    for (const int i : group) {
      const auto found = facing.find(i);
      if (found == facing.end()) continue;
      for (const int x : found->second) {
        by_side[side_name(*builder->at(x).side)].push_back(x);
      }
    }
    if (by_side.size() < 2) continue;
    std::map<std::string_view, int> switches;
    Row exactly_one;
    for (const auto& [side, columns] : by_side) {
      switches[side] = builder->add_column(0.0);
      exactly_one.emplace_back(switches[side], 1.0);
    }
    builder->constraint(std::move(exactly_one), 1, 1);
    for (const auto& [side, columns] : by_side) {
      for (const int x : columns) {
        const int off_side = builder->add_column(kSideCost);
        builder->constraint({{x, 1.0}, {switches[side], -1.0}, {off_side, -1.0}}, -kInfinity, 0);
      }
    }
  }
}

// The values whose every key faces them from the same side: a side that is
// printed, not chosen. A choice group's prompt is no key of its members.
std::vector<bool> read_from_one_side(const Builder& builder, int columns, size_t values) {
  std::vector<std::optional<Side>> side(values);
  std::vector<bool> keyed(values, false);
  std::vector<bool> several(values, false);
  for (int column = 0; column < columns; ++column) {
    const Candidate& candidate = builder.at(column);
    if (candidate.kind == Kind::kChoiceGroup) continue;
    for (const int i : candidate.members) {
      if (!candidate.side.has_value() || (keyed[i] && side[i] != candidate.side)) several[i] = true;
      side[i] = candidate.side;
      keyed[i] = true;
    }
  }
  for (size_t i = 0; i < values; ++i) keyed[i] = keyed[i] && !several[i];
  return keyed;
}

}  // namespace

std::vector<int> active_candidates(const std::vector<const Candidate*>& proposed) {
  std::vector<int> active;
  for (size_t i = 0; i < proposed.size(); ++i) {
    const Candidate& c = *proposed[i];
    const double limit = c.kind == Kind::kChoiceGroup
                             ? 0.0
                             : kNullCost * static_cast<double>(c.members.size());
    if (c.cost() < limit) active.push_back(static_cast<int>(i));
  }
  return active;
}

Program build_program(const std::vector<int>& active,
                      const std::vector<const Candidate*>& proposed,
                      const std::vector<Value>& values, const std::vector<KeyText>& key_texts,
                      double h, const std::vector<bool>& taken, const ProgramRules& rules) {
  Builder builder(active, proposed, values, key_texts, h, rules);
  const int columns = static_cast<int>(active.size());
  std::map<int, Row> owners;
  OrderedRows prompts;
  OrderedRows spans;
  std::map<std::vector<int>, int> group_switches;
  std::set<std::vector<int>> excluded;
  for (int column = 0; column < columns; ++column) {
    const Candidate& candidate = builder.at(column);
    for (const int i : candidate.members) {
      (candidate.kind == Kind::kChoiceGroup ? prompts[i] : owners[i]).emplace_back(column, 1.0);
    }
    for (const int atom : key_texts[candidate.key].atoms.iteration()) {
      spans[atom].emplace_back(column, 1.0);
    }
  }
  for (size_t i = 0; i < values.size(); ++i) {
    if (!values[i].scope.eligible()) continue;
    Row& row = owners[static_cast<int>(i)];
    // A checkbox keyed by its block has no blank option: its block's text
    // is its only key.
    if (!taken[i]) row.emplace_back(builder.add_column(kNullCost), 1.0);
    builder.constraint(row, 1, 1);
  }
  for (const Row& row : prompts.rows()) builder.constraint(row, 0, 1);
  // Each text atom keys one line of sibling values, so each shareable group
  // gets one switch. A row's flags and amounts form two lines under the same
  // key; any other pair of groups excludes each other.
  for (const Row& users : spans.rows()) {
    std::vector<int> sorted_columns;
    for (const auto& [column, unused] : users) sorted_columns.push_back(column);
    std::ranges::sort(sorted_columns);
    const std::vector<std::vector<int>> groups = builder.share_groups(sorted_columns);
    std::vector<int> switches;
    for (const std::vector<int>& group : groups) {
      if (group.size() == 1) {
        switches.push_back(group.front());
        continue;
      }
      if (!rules.compact) {
        switches.push_back(builder.add_column(0.0));
        for (const int column : group) {
          builder.constraint({{column, 1.0}, {switches.back(), -1.0}}, -kInfinity, 0);
        }
        continue;
      }
      // A group that shares the lines of a key shares all of them: one
      // switch serves every line.
      const auto [found, added] = group_switches.try_emplace(group, 0);
      if (added) {
        found->second = builder.add_column(0.0);
        for (const int column : group) {
          builder.constraint({{column, 1.0}, {found->second, -1.0}}, -kInfinity, 0);
        }
      }
      switches.push_back(found->second);
    }
    if (rules.compact) {
      exclude(groups, switches, &builder, &excluded);
      continue;
    }
    for (size_t a = 0; a < groups.size(); ++a) {
      for (size_t b = a + 1; b < groups.size(); ++b) {
        if (!builder.co_owners(builder.at(groups[a].front()), builder.at(groups[b].front()))) {
          builder.constraint({{switches[a], 1.0}, {switches[b], 1.0}}, 0, 1);
        }
      }
    }
  }
  for (const PenalizedPair& pair : penalized_pairs(active, proposed, values, key_texts, h)) {
    const int auxiliary = builder.add_column(pair.penalty);
    builder.constraint({{pair.a, 1.0}, {pair.b, 1.0}, {auxiliary, -1.0}}, -kInfinity, 1);
    builder.constraint({{auxiliary, 1.0}, {pair.a, -1.0}}, -kInfinity, 0);
    builder.constraint({{auxiliary, 1.0}, {pair.b, -1.0}}, -kInfinity, 0);
  }
  // Aligned like-sized neighbours in the native order usually read their
  // keys from the same side: a soft cost, never a rule. It stays below any
  // cell or alignment difference, so it only settles close calls.
  std::map<int, std::vector<int>> facing;
  for (int column = 0; column < columns; ++column) {
    const Candidate& candidate = builder.at(column);
    if (candidate.side.has_value()) facing[candidate.members.front()].push_back(column);
  }
  const std::vector<bool> printed =
      rules.printed_sides ? read_from_one_side(builder, columns, values.size())
                    : std::vector<bool>(values.size(), false);
  for (size_t i = 0; i + 1 < values.size(); ++i) {
    if (printed[i] && printed[i + 1]) continue;
    if (!(siblings(values[i], values[i + 1], Side::kLeft) ||
          siblings(values[i], values[i + 1], Side::kUp))) {
      continue;
    }
    const auto first = facing.find(static_cast<int>(i));
    const auto second = facing.find(static_cast<int>(i + 1));
    if (first == facing.end() || second == facing.end()) continue;
    for (const int x : first->second) {
      for (const int y : second->second) {
        if (builder.at(x).side != builder.at(y).side) {
          const int differs = builder.add_column(0.5);
          builder.constraint({{x, 1.0}, {y, 1.0}, {differs, -1.0}}, -kInfinity, 1);
        }
      }
    }
  }
  one_side_per_structure(structures(values, key_texts, proposed, kNullCost), facing, &builder);
  return builder.take();
}

}  // namespace grparse::form_keying
