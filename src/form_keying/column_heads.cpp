#include "form_keying/column_heads.h"

#include <optional>
#include <set>
#include <utility>

#include "form_keying/rules.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

// The position in `cells` of the head of the column that `slot` starts in.
std::optional<int> head_of(const TableSlot& slot, const std::vector<TableCell>& cells) {
  std::optional<int> head;
  for (size_t k = 0; k < cells.size(); ++k) {
    const TableCell& cell = cells[k];
    if (!cell.box.has_value() || !lettered(cell.text) || cell.end_row > slot.rows.first ||
        cell.start_col > slot.columns.first || slot.columns.first >= cell.end_col) {
      continue;
    }
    if (!head.has_value() || std::pair(cell.end_row, cell.start_row) >
                                 std::pair(cells[*head].end_row, cells[*head].start_row)) {
      head = static_cast<int>(k);
    }
  }
  return head;
}

// The position in `cells` of the label of the rows of `slot`: the one cell
// with lettered text that lies within those rows and ends at or before the
// slot's first column. A cell that reaches into other rows is not of this
// row; two cells of this row before the slot are entries, not its label.
std::optional<int> row_label_of(const TableSlot& slot, const std::vector<TableCell>& cells) {
  std::optional<int> label;
  for (size_t k = 0; k < cells.size(); ++k) {
    const TableCell& cell = cells[k];
    if (!cell.box.has_value() || !lettered(cell.text) || cell.start_row < slot.rows.first ||
        cell.end_row > slot.rows.second || cell.end_col > slot.columns.first) {
      continue;
    }
    if (label.has_value()) return std::nullopt;
    label = static_cast<int>(k);
  }
  return label;
}

// Whether a printed vertical rule runs through a cell with lettered text.
bool crosses_printed_columns(const std::vector<TableCell>& cells, std::span<const Rule> rules) {
  for (const TableCell& cell : cells) {
    if (!cell.box.has_value() || !lettered(cell.text)) continue;
    const double middle = (cell.box->t + cell.box->b) / 2;
    for (const Rule& rule : rules) {
      if (!rule.horizontal && rule.start <= middle && middle <= rule.end &&
          cell.box->l + kRuleInside < rule.at && rule.at < cell.box->r - kRuleInside) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

std::vector<Candidate> column_head_fields(const TableCells& table_cells,
                                          std::span<const Box> rule_boxes,
                                          const std::vector<Value>& values,
                                          const std::map<int, TableSlot>& slots,
                                          bool row_labels, std::vector<KeyText>* key_texts) {
  const std::vector<Rule> rules = rules_of(rule_boxes);
  // key_texts index of a head or label cell's text, by (table, cell).
  std::map<std::pair<int, int>, int> key_index;
  // The key_texts index of a cell's text, added the first time it is used.
  const auto text_of = [&](int table, int k, const std::vector<TableCell>& cells) {
    const auto [found, inserted] =
        key_index.try_emplace({table, k}, static_cast<int>(key_texts->size()));
    if (inserted) {
      const TableCell& cell = cells[static_cast<size_t>(k)];
      KeyText key_text;
      key_text.text = single_spaced(cell.text);
      key_text.box = *cell.box;
      key_text.scope = {table, std::nullopt};
      key_texts->push_back(std::move(key_text));
    }
    return found->second;
  };
  // The tables detected along their printed columns.
  std::map<int, bool> sound;
  // The cells whose own text the free-form search can still choose from.
  std::set<Scope> searched;
  for (const KeyText& key_text : *key_texts) searched.insert(key_text.scope);
  std::vector<Candidate> fields;
  for (const auto& [i, slot] : slots) {
    const auto table = table_cells.find(slot.table);
    if (slot.key.has_value() || table == table_cells.end()) continue;
    const std::vector<TableCell>& cells = table->second;
    const auto known = sound.find(slot.table);
    const bool usable = known != sound.end()
                            ? known->second
                            : sound.emplace(slot.table, !crosses_printed_columns(cells, rules))
                                  .first->second;
    if (!usable) continue;
    const Value& value = values[static_cast<size_t>(i)];
    if (value.scope.cell.has_value() &&
        (lettered(cells[static_cast<size_t>(*value.scope.cell)].text) ||
         searched.contains(value.scope))) {
      continue;
    }
    const int head = head_of(slot, cells).value_or(-1);
    const int label = row_labels ? row_label_of(slot, cells).value_or(-1) : -1;
    if (head < 0 && label < 0) continue;
    Candidate field;
    field.members = {i};
    field.key = text_of(slot.table, label >= 0 ? label : head, cells);
    if (label >= 0 && head >= 0 && head != label) field.hint = text_of(slot.table, head, cells);
    field.kind = Kind::kTableCell;
    fields.push_back(std::move(field));
  }
  return fields;
}

}  // namespace grparse::form_keying
