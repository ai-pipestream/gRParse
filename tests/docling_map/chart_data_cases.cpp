// The numbers of a chart: its series and its table.

#include "cases.h"
#include "common.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docling_map_test {

namespace {

// One embedded chart object of the given kind, with categories and series
// (label, y values, x values, sizes), its tabular projection laid out the
// way the worker lays it out: a label row on top, categories down the
// first column, then one column per series y value list, or for scatter
// and bubble charts an x, a y and (bubble) a size column per series.
using ChartSeries = std::tuple<std::string, std::vector<double>, std::vector<double>,
                               std::vector<double>>;

officev1::StreamPagesResponse chart_event(officev1::EmbeddedChartKind kind,
                                          const std::vector<std::string>& categories,
                                          const std::vector<ChartSeries>& series,
                                          const std::vector<std::vector<std::string>>& grid) {
  officev1::StreamPagesResponse event;
  officev1::EmbeddedObject* object = event.mutable_embedded_object();
  object->set_kind(officev1::EMBEDDED_OBJECT_KIND_CHART);
  object->set_page_index(0);
  object->set_width_twips(5000);
  object->set_height_twips(3000);
  officev1::EmbeddedChart* chart = object->mutable_chart();
  chart->set_kind(kind);
  chart->set_title("Growth");
  for (const std::string& category : categories) chart->add_categories(category);
  for (const auto& [label, y, x, sizes] : series) {
    officev1::EmbeddedChartSeries* out = chart->add_series();
    out->set_label(label);
    for (double value : y) out->add_values_y(value);
    for (double value : x) out->add_values_x(value);
    for (double value : sizes) out->add_sizes(value);
  }
  officev1::TableData* tabular = chart->mutable_tabular();
  tabular->set_rows(static_cast<int32_t>(grid.size()));
  tabular->set_columns(grid.empty() ? 0 : static_cast<int32_t>(grid[0].size()));
  for (size_t row = 0; row < grid.size(); row++) {
    for (size_t column = 0; column < grid[row].size(); column++) {
      officev1::TableCellData* cell = tabular->add_cells();
      cell->set_row(static_cast<int32_t>(row));
      cell->set_column(static_cast<int32_t>(column));
      cell->set_text(grid[row][column]);
    }
  }
  return event;
}

}  // namespace

// A pie chart with two series keeps both: one pie annotation per series, in
// series order, where only the first used to survive.
void verify_every_pie_series_keeps_an_annotation() {
  grparse::DoclingMapper mapper;
  mapper.consume(chart_event(
      officev1::EMBEDDED_CHART_KIND_PIE, {"A", "B"},
      {ChartSeries{"left", {1.0, 2.0}, {}, {}}, ChartSeries{"right", {3.0, 4.0}, {}, {}}},
      {{"", "left", "right"}, {"A", "1", "3"}, {"B", "2", "4"}}));
  mapper.consume(status_event());
  const docv1::Document& document = mapper.document();
  require(document.pictures_size() == 1, "one chart, one picture");
  int pies = 0;
  double right_b = 0;
  for (const auto& annotation : document.pictures(0).annotations()) {
    if (!annotation.has_pie_chart()) continue;
    pies++;
    if (pies == 2) right_b = annotation.pie_chart().slices(1).value();
  }
  require_equal(pies, 2, "every series of a pie chart keeps a pie annotation");
  require(right_b == 4.0, "the second annotation holds the second series' values");
}

// A scatter chart with two series keeps two annotations rather than one
// merged point list, so a point can be told from its neighbour's series;
// bubble sizes ride ChartPoint.size.
void verify_every_scatter_series_keeps_its_own_annotation() {
  grparse::DoclingMapper mapper;
  mapper.consume(chart_event(
      officev1::EMBEDDED_CHART_KIND_SCATTER, {},
      {ChartSeries{"low", {1.0, 2.0}, {10.0, 20.0}, {}},
       ChartSeries{"high", {7.0, 8.0}, {30.0, 40.0}, {}}},
      {{"", "low (x)", "low (y)", "high (x)", "high (y)"},
       {"1", "10", "1", "30", "7"},
       {"2", "20", "2", "40", "8"}}));
  mapper.consume(chart_event(
      officev1::EMBEDDED_CHART_KIND_BUBBLE, {},
      {ChartSeries{"bubbles", {1.0, 2.0}, {10.0, 20.0}, {0.5, 1.5}}},
      {{"", "bubbles (x)", "bubbles (y)", "bubbles (size)"},
       {"1", "10", "1", "0.5"},
       {"2", "20", "2", "1.5"}}));
  mapper.consume(status_event());
  const docv1::Document& document = mapper.document();
  require(document.pictures_size() == 2, "two charts, two pictures");
  std::vector<const docv1::PictureScatterChartData*> scatters;
  for (const auto& annotation : document.pictures(0).annotations()) {
    if (annotation.has_scatter_chart()) scatters.push_back(&annotation.scatter_chart());
  }
  require_equal(scatters.size(), size_t{2}, "each scatter series keeps its own annotation");
  require(scatters[0]->points_size() == 2 && scatters[1]->points_size() == 2 &&
              scatters[1]->points(0).value().first() == 30.0 &&
              scatters[1]->points(0).value().second() == 7.0 &&
              !scatters[1]->points(0).has_size(),
          "each scatter annotation holds its own series' points");
  const docv1::PictureScatterChartData* bubbles = nullptr;
  for (const auto& annotation : document.pictures(1).annotations()) {
    if (annotation.has_scatter_chart()) bubbles = &annotation.scatter_chart();
  }
  require(bubbles != nullptr && bubbles->points_size() == 2 && bubbles->points(1).has_size() &&
              bubbles->points(1).size() == 1.5,
          "bubble sizes are kept on the points");
}

// The tabular projection of a chart carries every value as a typed number
// beside its text, with the label row and the category column marked as
// headers, so a series name is one header cell away and no value is held
// only as text. The cell list and the grid each hold their own copy of a
// cell, and both are typed.
void verify_chart_tabular_projection_is_typed() {
  grparse::DoclingMapper mapper;
  mapper.consume(chart_event(
      officev1::EMBEDDED_CHART_KIND_COLUMN, {"Q1", "Q2"},
      {ChartSeries{"2023", {1234567.89, 2.5}, {}, {}},
       ChartSeries{"2024", {3.0, 4.0}, {}, {}},
       ChartSeries{"2025", {5.0, 6.0}, {}, {}}},
      {{"", "2023", "2024", "2025"}, {"Q1", "1234567.89", "3", "5"}, {"Q2", "2.5", "4", "6"}}));
  mapper.consume(status_event());
  const docv1::Document& document = mapper.document();
  require(document.pictures_size() == 1, "one chart, one picture");
  std::vector<const docv1::PictureBarChartData*> bars;
  const docv1::PictureTabularChartData* tabular = nullptr;
  for (const auto& annotation : document.pictures(0).annotations()) {
    if (annotation.has_bar_chart()) bars.push_back(&annotation.bar_chart());
    if (annotation.has_tabular_chart()) tabular = &annotation.tabular_chart();
  }
  require_equal(bars.size(), size_t{3}, "every series of a column chart keeps a bar annotation");
  require(bars[0]->bars(0).values() == 1234567.89 && bars[1]->bars(1).values() == 4.0 &&
              bars[2]->bars(0).label() == "Q1" && bars[2]->bars(1).values() == 6.0,
          "each bar annotation holds its own series' values");
  require(tabular != nullptr, "the tabular projection is attached");
  const auto check = [](const docv1::TableCell& cell, bool* exact, bool* headers,
                        bool* categories) {
    const int row = cell.start_row_offset_idx();
    const int column = cell.start_col_offset_idx();
    if (row == 1 && column == 1) {
      *exact = cell.has_value() && cell.value().has_number() &&
               cell.value().number() == 1234567.89 && cell.text() == "1234567.89";
    }
    if (row == 0 && column == 3) *headers = cell.column_header() && cell.text() == "2025";
    if (row == 2 && column == 0) {
      *categories = cell.row_header() && cell.text() == "Q2" && !cell.has_value();
    }
  };
  bool exact = false;
  bool headers = false;
  bool categories = false;
  for (const docv1::TableCell& cell : tabular->chart_data().table_cells()) {
    check(cell, &exact, &headers, &categories);
  }
  require(exact, "a tabular value cell carries the exact typed number");
  require(headers, "the label row is a column header naming the series");
  require(categories, "the category column is a row header, untyped");
  bool grid_exact = false;
  bool grid_headers = false;
  bool grid_categories = false;
  for (const docv1::TableRow& row : tabular->chart_data().grid()) {
    for (const docv1::TableCell& cell : row.cells()) {
      check(cell, &grid_exact, &grid_headers, &grid_categories);
    }
  }
  require(grid_exact && grid_headers && grid_categories,
          "the grid's copy of each cell is typed the same way");
}

// A chart whose object brings its table and no series is bound to that
// table: the label row and the category column are headers and the values
// are typed numbers, in the cell list and in the grid. What reads a table
// by its grid sees the same headers as what reads its cells.
void verify_a_chart_with_only_its_table_is_bound_to_it() {
  grparse::DoclingMapper mapper;
  mapper.consume(chart_event(officev1::EMBEDDED_CHART_KIND_COLUMN, {}, {},
                             {{"", "2023", "2024"}, {"Q1", "1.5", "3"}, {"Q2", "2", "4"}}));
  mapper.consume(status_event());
  const docv1::Document& document = mapper.document();
  require(document.pictures_size() == 1 && document.tables_size() == 1,
          "one chart, one picture and one table");
  const docv1::TableData& data = document.tables(0).data();
  require(data.num_rows() == 3 && data.num_cols() == 3 && data.table_cells_size() == 9 &&
              data.grid_size() == 3,
          "the bound table is the chart's own");
  const auto check = [](const docv1::TableCell& cell, const std::string& where) {
    const int row = cell.start_row_offset_idx();
    const int column = cell.start_col_offset_idx();
    const std::string name =
        where + " cell " + std::to_string(row) + "," + std::to_string(column);
    require(cell.column_header() == (row == 0), name + ": the label row heads the columns");
    require(cell.row_header() == (row > 0 && column == 0),
            name + ": the category column heads the rows");
    require(cell.value().has_number() == (row > 0 && column > 0),
            name + ": the values are typed numbers, the headers are not");
  };
  for (const docv1::TableCell& cell : data.table_cells()) check(cell, "list");
  for (const docv1::TableRow& row : data.grid()) {
    require(row.cells_size() == 3, "the grid is three columns wide");
    for (const docv1::TableCell& cell : row.cells()) check(cell, "grid");
  }
  require(cell_at(data, 1, 1)->value().number() == 1.5 &&
              data.grid(2).cells(2).value().number() == 4.0,
          "each number is the one its text reads as");
}

}  // namespace docling_map_test
