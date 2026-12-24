#pragma once

// What the cases share: the events an office stream is made of, and how a
// table cell or a warning is found again in what the mapper made of them.

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docling_map_test {

namespace docv1 = ai::pipestream::document::v1;
namespace officev1 = ai::pipestream::office::v1;

using grparse_test::require;
using grparse_test::require_equal;

inline officev1::TextRun make_run(const std::string& text, long long offset = 0) {
  officev1::TextRun run;
  run.set_text(text);
  run.set_char_offset(offset);
  run.set_char_length(static_cast<long long>(text.size()));
  return run;
}

inline officev1::StreamPagesResponse paragraph_event(const std::string& text,
                                                     const std::string& style = "",
                                                     int outline_level = 0,
                                                     int list_level = -1) {
  officev1::StreamPagesResponse event;
  officev1::Paragraph* paragraph = event.mutable_paragraph();
  paragraph->set_style(style);
  paragraph->set_outline_level(outline_level);
  paragraph->set_list_level(list_level);
  paragraph->set_char_offset(0);
  *paragraph->add_runs() = make_run(text);
  return event;
}

// A two-page DocumentInfo whose second page starts at y=20000, so
// document-absolute geometry on page two must have that origin subtracted.
inline officev1::StreamPagesResponse document_info_event() {
  officev1::StreamPagesResponse event;
  officev1::DocumentInfo* info = event.mutable_document_info();
  info->set_document_id("report.docx");
  info->set_source_format("docx");
  info->set_page_count(2);
  info->set_document_type("text");
  officev1::PageRect* first = info->add_page_rects();
  first->set_x_twips(0);
  first->set_y_twips(0);
  first->set_width_twips(12240);
  first->set_height_twips(15840);
  officev1::PageRect* second = info->add_page_rects();
  second->set_x_twips(0);
  second->set_y_twips(20000);
  second->set_width_twips(12240);
  second->set_height_twips(15840);
  return event;
}

inline officev1::StreamPagesResponse spreadsheet_info_event() {
  officev1::StreamPagesResponse event;
  officev1::DocumentInfo* info = event.mutable_document_info();
  info->set_document_id("book.xlsx");
  info->set_source_format("xlsx");
  info->set_page_count(1);
  info->set_document_type("spreadsheet");
  officev1::PageRect* page = info->add_page_rects();
  page->set_width_twips(24000);
  page->set_height_twips(15000);
  return event;
}

inline officev1::StreamPagesResponse status_event() {
  officev1::StreamPagesResponse event;
  event.mutable_status()->set_state(officev1::RenderStatus::STATE_OK);
  return event;
}

inline officev1::StreamPagesResponse sheet_event(int index, const std::string& name,
                                                 int used_end_row, int used_end_column) {
  officev1::StreamPagesResponse event;
  officev1::Sheet* sheet = event.mutable_sheet();
  sheet->set_index(index);
  sheet->set_name(name);
  sheet->set_visible(true);
  sheet->set_tab_color_rgb(-1);
  sheet->set_used_end_row(used_end_row);
  sheet->set_used_end_column(used_end_column);
  return event;
}

inline officev1::StreamPagesResponse row_event(int sheet_index, int row) {
  officev1::StreamPagesResponse event;
  event.mutable_sheet_row()->set_sheet_index(sheet_index);
  event.mutable_sheet_row()->set_row(row);
  return event;
}

inline officev1::SheetCell* text_cell(officev1::SheetRow* row, int column,
                                      const std::string& text) {
  officev1::SheetCell* cell = row->add_cells();
  cell->set_column(column);
  cell->set_type(officev1::SHEET_CELL_TYPE_TEXT);
  cell->set_display(text);
  cell->set_merged_columns(1);
  cell->set_merged_rows(1);
  return cell;
}

inline officev1::SheetCell* number_cell(officev1::SheetRow* row, int column, double value) {
  officev1::SheetCell* cell = row->add_cells();
  cell->set_column(column);
  cell->set_type(officev1::SHEET_CELL_TYPE_VALUE);
  cell->set_number(value);
  char buffer[32];
  std::snprintf(buffer, sizeof buffer, "%g", value);
  cell->set_display(buffer);
  cell->set_merged_columns(1);
  cell->set_merged_rows(1);
  return cell;
}

inline officev1::StreamPagesResponse image_event(int index, int page_index, long long x,
                                                 long long y, long long height) {
  officev1::StreamPagesResponse event;
  officev1::EmbeddedImage* image = event.mutable_embedded_image();
  image->set_index(index);
  image->set_page_index(page_index);
  image->set_name("Picture " + std::to_string(index + 1));
  image->set_mime_type("image/png");
  image->set_data("png");
  image->set_width_twips(4000);
  image->set_height_twips(height);
  image->mutable_anchor()->set_x(x);
  image->mutable_anchor()->set_y(y);
  return event;
}

// A three-category, two-series column chart as the office collector emits
// it off a sheet or slide draw page: page-local position, a replacement
// graphic, typed series, and the tabular projection.
inline officev1::StreamPagesResponse chart_object_event(int page_index, const std::string& name,
                                                        long long x, long long y) {
  officev1::StreamPagesResponse event;
  officev1::EmbeddedObject* object = event.mutable_embedded_object();
  object->set_index(0);
  object->set_kind(officev1::EMBEDDED_OBJECT_KIND_CHART);
  object->set_page_index(page_index);
  object->set_name(name);
  object->mutable_position()->set_x(x);
  object->mutable_position()->set_y(y);
  object->set_width_twips(8000);
  object->set_height_twips(4000);
  object->set_replacement_mime_type("image/png");
  object->set_replacement_image("\x89PNG-bytes");
  officev1::EmbeddedChart* chart = object->mutable_chart();
  chart->set_kind(officev1::EMBEDDED_CHART_KIND_COLUMN);
  chart->set_chart_type_service("com.sun.star.chart2.ColumnChartType");
  chart->set_title("Revenue by region");
  chart->set_x_axis_title("Region");
  chart->set_y_axis_title("kUSD");
  for (const char* category : {"North", "South", "West"}) chart->add_categories(category);
  officev1::EmbeddedChartSeries* q1 = chart->add_series();
  q1->set_label("Q1");
  for (double value : {120.0, 80.0, 64.0}) q1->add_values_y(value);
  officev1::EmbeddedChartSeries* q2 = chart->add_series();
  q2->set_label("Q2");
  for (double value : {135.5, 97.0, 70.25}) q2->add_values_y(value);
  officev1::TableData* tabular = chart->mutable_tabular();
  tabular->set_rows(4);
  tabular->set_columns(3);
  return event;
}

inline const docv1::TableCell* cell_at(const docv1::TableData& data, int row, int column) {
  for (const docv1::TableCell& cell : data.table_cells()) {
    if (cell.start_row_offset_idx() == row && cell.start_col_offset_idx() == column) {
      return &cell;
    }
  }
  return nullptr;
}

// The typed warning raised for the gap whose problem line is `problem`:
// every gap in these tests names a different one, so the line finds it.
inline grparse::Warning gap_warning(const grparse::DoclingMapper& mapper,
                                    const std::string& problem) {
  const grparse::Warning* found = nullptr;
  int matches = 0;
  for (const grparse::Warning& warning : mapper.typed_warnings()) {
    if (warning.code == docv1::WARNING_CODE_UNSPECIFIED) continue;
    if (!warning.message.contains(problem)) continue;
    found = &warning;
    ++matches;
  }
  require(matches == 1, "the gap '" + problem + "' is one typed warning, got " +
                            std::to_string(matches));
  return *found;
}

inline int typed_warning_count(const grparse::DoclingMapper& mapper) {
  int count = 0;
  for (const grparse::Warning& warning : mapper.typed_warnings()) {
    if (warning.code != docv1::WARNING_CODE_UNSPECIFIED) ++count;
  }
  return count;
}

inline void require_gap(const grparse::DoclingMapper& mapper, const std::string& problem,
                        docv1::WarningCode code, std::optional<int32_t> page_no,
                        const std::string& item_ref) {
  const grparse::Warning warning = gap_warning(mapper, problem);
  require_equal(docv1::WarningCode_Name(warning.code), docv1::WarningCode_Name(code),
                "the code of gap '" + problem + "'");
  require(warning.page_no == page_no,
          "gap '" + problem + "' names page " +
              (page_no.has_value() ? std::to_string(*page_no) : std::string("none")) +
              ", got " +
              (warning.page_no.has_value() ? std::to_string(*warning.page_no)
                                           : std::string("none")));
  require_equal(warning.item_ref, item_ref, "the item of gap '" + problem + "'");
}

}  // namespace docling_map_test
