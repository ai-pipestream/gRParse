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
                                          std::vector<KeyText>* key_texts) {
  const std::vector<Rule> rules = rules_of(rule_boxes);
  // The tables detected along their printed columns.
  std::map<int, bool> sound;
  // The cells whose own text the free-form search can still choose from.
  std::set<Scope> searched;
  for (const KeyText& key_text : *key_texts) searched.insert(key_text.scope);
  std::vector<Candidate> fields;
  // key_texts index of a head cell's text, by (table, cell).
  std::map<std::pair<int, int>, int> key_index;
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
    const std::optional<int> head = head_of(slot, cells);
    if (!head.has_value()) continue;
    const auto [found, inserted] =
        key_index.try_emplace({slot.table, *head}, static_cast<int>(key_texts->size()));
    if (inserted) {
      const TableCell& cell = cells[static_cast<size_t>(*head)];
      KeyText key_text;
      key_text.text = single_spaced(cell.text);
      key_text.box = *cell.box;
      key_text.scope = {slot.table, std::nullopt};
      key_texts->push_back(std::move(key_text));
    }
    Candidate field;
    field.members = {i};
    field.key = found->second;
    field.kind = Kind::kTableCell;
    fields.push_back(std::move(field));
  }
  return fields;
}

}  // namespace grparse::form_keying
