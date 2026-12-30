// Text tables: the cell grid of an office table, and the tables that stand
// in its cells.

#include "grparse/office_fold/arena.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "grparse/document_assembly.h"

#include "grparse/office_fold/grid_cells.h"
#include "grparse/office_fold/run_text.h"
#include "grparse/office_fold/value_convert.h"

namespace grparse::office_fold {

void DocumentArena::name_formula(const std::string& name, const std::string& ref) {
  if (!name.empty()) formulas_by_name_[name] = ref;
}

std::string DocumentArena::loose_formula(const std::string& name) {
  const auto found = formulas_by_name_.find(name);
  if (found == formulas_by_name_.end()) return {};
  const docv1::TextItemBase* formula = text_by_ref(found->second);
  if (formula == nullptr || formula->parent().ref() != "#/body") return {};
  return found->second;
}

void DocumentArena::place_formula(const std::string& ref, const std::string& new_parent) {
  docv1::TextItemBase* formula = text_by_ref(ref);
  if (formula == nullptr) return;
  ChildRefs* children = document_.mutable_body()->mutable_children();
  for (int i = 0; i < children->size(); i++) {
    if (children->Get(i).ref() != ref) continue;
    children->DeleteSubrange(i, 1);
    break;
  }
  formula->mutable_parent()->set_ref(new_parent);
  link_child(new_parent, ref);
}

namespace {

// The runs of a cell with each formula that stands in a line written out
// where it stands, between dollar signs. `formulas` gets the ones written.
TextRuns with_formulas(TextRuns runs, DocumentArena& arena, std::vector<std::string>* formulas) {
  for (officev1::TextRun& run : runs) {
    if (!marks_object(run)) continue;
    const std::string ref = arena.loose_formula(run.anchored_object());
    if (ref.empty()) continue;
    const std::string text = "$" + arena.text_by_ref(ref)->text() + "$";
    run.set_char_length(clamp32(static_cast<long long>(utf8_codepoint_count(text))));
    run.set_text(text);
    run.clear_anchored_object();
    run.set_highlight_rgb(-1);
    formulas->push_back(ref);
  }
  return runs;
}

}  // namespace

void DocumentArena::fold_held_tables(const officev1::TableCellData& cell,
                                     const std::string& table_ref,
                                     docv1::TableCell* out) {
  if (cell.tables().empty() || table_ref.empty()) return;
  // One table is what the cell refers to. Several stand in a group, in
  // their order, and the cell refers to that.
  std::string parent = table_ref;
  if (cell.tables_size() > 1) {
    parent = add_group(table_ref, docv1::GROUP_LABEL_UNSPECIFIED, "cell",
                       docv1::CONTENT_LAYER_BODY)->self_ref();
    out->mutable_ref()->set_ref(parent);
  }
  for (const officev1::CellTable& held : cell.tables()) {
    std::string ref;
    docv1::TableItem* item = add_table(docv1::CONTENT_LAYER_BODY, parent, &ref);
    if (cell.tables_size() == 1) out->mutable_ref()->set_ref(ref);
    fold_table(held.table(), item, ref);
    report_gap_of(held.table(), "table", held.table().page_index(), ref);
    add_caret_prov(item->mutable_prov(), held.table().page_index(),
                   held.table().start(), held.table().end(), 0, 0);
  }
}

void DocumentArena::fill_cell_text(const officev1::TableCellData& cell,
                                   const std::string& table_ref,
                                   docv1::TableCell* out) {
  std::vector<std::string> formulas;
  TextRuns runs = cell_runs(cell);
  if (!table_ref.empty()) runs = with_formulas(std::move(runs), *this, &formulas);
  out->set_text(formulas.empty() ? cell.text() : concat_runs(runs));
  add_run_spans(runs, out->mutable_spans(), language_, "", 0, nullptr);
  // The formula is the table's now: its text is in the cell.
  for (const std::string& ref : formulas) place_formula(ref, table_ref);
}

void DocumentArena::fold_table(const officev1::TableData& table,
                               docv1::TableItem* item,
                               const std::string& table_ref) {
  docv1::TableData* data = item->mutable_data();
  data->set_num_rows(table.rows());
  data->set_num_cols(table.columns());
  for (const officev1::TableCellData& cell : table.cells()) {
    // A split or merged office cell has no base-grid position of its own,
    // but its name anchors at one; placing it there with its merge spans is
    // what makes a merged table structurally readable. Only a name that
    // anchors nowhere has nowhere to go.
    int row = cell.row();
    int column = cell.column();
    if ((row < 0 || column < 0)
        && !anchor_of_cell_name(cell.name(), &row, &column)) {
      row = -1;
      column = -1;
    }
    if (row < 0 || column < 0) {
      // Kept as a cell under its own name, outside the grid, so a table
      // consumer still sees its text.
      docv1::TableCell* unplaced = data->add_unplaced_cells();
      if (!cell.name().empty()) unplaced->set_source_name(cell.name());
      fill_cell_text(cell, table_ref, unplaced);
      fold_held_tables(cell, table_ref, unplaced);
      continue;
    }
    int row_span = std::max(1, cell.row_span());
    int col_span = std::max(1, cell.column_span());
    docv1::TableCell* out = data->add_table_cells();
    if (!cell.name().empty()) out->set_source_name(cell.name());
    out->set_start_row_offset_idx(row);
    out->set_end_row_offset_idx(row + row_span);
    out->set_start_col_offset_idx(column);
    out->set_end_col_offset_idx(column + col_span);
    out->set_row_span(row_span);
    out->set_col_span(col_span);
    fill_cell_text(cell, table_ref, out);
    fold_held_tables(cell, table_ref, out);
    if (!cell.line_rects().empty()) {
      docv1::BoundingBox box;
      if (cell_bbox(cell.line_rects(), &box)) *out->mutable_bbox() = box;
    }
  }
  fill_grid_from_cells(data);
}

}  // namespace grparse::office_fold
