#include "form_keying/tables.h"

#include <algorithm>
#include <set>
#include <tuple>

#include "form_keying/candidates.h"
#include "form_keying/geometry.h"
#include "form_keying/rules.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

using Bands = std::map<int, std::pair<double, double>>;

// One table's detected cells that have a box, and the keys made from them.
struct Grid {
  int table_id = 0;
  std::vector<const TableCell*> cells;
  // key_texts index of a cell's text, once a value used it as its key.
  std::map<int, int> key_index;

  // The cells covering a grid position.
  std::vector<int> at(int row, int column) const {
    std::vector<int> found;
    for (size_t k = 0; k < cells.size(); ++k) {
      const TableCell& cell = *cells[k];
      if (cell.start_row <= row && row < cell.end_row && cell.start_col <= column &&
          column < cell.end_col) {
        found.push_back(static_cast<int>(k));
      }
    }
    return found;
  }

  int key_of(int k, std::vector<KeyText>* key_texts) {
    const auto [found, inserted] = key_index.try_emplace(k, static_cast<int>(key_texts->size()));
    if (inserted) {
      KeyText key_text;
      key_text.text = single_spaced(cells[k]->text);
      key_text.box = *cells[k]->box;
      key_text.scope = {table_id, std::nullopt};
      key_texts->push_back(std::move(key_text));
    }
    return found->second;
  }
};

}  // namespace

TableFields table_fields(std::span<const Region> regions, const TableCells& table_cells,
                         std::span<const Box> rule_boxes, const std::vector<Value>& values,
                         std::vector<KeyText>* key_texts) {
  TableFields result;
  const std::vector<Rule> rules = rules_of(rule_boxes);
  std::map<int, Box> frames;
  for (const Region& region : regions) frames[region.id] = region.box;
  for (const auto& [table_id, detected] : table_cells) {
    std::vector<int> members;
    for (size_t i = 0; i < values.size(); ++i) {
      const Value& v = values[i];
      if (v.scope.table != table_id) continue;
      if (v.scope.cell.has_value()) {
        const TableCell& cell = detected[*v.scope.cell];
        result.slots[static_cast<int>(i)] = {table_id,
                                             {cell.start_row, cell.end_row},
                                             {cell.start_col, cell.end_col},
                                             std::nullopt};
      } else {
        members.push_back(static_cast<int>(i));
      }
    }
    Grid grid;
    grid.table_id = table_id;
    std::map<int, std::vector<Box>> rows;
    std::map<int, std::vector<Box>> columns;
    int grid_rows = 0;
    int grid_columns = 0;
    for (const TableCell& cell : detected) {
      grid_rows = std::max(grid_rows, cell.end_row);
      grid_columns = std::max(grid_columns, cell.end_col);
      if (!cell.box.has_value()) continue;
      grid.cells.push_back(&cell);
      if (cell.end_row - cell.start_row == 1) rows[cell.start_row].push_back(*cell.box);
      if (cell.end_col - cell.start_col == 1) columns[cell.start_col].push_back(*cell.box);
    }
    if (members.empty() || rows.empty() || columns.empty()) continue;
    Bands row_bands;
    for (const auto& [r, boxes] : rows) {
      const Box all = enclosing(boxes);
      row_bands[r] = {all.t, all.b};
    }
    Bands column_bands;
    for (const auto& [c, boxes] : columns) {
      const Box all = enclosing(boxes);
      column_bands[c] = {all.l, all.r};
    }
    const auto frame = frames.find(table_id);

    for (const int i : members) {
      const Box& box = values[i].box;
      int row = band_index(box.t, box.b, row_bands);
      int column = band_index(box.l, box.r, column_bands);
      const std::optional<Box> printed = rules.empty() || frame == frames.end()
                                             ? std::nullopt
                                             : printed_cell(box, rules, frame->second);
      bool by_print = false;
      bool lost_column = false;
      if (printed.has_value()) {
        // The detected cells with text that the printed cell holds.
        std::vector<int> held;
        for (size_t k = 0; k < grid.cells.size(); ++k) {
          if (!strip(grid.cells[k]->text).empty() &&
              intersection_over_self(*grid.cells[k]->box, *printed) >= 0.5) {
            held.push_back(static_cast<int>(k));
          }
        }
        const std::vector<int> home = grid.at(row, column);
        const bool shares_home = std::ranges::any_of(
            held, [&](int k) { return std::ranges::find(home, k) != home.end(); });
        if (!held.empty() && !shares_home) {
          // The value moves to the cell of the text in its printed cell:
          // lettered text first, then the nearest.
          const auto rank = [&](int k) {
            return std::tuple(!lettered(grid.cells[k]->text), gap(*grid.cells[k]->box, box), k);
          };
          const int k = *std::ranges::min_element(
              held, [&](int a, int b) { return rank(a) < rank(b); });
          row = grid.cells[k]->start_row;
          column = grid.cells[k]->start_col;
          by_print = true;
        } else if (held.empty()) {
          // No text in the printed cell and it misses the band of the
          // value's column: the detected grid lost that column.
          lost_column = std::ranges::none_of(
              columns[column], [&](const Box& b) { return x_overlap(*printed, b) > 0; });
        }
      }
      const std::vector<int> home = grid.at(row, column);
      std::optional<int> own;
      const std::string value_text = without_whitespace(values[i].text);
      for (const int k : home) {
        if (lettered(grid.cells[k]->text) &&
            without_whitespace(grid.cells[k]->text) != value_text) {
          own = k;
          break;
        }
      }
      // A cell found through its printed text needs no band check; the
      // text's column may be one no single-span cell lies in.
      const bool placed =
          by_print ||
          ((span_overlap(box.t, box.b, row_bands.at(row).first, row_bands.at(row).second) > 0 ||
            static_cast<int>(row_bands.size()) == grid_rows) &&
           (span_overlap(box.l, box.r, column_bands.at(column).first,
                         column_bands.at(column).second) > 0 ||
            static_cast<int>(column_bands.size()) == grid_columns));
      if (!placed || lost_column) continue;
      TableSlot slot{table_id, {row, row + 1}, {column, column + 1}, std::nullopt};
      if (!home.empty()) {
        const TableCell& spans = *grid.cells[own.value_or(home.front())];
        slot.rows = {spans.start_row, spans.end_row};
        slot.columns = {spans.start_col, spans.end_col};
      }
      if (own.has_value()) {
        slot.key = grid.key_of(*own, key_texts);
        Candidate field;
        field.members = {i};
        field.key = *slot.key;
        field.kind = Kind::kTableCell;
        result.fields.push_back(std::move(field));
      }
      result.slots[i] = slot;
    }
  }
  return result;
}

const Candidate* line_head(const std::vector<int>& members, int key, Side first, Side second,
                           const std::vector<const Candidate*>& proposed,
                           const std::vector<Value>& values, double null_cost) {
  const Value& value = values[members.front()];
  // min over (cost, key) of the aligned keys that a sibling along that
  // line sees too.
  const Candidate* best = nullptr;
  double best_cost = 0.0;
  for (const Candidate* o : proposed) {
    if (o->members != members || !(o->side == first || o->side == second) ||
        o->features.get("misaligned") != 0.0 || o->key == key) {
      continue;
    }
    const double cost = o->cost();
    if (!(cost < null_cost)) continue;
    const bool heads_a_line = std::ranges::any_of(proposed, [&](const Candidate* other) {
      return other->key == o->key && other->side == o->side && other->members != members &&
             siblings(values[other->members.front()], value, *o->side);
    });
    if (!heads_a_line) continue;
    if (best == nullptr || std::pair(cost, o->key) < std::pair(best_cost, best->key)) {
      best = o;
      best_cost = cost;
    }
  }
  return best;
}

void add_hints(const std::vector<Candidate*>& chosen,
               const std::vector<const Candidate*>& proposed, const std::vector<Value>& values,
               double null_cost) {
  // A value with like-sized siblings in both its row and its column sits
  // in a grid.
  std::set<int> grid;
  for (size_t i = 0; i < values.size(); ++i) {
    bool in_row = false;
    bool in_column = false;
    for (size_t u = 0; u < values.size() && !(in_row && in_column); ++u) {
      if (u == i) continue;
      in_row = in_row || siblings(values[i], values[u], Side::kLeft);
      in_column = in_column || siblings(values[i], values[u], Side::kUp);
    }
    if (in_row && in_column) grid.insert(static_cast<int>(i));
  }
  for (Candidate* c : chosen) {
    if (!c->side.has_value() || !grid.contains(c->members.front())) continue;
    const bool along_row = *c->side == Side::kLeft || *c->side == Side::kRight;
    const Candidate* best =
        line_head(c->members, c->key, along_row ? Side::kUp : Side::kLeft,
                  along_row ? Side::kDown : Side::kRight, proposed, values, null_cost);
    if (best != nullptr) c->hint = best->key;
  }
}

}  // namespace grparse::form_keying
