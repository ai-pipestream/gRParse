#include "form_keying/plan.h"

#include <algorithm>
#include <optional>
#include <string>

#include "form_keying/geometry.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

bool is_text_block(Label label) {
  switch (label) {
    case Label::kText:
    case Label::kFootnote:
    case Label::kCaption:
    case Label::kCheckboxUnselected:
    case Label::kCheckboxSelected:
    case Label::kSectionHeader:
    case Label::kPageHeader:
    case Label::kPageFooter:
    case Label::kCode:
    case Label::kListItem:
    case Label::kFormula:
      return true;
    default:
      return false;
  }
}

// Paragraphs that can carry a field item in place.
bool can_host(Label label) {
  return label == Label::kText || label == Label::kListItem ||
         label == Label::kCheckboxSelected || label == Label::kCheckboxUnselected;
}

bool is_table(Label label) { return label == Label::kTable || label == Label::kDocumentIndex; }

std::set<int> printable(const Region& region) {
  std::set<int> cells;
  for (const TextCell& cell : region.cells) {
    if (!strip(cell.text).empty()) cells.insert(cell.index);
  }
  return cells;
}

// The page's regions by id, and what the steps below ask of them.
class Layout {
 public:
  explicit Layout(std::span<const Region> regions) {
    for (const Region& region : regions) by_id_.emplace(region.id, &region);
  }
  const Region* find(int id) const {
    const auto found = by_id_.find(id);
    return found == by_id_.end() ? nullptr : found->second;
  }
  // A region of the page itself, not a child of another.
  const Region* top(int id) const {
    const Region* region = find(id);
    return region != nullptr && !region->parent.has_value() ? region : nullptr;
  }
  const std::map<int, const Region*>& all() const { return by_id_; }

 private:
  std::map<int, const Region*> by_id_;
};

// Each atom's source cell (the least, when the layout put the cell in two
// regions), and the regions that share a cell with another: those stay in
// the body whatever becomes of their text.
struct Sources {
  std::map<int, CellRef> of;
  std::set<int> unsure;
};

Sources atom_sources(const Assignment& assignment) {
  Sources sources;
  for (const auto& [atom, found] : assignment.sources) {
    if (found.empty()) continue;
    sources.of.emplace(atom, *found.begin());
    std::set<int> regions;
    for (const CellRef& ref : found) regions.insert(ref.first);
    if (regions.size() > 1) sources.unsure.insert(regions.begin(), regions.end());
  }
  return sources;
}

std::vector<Unit> build_units(const Assignment& assignment) {
  std::vector<Unit> units;
  std::vector<bool> owned(assignment.values.size(), false);
  for (const int index : assignment.selected) {
    const Candidate& candidate = assignment.candidates[static_cast<size_t>(index)];
    // A shared prompt stays ordinary text; each option keeps its own key.
    if (candidate.kind == Kind::kChoiceGroup) continue;
    Unit unit;
    unit.key = candidate.key;
    unit.values = candidate.members;
    unit.hint = candidate.hint.value_or(-1);
    unit.consumes = !assignment.key_texts[static_cast<size_t>(candidate.key)].atoms.empty();
    for (const int member : candidate.members) owned[static_cast<size_t>(member)] = true;
    units.push_back(std::move(unit));
  }
  for (size_t m = 0; m < assignment.values.size(); ++m) {
    if (!owned[m]) units.push_back(Unit{.values = {static_cast<int>(m)}});
  }
  std::ranges::stable_sort(units, {}, [](const Unit& unit) {
    return *std::ranges::min_element(unit.values);
  });
  return units;
}

// The slot all of a unit's values share, if they do.
const TableSlot* shared_slot(const Unit& unit, const Assignment& assignment) {
  const TableSlot* shared = nullptr;
  for (const int member : unit.values) {
    const auto found = assignment.slots.find(member);
    if (found == assignment.slots.end()) return nullptr;
    if (shared != nullptr && !(*shared == found->second)) return nullptr;
    shared = &found->second;
  }
  return shared;
}

// Splits the units into those in table cells (grouped into plan->table_cells)
// and the rest, returned.
std::vector<int> place_in_cells(const Assignment& assignment, Plan* plan) {
  std::vector<int> rest;
  for (size_t k = 0; k < plan->units.size(); ++k) {
    Unit& unit = plan->units[k];
    const TableSlot* slot = shared_slot(unit, assignment);
    if (slot == nullptr) {
      rest.push_back(static_cast<int>(k));
      continue;
    }
    // A key read from the page's text loses its hint in a table cell. A key
    // that is the text of a cell keeps one: it is the label of the field's
    // row with the head of its column (AssignOptions::row_labels).
    if (unit.consumes) unit.hint = -1;
    auto cell = std::ranges::find_if(plan->table_cells, [slot](const CellFields& fields) {
      return fields.table == slot->table && fields.rows == slot->rows &&
             fields.columns == slot->columns;
    });
    if (cell == plan->table_cells.end()) {
      plan->table_cells.push_back({slot->table, slot->rows, slot->columns, {}});
      cell = plan->table_cells.end() - 1;
    }
    cell->units.push_back(static_cast<int>(k));
  }
  // Table by table, tables in the order their first cell came up.
  std::vector<int> tables;
  for (const CellFields& fields : plan->table_cells) {
    if (std::ranges::find(tables, fields.table) == tables.end()) tables.push_back(fields.table);
  }
  std::ranges::stable_sort(plan->table_cells, {}, [&tables](const CellFields& fields) {
    return std::ranges::find(tables, fields.table) - tables.begin();
  });
  return rest;
}

// The paragraph a unit lives in, when its key is that whole paragraph and
// nothing else uses the paragraph.
void find_hosts(const std::vector<int>& rest, const Assignment& assignment, const Sources& sources,
                const Layout& layout, Plan* plan) {
  const auto atoms_of = [&](int k) -> std::vector<int> {
    const Unit& unit = plan->units[static_cast<size_t>(k)];
    if (!unit.consumes) return {};
    return assignment.key_texts[static_cast<size_t>(unit.key)].atoms.sorted();
  };
  std::map<int, std::set<int>> users;
  for (const int k : rest) {
    for (const int atom : atoms_of(k)) users[sources.of.at(atom).first].insert(k);
  }
  for (const int k : rest) {
    const std::vector<int> atoms = atoms_of(k);
    if (atoms.empty()) continue;
    std::set<int> regions;
    std::set<int> cells;
    for (const int atom : atoms) {
      regions.insert(sources.of.at(atom).first);
      cells.insert(sources.of.at(atom).second);
    }
    if (regions.size() != 1) continue;
    const int id = *regions.begin();
    const Region* host = layout.top(id);
    if (host == nullptr || sources.unsure.contains(id) || !can_host(host->label) ||
        users[id] != std::set<int>{k} || cells != printable(*host)) {
      continue;
    }
    const Unit& unit = plan->units[static_cast<size_t>(k)];
    const bool holds_all = std::ranges::all_of(unit.values, [&](int member) {
      return intersection_over_self(assignment.values[static_cast<size_t>(member)].box,
                                    host->box) >= kWidgetCoverage;
    });
    if (!holds_all) continue;
    plan->inline_items.emplace_back(id, k);
    plan->hosts.insert(id);
  }
}

// The form region a widget box belongs to: the one covering most of it,
// then the smaller, then the lower id.
const Region* matching_form(const Box& box, const std::vector<const Region*>& forms) {
  const Region* best = nullptr;
  double best_cover = 0.0;
  for (const Region* form : forms) {
    const double cover = intersection_over_self(box, form->box);
    if (cover < kWidgetCoverage) continue;
    const bool better =
        best == nullptr || cover > best_cover ||
        (cover == best_cover && (form->box.area() < best->box.area() ||
                                 (form->box.area() == best->box.area() && form->id < best->id)));
    if (better) {
      best = form;
      best_cover = cover;
    }
  }
  return best;
}

void place_in_forms(const std::vector<int>& rest, const Assignment& assignment,
                    const Layout& layout, Plan* plan) {
  std::vector<const Region*> forms;
  for (const auto& [id, region] : layout.all()) {
    if (!region->parent.has_value() && region->label == Label::kForm) forms.push_back(region);
  }
  std::set<int> hosted;
  for (const auto& [region, unit] : plan->inline_items) hosted.insert(unit);
  for (const int k : rest) {
    if (hosted.contains(k)) continue;
    const Unit& unit = plan->units[static_cast<size_t>(k)];
    const int first = *std::ranges::min_element(unit.values);
    const Region* form = matching_form(assignment.values[static_cast<size_t>(first)].box, forms);
    if (form == nullptr) {
      plan->loose_items.push_back(k);
      continue;
    }
    auto group = std::ranges::find(plan->form_items, form->id,
                                   &std::pair<int, std::vector<int>>::first);
    if (group == plan->form_items.end()) {
      plan->form_items.emplace_back(form->id, std::vector<int>{});
      group = plan->form_items.end() - 1;
    }
    group->second.push_back(k);
  }
}

// Which regions leave the body, wholly or in part, because their text became
// keys. In a region that gives a key, a cell that only paints a widget's
// value counts as used too, so no paragraph is left holding just values.
void consume_text(const Assignment& assignment, const Sources& sources, const Layout& layout,
                  Plan* plan) {
  std::set<int> keep = sources.unsure;
  keep.insert(plan->hosts.begin(), plan->hosts.end());
  for (const auto& [id, region] : layout.all()) {
    if (!region->parent.has_value()) continue;
    const Region* parent = layout.find(*region->parent);
    if (parent != nullptr && is_table(parent->label)) keep.insert(id);
  }
  std::map<int, std::set<int>> used;
  for (const Unit& unit : plan->units) {
    if (!unit.consumes) continue;
    for (const int atom : assignment.key_texts[static_cast<size_t>(unit.key)].atoms.sorted()) {
      const CellRef& source = sources.of.at(atom);
      used[source.first].insert(source.second);
    }
  }
  for (auto& [id, cells] : used) {
    if (keep.contains(id)) continue;
    const Region* region = layout.find(id);
    if (region == nullptr) continue;
    for (const TextCell& cell : region->cells) {
      if (assignment.painted_cells.contains({id, cell.index})) cells.insert(cell.index);
    }
    if (std::ranges::includes(cells, printable(*region))) {
      plan->dropped.insert(id);
    } else {
      plan->trimmed.emplace(id, cells);
    }
  }
}

// Text regions that repeat a widget's value inside the widget, judged on
// what the steps above leave of each region.
void find_duplicates(const Assignment& assignment, const Layout& layout, Plan* plan) {
  std::map<std::string, std::vector<Box>> by_text;
  for (const Value& value : assignment.values) {
    if (value.checkbox) continue;
    std::string text = without_whitespace(value.text);
    if (!text.empty()) by_text[std::move(text)].push_back(value.box);
  }
  if (by_text.empty()) return;
  for (const auto& [id, region] : layout.all()) {
    if (region->parent.has_value() || plan->dropped.contains(id) || plan->hosts.contains(id) ||
        !is_text_block(region->label)) {
      continue;
    }
    const auto trimmed = plan->trimmed.find(id);
    const std::set<int>* gone = trimmed == plan->trimmed.end() ? nullptr : &trimmed->second;
    std::string joined;
    std::vector<Box> left;
    for (const TextCell& cell : region->cells) {
      if (gone != nullptr && gone->contains(cell.index)) continue;
      left.push_back(cell.box);
      if (strip(cell.text).empty()) continue;
      if (!joined.empty()) joined += ' ';
      joined += cell.text;
    }
    const auto widgets = by_text.find(without_whitespace(joined));
    if (widgets == by_text.end()) continue;
    const Box box = gone != nullptr && !gone->empty() && !left.empty() ? enclosing(left) : region->box;
    const bool inside = std::ranges::any_of(widgets->second, [&box](const Box& widget) {
      return intersection_over_self(box, widget) > kDuplicateContainment;
    });
    if (inside) plan->duplicates.insert(id);
  }
}

}  // namespace

Plan plan(const Assignment& assignment, std::span<const Region> regions) {
  const Layout layout(regions);
  const Sources sources = atom_sources(assignment);
  Plan result;
  result.units = build_units(assignment);
  const std::vector<int> rest = place_in_cells(assignment, &result);
  find_hosts(rest, assignment, sources, layout, &result);
  place_in_forms(rest, assignment, layout, &result);
  consume_text(assignment, sources, layout, &result);
  find_duplicates(assignment, layout, &result);
  return result;
}

}  // namespace grparse::form_keying
