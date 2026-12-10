#include "form_keying_fold.h"

#include <optional>

#include "document_tree_edit.h"
#include "form_keying/geometry.h"
#include "form_keying/text.h"
#include "grparse/document_assembly.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace fk = form_keying;

// The texts a cell's field items show: their keys and their text values.
std::set<std::string> shown_texts(const PageFold& fold, const fk::CellFields& cell) {
  std::set<std::string> shown;
  for (const int at : cell.units) {
    const fk::Unit& unit = fold.plan.units[static_cast<size_t>(at)];
    shown.insert(unit.key < 0 ? std::string()
                              : fk::without_whitespace(
                                    fold.assignment.key_texts[static_cast<size_t>(unit.key)].text));
    for (const int value : unit.values) {
      const fk::Value& read = fold.assignment.values[static_cast<size_t>(value)];
      shown.insert(read.checkbox ? std::string() : fk::without_whitespace(read.text));
    }
  }
  return shown;
}

// The cell of the table's flat list that starts at the given grid position.
std::optional<int> cell_at(const docv1::TableData& data, int row, int column) {
  for (int at = 0; at < data.table_cells_size(); ++at) {
    const docv1::TableCell& cell = data.table_cells(at);
    if (cell.start_row_offset_idx() == row && cell.start_col_offset_idx() == column) return at;
  }
  return std::nullopt;
}

// The row grid repeats a cell at every position it spans: each copy of the
// cell that starts at (row, column) takes `updated`.
void mirror_in_grid(const docv1::TableCell& updated, docv1::TableData* data) {
  for (docv1::TableRow& row : *data->mutable_grid()) {
    for (docv1::TableCell& cell : *row.mutable_cells()) {
      if (cell.start_row_offset_idx() == updated.start_row_offset_idx() &&
          cell.start_col_offset_idx() == updated.start_col_offset_idx()) {
        cell = updated;
      }
    }
  }
}

// A cell the table structure has none for (an empty grid position): added
// to the flat list, and to the grid where the grid has the positions.
void add_cell(const docv1::TableCell& added, docv1::TableData* data) {
  *data->add_table_cells() = added;
  for (int row = added.start_row_offset_idx();
       row < added.end_row_offset_idx() && row < data->grid_size(); ++row) {
    docv1::TableRow* grid_row = data->mutable_grid(row);
    for (int column = added.start_col_offset_idx();
         column < added.end_col_offset_idx() && column < grid_row->cells_size(); ++column) {
      *grid_row->mutable_cells(column) = added;
    }
  }
}

void fold_cell(const PageFold& fold, const fk::CellFields& cell) {
  docv1::Document* document = fold.document;
  const std::string& table_ref = fold.read.refs[static_cast<size_t>(cell.table)];
  const int table_index = std::stoi(table_ref.substr(std::string_view("#/tables/").size()));
  const auto table = [&] { return document->mutable_tables(table_index); };

  std::vector<fk::Box> value_boxes;
  for (const int at : cell.units) {
    for (const int value : fold.plan.units[static_cast<size_t>(at)].values) {
      value_boxes.push_back(fold.assignment.values[static_cast<size_t>(value)].box);
    }
  }
  const docv1::BoundingBox values_box =
      document_box(fk::enclosing(value_boxes), fold.read.space);

  const std::optional<int> at =
      cell_at(table()->data(), cell.rows.first, cell.columns.first);
  // A cell that already points to content (a picture's group) takes the
  // fields into that content; any other cell points to the region itself.
  const bool rich = at.has_value() && table()->data().table_cells(*at).has_ref() &&
                    children_of(document, table()->data().table_cells(*at).ref().ref()) != nullptr;
  const std::string parent = rich ? table()->data().table_cells(*at).ref().ref() : table_ref;
  const std::string region_ref = add_field_region(parent, fold.engine, document);
  const int region_index = document->field_regions_size() - 1;
  add_prov(fold.page.page_number, values_box, 0,
           document->mutable_field_regions(region_index)->mutable_prov());
  children_of(document, parent)->Add()->set_ref(region_ref);

  if (at.has_value() && !rich) {
    // Printed cell text that is neither a key nor a value of the fields
    // stays, ahead of them.
    const docv1::TableCell existing = table()->data().table_cells(*at);
    if (!fk::strip(existing.text()).empty() &&
        !shown_texts(fold, cell).contains(fk::without_whitespace(existing.text()))) {
      const std::string text_ref = "#/texts/" + std::to_string(document->texts_size());
      auto* base = start_text(document->add_texts()->mutable_text()->mutable_base(), text_ref,
                              region_ref, docv1::DOC_ITEM_LABEL_TEXT, existing.text(),
                              fold.engine);
      if (existing.has_bbox()) {
        add_prov(fold.page.page_number, existing.bbox(),
                 static_cast<int32_t>(utf8_codepoint_count(existing.text())),
                 base->mutable_prov());
      }
      document->mutable_field_regions(region_index)->add_children()->set_ref(text_ref);
    }
  }
  for (const int unit : cell.units) {
    const std::string field_ref =
        add_unit_field(fold, fold.plan.units[static_cast<size_t>(unit)], region_ref);
    document->mutable_field_regions(region_index)->add_children()->set_ref(field_ref);
  }
  if (rich) return;
  docv1::TableData* data = table()->mutable_data();
  if (at.has_value()) {
    docv1::TableCell* existing = data->mutable_table_cells(*at);
    existing->mutable_ref()->set_ref(region_ref);
    mirror_in_grid(docv1::TableCell(*existing), data);
    return;
  }
  docv1::TableCell added;
  *added.mutable_bbox() = values_box;
  added.set_row_span(cell.rows.second - cell.rows.first);
  added.set_col_span(cell.columns.second - cell.columns.first);
  added.set_start_row_offset_idx(cell.rows.first);
  added.set_end_row_offset_idx(cell.rows.second);
  added.set_start_col_offset_idx(cell.columns.first);
  added.set_end_col_offset_idx(cell.columns.second);
  added.mutable_ref()->set_ref(region_ref);
  add_cell(added, data);
}

}  // namespace

void fold_table_cells(const PageFold& fold) {
  for (const fk::CellFields& cell : fold.plan.table_cells) {
    if (cell.units.empty()) continue;
    const std::string& table_ref = fold.read.refs[static_cast<size_t>(cell.table)];
    if (!table_ref.starts_with("#/tables/")) continue;
    fold_cell(fold, cell);
  }
}

}  // namespace grparse::pdf_form
