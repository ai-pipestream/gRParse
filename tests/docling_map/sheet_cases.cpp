// The sheets of a workbook, its own file or one embedded in a document.

#include "cases.h"
#include "common.h"

#include <string>
#include <utility>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docling_map_test {

void verify_sheet_rows_fold_into_the_sheet_table() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse sheet_event;
  officev1::Sheet* sheet = sheet_event.mutable_sheet();
  sheet->set_index(0);
  sheet->set_name("Data");
  sheet->set_visible(true);
  sheet->set_tab_color_rgb(-1);
  sheet->set_used_end_row(1);
  sheet->set_used_end_column(1);
  mapper.consume(sheet_event);

  officev1::StreamPagesResponse row_event;
  officev1::SheetRow* row = row_event.mutable_sheet_row();
  row->set_sheet_index(0);
  row->set_row(1);
  officev1::SheetCell* value_cell = row->add_cells();
  value_cell->set_column(0);
  value_cell->set_type(officev1::SHEET_CELL_TYPE_VALUE);
  value_cell->set_number(42.5);
  value_cell->set_display("42.5");
  officev1::SheetCell* formula_cell = row->add_cells();
  formula_cell->set_column(1);
  formula_cell->set_type(officev1::SHEET_CELL_TYPE_FORMULA);
  formula_cell->set_formula("=A2*2");
  formula_cell->set_number(85.0);
  formula_cell->set_display("85");
  mapper.consume(row_event);

  const docv1::Document& document = mapper.document();
  require(document.groups_size() == 1 &&
              document.groups(0).label() == docv1::GROUP_LABEL_SHEET &&
              document.groups(0).name() == "Data",
          "a sheet becomes a named sheet group");
  require(document.tables_size() == 1, "the sheet's grid is one table");
  const docv1::TableItem& table = document.tables(0);
  require(table.parent().ref() == document.groups(0).self_ref(),
          "the sheet table parents under the sheet group");
  require(table.data().num_rows() == 2 && table.data().num_cols() == 2,
          "used bounds size the sheet grid");
  require(table.data().table_cells_size() == 2 &&
              table.data().table_cells(0).text() == "42.5",
          "sheet cells keep their display text");
  require(table.data().table_cells(0).value().number() == 42.5,
          "a numeric cell carries its number on the cell");
  require(table.data().table_cells(1).value().formula() == "=A2*2",
          "a formula cell carries its expression on the cell");
  require(table.meta().custom_fields().count("A2") == 0,
          "no A1-keyed side map beside the grid");
  require(grparse::docling_integrity_errors(document).empty(),
          "sheet mapping stays well formed");
}

void verify_row_for_unknown_sheet_is_dropped() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse row_event;
  officev1::SheetRow* row = row_event.mutable_sheet_row();
  row->set_sheet_index(7);
  row->set_row(0);
  row->add_cells()->set_display("orphan");
  mapper.consume(row_event);
  require(mapper.document().tables_size() == 0,
          "a row for a never-announced sheet maps to nothing");
}

void verify_hidden_sheet_maps_to_invisible_layer() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  officev1::Sheet* sheet = event.mutable_sheet();
  sheet->set_index(0);
  sheet->set_name("Hidden");
  sheet->set_visible(false);
  mapper.consume(event);
  const docv1::Document& document = mapper.document();
  require(document.groups(0).content_layer() == docv1::CONTENT_LAYER_INVISIBLE,
          "hidden sheets land on the invisible layer");
  require(document.tables(0).content_layer() == docv1::CONTENT_LAYER_INVISIBLE,
          "the hidden sheet's table inherits the layer");
  require(!document.groups(0).sheet().visible(),
          "visibility is a typed sheet attribute on the group");
}

void verify_sheet_header_rows_are_marked() {
  grparse::DoclingMapper mapper;
  mapper.consume(spreadsheet_info_event());
  // Sheet 0: a merged title above a header row above quantities.
  mapper.consume(sheet_event(0, "Report", 3, 2));
  officev1::StreamPagesResponse title = row_event(0, 0);
  officev1::SheetCell* merged = text_cell(title.mutable_sheet_row(), 0, "Quarterly totals");
  merged->set_merged_columns(3);
  mapper.consume(title);
  officev1::StreamPagesResponse header = row_event(0, 1);
  text_cell(header.mutable_sheet_row(), 0, "Item");
  text_cell(header.mutable_sheet_row(), 1, "Units");
  text_cell(header.mutable_sheet_row(), 2, "Price");
  mapper.consume(header);
  officev1::StreamPagesResponse widget = row_event(0, 2);
  text_cell(widget.mutable_sheet_row(), 0, "Widget");
  number_cell(widget.mutable_sheet_row(), 1, 10);
  number_cell(widget.mutable_sheet_row(), 2, 2.5);
  mapper.consume(widget);
  officev1::StreamPagesResponse bundle = row_event(0, 3);
  officev1::SheetCell* tall = text_cell(bundle.mutable_sheet_row(), 0, "Bundle");
  tall->set_merged_rows(2);
  number_cell(bundle.mutable_sheet_row(), 1, 1);
  mapper.consume(bundle);
  // Sheet 1: all text, nothing numeric below: no header claimed.
  mapper.consume(sheet_event(1, "Notes", 1, 1));
  officev1::StreamPagesResponse first = row_event(1, 0);
  text_cell(first.mutable_sheet_row(), 0, "alpha");
  text_cell(first.mutable_sheet_row(), 1, "beta");
  mapper.consume(first);
  officev1::StreamPagesResponse second = row_event(1, 1);
  text_cell(second.mutable_sheet_row(), 0, "gamma");
  text_cell(second.mutable_sheet_row(), 1, "delta");
  mapper.consume(second);
  // Sheet 2: a database range declares its header outright, even over
  // text-only rows.
  officev1::StreamPagesResponse database;
  officev1::SheetDatabaseRange* range = database.mutable_sheet_database_range();
  range->set_name("Names");
  range->set_sheet_index(2);
  range->set_contains_header(true);
  range->mutable_range()->set_start_row(0);
  range->mutable_range()->set_start_column(0);
  range->mutable_range()->set_end_row(1);
  range->mutable_range()->set_end_column(1);
  mapper.consume(database);
  mapper.consume(sheet_event(2, "Names", 1, 1));
  officev1::StreamPagesResponse names_header = row_event(2, 0);
  text_cell(names_header.mutable_sheet_row(), 0, "first");
  text_cell(names_header.mutable_sheet_row(), 1, "last");
  mapper.consume(names_header);
  officev1::StreamPagesResponse names_row = row_event(2, 1);
  text_cell(names_row.mutable_sheet_row(), 0, "Ada");
  text_cell(names_row.mutable_sheet_row(), 1, "Lovelace");
  mapper.consume(names_row);
  mapper.consume(status_event());

  const docv1::Document& document = mapper.document();
  const docv1::TableData& report = document.tables(0).data();
  require(cell_at(report, 0, 0)->row_section() && !cell_at(report, 0, 0)->column_header() &&
              cell_at(report, 0, 0)->col_span() == 3,
          "a merged title spanning the width is a section row");
  require(cell_at(report, 1, 0)->column_header() && cell_at(report, 1, 2)->column_header(),
          "the label row above quantities is the header row");
  require(!cell_at(report, 2, 0)->column_header() && !cell_at(report, 2, 1)->column_header(),
          "data rows are not headers");
  require(cell_at(report, 3, 0)->row_span() == 2 && cell_at(report, 3, 0)->end_row_offset_idx() == 5,
          "a merged cell keeps its row span");
  const docv1::TableData& notes = document.tables(1).data();
  for (const docv1::TableCell& cell : notes.table_cells()) {
    require(!cell.column_header() && !cell.row_section(), "text-only sheets claim no header");
  }
  const docv1::TableData& names = document.tables(2).data();
  require(cell_at(names, 0, 0)->column_header() && cell_at(names, 0, 1)->column_header() &&
              !cell_at(names, 1, 0)->column_header(),
          "a database range with a header names the header row");
  int inferred = 0;
  int geometry_notes = 0;
  for (const std::string& warning : mapper.warnings()) {
    if (warning.contains("header row inferred")) ++inferred;
    if (warning.contains("has no geometry")) ++geometry_notes;
  }
  require(inferred == 1, "the guessed header row is named once, for the sheet "
                         "no database range declares");
  require(geometry_notes == 1,
          "the sheets' absent geometry is named once per document, not per sheet");
  require(grparse::docling_integrity_errors(document).empty(), "header marking stays well formed");
}

// An embedded workbook with several sheets keeps every sheet in the
// Document: one group for the object, then one sheet group per sheet,
// named after it, holding that sheet's table; the object's attachment
// points at the outer group. A sheet's own gap names that sheet's table.
// A single-sheet workbook stays one table, as before.
void verify_embedded_workbook_keeps_every_sheet() {
  grparse::DoclingMapper mapper;
  mapper.consume(document_info_event());
  {
    officev1::StreamPagesResponse event;
    officev1::EmbeddedObject* object = event.mutable_embedded_object();
    object->set_kind(officev1::EMBEDDED_OBJECT_KIND_SPREADSHEET);
    object->set_name("Book");
    object->set_page_index(0);
    object->set_width_twips(1000);
    object->set_height_twips(500);
    for (const auto& [name, text] : {std::pair<std::string, std::string>{"Summary", "K"},
                                     std::pair<std::string, std::string>{"Detail", "M"}}) {
      officev1::EmbeddedSheet* sheet = object->add_inner_sheets();
      sheet->set_name(name);
      sheet->mutable_table()->set_rows(1);
      sheet->mutable_table()->set_columns(1);
      sheet->mutable_table()->add_cells()->set_text(text);
    }
    *object->mutable_inner_table() = object->inner_sheets(0).table();
    object->mutable_inner_sheets(1)->mutable_table()->mutable_gap()->add_problems("detail-lost");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::EmbeddedObject* object = event.mutable_embedded_object();
    object->set_kind(officev1::EMBEDDED_OBJECT_KIND_SPREADSHEET);
    object->set_name("Single");
    object->set_page_index(0);
    officev1::EmbeddedSheet* sheet = object->add_inner_sheets();
    sheet->set_name("Only");
    sheet->mutable_table()->set_rows(1);
    sheet->mutable_table()->set_columns(1);
    sheet->mutable_table()->add_cells()->set_text("S");
    *object->mutable_inner_table() = sheet->table();
    mapper.consume(event);
  }
  officev1::StreamPagesResponse status = status_event();
  status.mutable_status()->set_incomplete_items(1);
  mapper.consume(status);
  const docv1::Document& document = mapper.document();

  std::string book_ref;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.name() == "Book") book_ref = group.self_ref();
  }
  require(!book_ref.empty(), "the workbook is one group named after it");
  std::string found;
  std::string detail_table;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.label() != docv1::GROUP_LABEL_SHEET) continue;
    require(group.parent().ref() == book_ref,
            "sheet " + group.name() + " sits in the workbook group");
    for (const docv1::TableItem& table : document.tables()) {
      if (table.parent().ref() != group.self_ref()) continue;
      found += group.name() + "=" +
               (table.data().table_cells_size() > 0 ? table.data().table_cells(0).text()
                                                    : std::string("?")) +
               ";";
      if (group.name() == "Detail") detail_table = table.self_ref();
    }
  }
  require_equal(found, std::string("Summary=K;Detail=M;"), "every sheet keeps its table");
  bool attached = false;
  bool single_is_a_table = false;
  for (const docv1::SubDocumentRef& attachment : document.attachments()) {
    if (attachment.name() == "Book") attached = attachment.item_ref() == book_ref;
    if (attachment.name() == "Single") {
      single_is_a_table = attachment.item_ref().starts_with("#/tables/");
    }
  }
  require(attached, "the workbook's attachment points at its group");
  require(single_is_a_table, "a single-sheet workbook stays one table");
  require_gap(mapper, "detail-lost", docv1::WARNING_CODE_SOURCE_PART_READ_FAILED, 1,
              detail_table);
  require_equal(typed_warning_count(mapper), 1, "one gap, one typed warning");
  require(grparse::docling_integrity_errors(document).empty(),
          "the workbook's groups and tables stay well formed");
}

}  // namespace docling_map_test
