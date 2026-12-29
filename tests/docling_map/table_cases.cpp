// Tables of a text document: the grid and what lies outside it.

#include "cases.h"
#include "common.h"

#include <string>
#include <utility>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docling_map_test {

void verify_table_fold_grid_and_off_grid_cells() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  officev1::TableData* table = event.mutable_table();
  table->set_rows(2);
  table->set_columns(2);
  const char* texts[2][2] = {{"a", "b"}, {"c", "d"}};
  for (int row = 0; row < 2; row++) {
    for (int column = 0; column < 2; column++) {
      officev1::TableCellData* cell = table->add_cells();
      cell->set_row(row);
      cell->set_column(column);
      cell->set_text(texts[row][column]);
    }
  }
  // A split cell anchors at the base-grid cell its office name starts from.
  officev1::TableCellData* split = table->add_cells();
  split->set_row(-1);
  split->set_column(-1);
  split->set_name("B2.1");
  split->set_text("split text");
  // A name that anchors nowhere still keeps its text.
  officev1::TableCellData* stray = table->add_cells();
  stray->set_row(-1);
  stray->set_column(-1);
  stray->set_name("?");
  stray->set_text("stray text");
  mapper.consume(event);
  const docv1::Document& document = mapper.document();
  require(document.tables_size() == 1, "one TableData folds into one table");
  const docv1::TableItem& item = document.tables(0);
  require(item.data().num_rows() == 2 && item.data().num_cols() == 2,
          "grid dimensions survive the fold");
  require(item.data().table_cells_size() == 5,
          "an anchored split cell is a cell, not a custom field");
  require(item.data().grid_size() == 2 &&
              item.data().grid(1).cells(0).text() == "c",
          "the materialized grid places cell text by offsets");
  require(item.data().grid(1).cells(1).text() == "d",
          "a base cell keeps its grid slot against a later split cell");
  bool split_placed = false;
  for (const docv1::TableCell& cell : item.data().table_cells()) {
    if (cell.text() != "split text") continue;
    split_placed = cell.start_row_offset_idx() == 1 &&
                   cell.start_col_offset_idx() == 1;
  }
  require(split_placed, "the split cell anchors where its name says");
  require(item.meta().custom_fields().empty(),
          "no table cell rides a value map");
  require(item.data().unplaced_cells_size() == 1 &&
              item.data().unplaced_cells(0).source_name() == "?" &&
              item.data().unplaced_cells(0).text() == "stray text",
          "a cell name anchoring nowhere keeps its text as an unplaced cell");
  require(grparse::docling_integrity_errors(document).empty(),
          "table mapping stays well formed");
}

// A merged cell says how far it reaches in the grid as well as in the cell
// list; the grid slots it covers stay blank, so its text is there once.
void verify_a_merged_cell_keeps_its_spans_in_the_grid() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  officev1::TableData* table = event.mutable_table();
  table->set_rows(3);
  table->set_columns(4);
  officev1::TableCellData* merged = table->add_cells();
  merged->set_row(0);
  merged->set_column(1);
  merged->set_row_span(2);
  merged->set_column_span(3);
  merged->set_text("merged");
  officev1::TableCellData* single = table->add_cells();
  single->set_row(2);
  single->set_column(0);
  single->set_text("single");
  mapper.consume(event);
  const docv1::TableData& data = mapper.document().tables(0).data();
  require(data.table_cells_size() == 2 && data.grid_size() == 3 &&
              data.grid(0).cells_size() == 4,
          "two cells in a grid of three rows and four columns");
  const docv1::TableCell* listed = cell_at(data, 0, 1);
  for (const docv1::TableCell* cell : {listed, &data.grid(0).cells(1)}) {
    const std::string where = cell == listed ? "in the cell list" : "in the grid";
    require_equal(cell->text(), std::string("merged"), "the merged cell's text " + where);
    require_equal(cell->row_span(), 2, "its row span " + where);
    require_equal(cell->col_span(), 3, "its column span " + where);
    require_equal(cell->end_row_offset_idx(), 2, "the row it ends before " + where);
    require_equal(cell->end_col_offset_idx(), 4, "the column it ends before " + where);
  }
  const std::pair<int, int> under[] = {{0, 2}, {0, 3}, {1, 1}, {1, 2}, {1, 3}};
  for (const auto& [row, column] : under) {
    const docv1::TableCell& covered = data.grid(row).cells(column);
    require(covered.text().empty() && covered.row_span() == 1 && covered.col_span() == 1,
            "a slot under the merged cell stays blank");
  }
  const docv1::TableCell& one = data.grid(2).cells(0);
  require(one.text() == "single" && one.row_span() == 1 && one.col_span() == 1,
          "a cell that is not merged spans one row and one column");
}

void verify_out_of_grid_cell_offsets_do_not_write_the_grid() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  officev1::TableData* table = event.mutable_table();
  // The declared grid is smaller than the reported cell offsets: an
  // irregular office table can place a cell beyond rows x columns.
  table->set_rows(1);
  table->set_columns(1);
  officev1::TableCellData* inside = table->add_cells();
  inside->set_row(0);
  inside->set_column(0);
  inside->set_text("in");
  officev1::TableCellData* beyond_rows = table->add_cells();
  beyond_rows->set_row(2);
  beyond_rows->set_column(0);
  beyond_rows->set_text("row overflow");
  officev1::TableCellData* beyond_columns = table->add_cells();
  beyond_columns->set_row(0);
  beyond_columns->set_column(3);
  beyond_columns->set_text("column overflow");
  mapper.consume(event);
  const docv1::TableData& data = mapper.document().tables(0).data();
  require(data.table_cells_size() == 3,
          "overflowing cells stay addressable in table_cells");
  require(data.grid_size() == 1 && data.grid(0).cells_size() == 1,
          "the materialized grid keeps its declared dimensions");
  require(data.grid(0).cells(0).text() == "in",
          "only in-bounds cells land in the grid");
}

void verify_huge_grid_keeps_cells_only() {
  grparse::DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  officev1::TableData* table = event.mutable_table();
  // 65 x 64 = 4160 cells, just over the 4096 materialization bound.
  table->set_rows(65);
  table->set_columns(64);
  officev1::TableCellData* cell = table->add_cells();
  cell->set_row(0);
  cell->set_column(0);
  cell->set_text("corner");
  mapper.consume(event);
  const docv1::TableData& data = mapper.document().tables(0).data();
  require(data.grid_size() == 0,
          "grids above the cell bound skip materialization");
  require(data.table_cells_size() == 1 && data.table_cells(0).text() == "corner",
          "sparse cells are kept even when the grid is skipped");
}

}  // namespace docling_map_test
