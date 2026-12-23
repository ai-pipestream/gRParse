#include "grparse/office_fold/sheet_fold.h"

#include <algorithm>
#include <iterator>
#include <set>
#include <string_view>
#include <utility>

#include "grparse/data_totals.h"
#include "grparse/office_fold/chart_fold.h"
#include "grparse/office_fold/grid_cells.h"
#include "grparse/office_fold/sheet_header_band.h"
#include "grparse/office_fold/value_convert.h"
#include "selector_types.h"

namespace grparse::office_fold {

namespace {

// The cell's typed value: text stays the display string, and the value says
// what the sheet actually holds. A formula cell keeps both halves: its
// source in formula_source and its cached result in kind, typed exactly as
// a value cell's would be. A failed formula's result is its error literal;
// a formula that yields text has no kind arm to fill, and the text stays
// the cell's text. False when the cell holds nothing the schema types.
bool typed_cell_value(const officev1::SheetCell& cell, docv1::CellValue* out) {
  bool typed = true;
  const bool is_formula = cell.type() == officev1::SHEET_CELL_TYPE_FORMULA;
  // Only formula_result says what a formula evaluated to. Without it number
  // reads 0 for a text result as for a zero, and older workers set
  // is_datetime and is_boolean from the cell's number format alone, text
  // results included, so neither mark is a statement about the result.
  const bool numeric_result =
      is_formula && cell.formula_result() == officev1::SHEET_CELL_TYPE_VALUE;
  const bool text_result =
      is_formula && cell.formula_result() == officev1::SHEET_CELL_TYPE_TEXT;
  const bool failed = cell.error_code() != 0;
  if (is_formula && !cell.formula().empty()
      && (failed || numeric_result || text_result)) {
    out->set_formula_source(cell.formula());
  }
  if (failed) {
    out->set_error(cell.display().empty()
                       ? "Err:" + std::to_string(cell.error_code())
                       : cell.display());
  } else if (text_result) {
    typed = out->has_formula_source();
  } else if (is_formula && !numeric_result) {
    // The worker did not say what the formula evaluated to, so no result
    // is claimed: the legacy formula arm, with no cached value.
    out->set_formula(cell.formula());
  } else if (cell.is_boolean()) {
    out->set_boolean(cell.number() != 0);
  } else if (cell.is_datetime()) {
    // A spreadsheet date is a wall-clock value; it stays one.
    docv1::CivilDateTime* when = out->mutable_datetime();
    when->set_year(cell.datetime().year());
    when->set_month(cell.datetime().month());
    when->set_day(cell.datetime().day());
    when->set_hour(cell.datetime().hour());
    when->set_minute(cell.datetime().minute());
    when->set_second(cell.datetime().second());
  } else if (cell.type() == officev1::SHEET_CELL_TYPE_VALUE || numeric_result) {
    out->set_number(cell.number());
  } else {
    typed = false;
  }
  if (!cell.number_format_string().empty()) {
    out->set_number_format(cell.number_format_string());
    typed = true;
  }
  return typed;
}

// The comments of one cell note, the first one and then its replies, each
// empty when it says nothing. Excel writes a whole thread into the cell's
// plain note for its older versions: a notice to them, then "Comment:" and
// each "Reply:", every text on the lines below its heading, the first of them
// indented. The notice is no comment; a note without it, word for word, is
// one comment as it stands.
std::vector<std::string> comment_thread(std::string note) {
  constexpr std::string_view kMark = "[Threaded comment]";
  constexpr std::string_view kNotice =
      "[Threaded comment]\n\nYour version of Excel allows you to read this threaded comment;";
  constexpr std::string_view kComment = "\n\nComment:\n    ";
  constexpr std::string_view kReply = "\nReply:\n    ";
  constexpr std::string_view kBlanks = " \t\r\n";
  if (!note.starts_with(kMark)) return {std::move(note)};
  std::string lines;
  for (size_t at = 0; at < note.size(); at++) {
    if (note[at] != '\r' || at + 1 == note.size() || note[at + 1] != '\n') lines += note[at];
  }
  const size_t comment = lines.starts_with(kNotice) ? lines.find(kComment) : std::string::npos;
  if (comment == std::string::npos) return {std::move(note)};
  std::vector<std::string> thread;
  bool blank = true;
  for (size_t from = comment + kComment.size(); from != std::string::npos;) {
    const size_t reply = lines.find(kReply, from);
    std::string text = lines.substr(from, reply == std::string::npos ? reply : reply - from);
    text.erase(0, std::min(text.find_first_not_of(kBlanks), text.size()));
    text.erase(text.find_last_not_of(kBlanks) + 1);
    blank = blank && text.empty();
    thread.push_back(std::move(text));
    from = reply == std::string::npos ? reply : reply + kReply.size();
  }
  return blank ? std::vector<std::string>{std::move(note)} : thread;
}

// One placed cell of a sheet row, at its sheet address.
docv1::TableCell* place_sheet_cell(const officev1::SheetCell& cell, int row,
                                   docv1::TableData* data) {
  docv1::TableCell* out = data->add_table_cells();
  out->set_start_row_offset_idx(row);
  out->set_end_row_offset_idx(row + std::max(1, cell.merged_rows()));
  out->set_start_col_offset_idx(cell.column());
  out->set_end_col_offset_idx(cell.column()
                              + std::max(1, cell.merged_columns()));
  out->set_row_span(std::max(1, cell.merged_rows()));
  out->set_col_span(std::max(1, cell.merged_columns()));
  out->set_text(cell.display());
  return out;
}

}  // namespace

std::string SheetFold::label(int index) const {
  auto found = sheet_name_.find(index);
  return found != sheet_name_.end() ? found->second : std::string();
}

std::string SheetFold::group_ref(int index) const {
  auto found = sheet_group_.find(index);
  return found != sheet_group_.end() ? found->second : std::string("#/body");
}

docv1::ContentLayer SheetFold::layer(int index) const {
  auto found = sheet_layer_.find(index);
  return found != sheet_layer_.end() ? found->second
                                     : docv1::CONTENT_LAYER_BODY;
}

const docv1::TableData* SheetFold::sheet_data(int index) const {
  auto found = sheet_table_.find(index);
  if (found == sheet_table_.end()) return nullptr;
  return &arena_.document().tables(found->second).data();
}

void SheetFold::on_sheet(const officev1::Sheet& sheet) {
  docv1::ContentLayer layer = sheet.visible()
      ? docv1::CONTENT_LAYER_BODY
      : docv1::CONTENT_LAYER_INVISIBLE;
  sheet_layer_[sheet.index()] = layer;
  docv1::GroupItem* group = arena_.add_group("#/body", docv1::GROUP_LABEL_SHEET,
                                             sheet.name(), layer);
  docv1::SheetMeta* attributes = group->mutable_sheet();
  attributes->set_index(sheet.index());
  attributes->set_visible(sheet.visible());
  if (sheet.tab_color_rgb() >= 0) {
    attributes->set_tab_color(
        hex_color(static_cast<uint32_t>(sheet.tab_color_rgb())));
  }
  for (const officev1::SheetRangeRef& area : sheet.print_areas()) {
    set_grid_span(area, sheet.name(), attributes->add_print_areas());
  }
  sheet_group_[sheet.index()] = group->self_ref();
  sheet_name_[sheet.index()] = sheet.name();

  // The sheet's cell grid folds into one TableItem. While the rows stream
  // its cells sit at their sheet addresses; once all are in, the table is
  // cut to its used range and its origin says where that starts, so every
  // cell address survives the mapping as grid position plus origin.
  sheet_table_[sheet.index()] = arena_.document().tables_size();
  docv1::TableItem* table = arena_.add_table(layer, group->self_ref(), nullptr);
  docv1::TableData* data = table->mutable_data();
  data->set_num_rows(sheet.used_end_row() + 1);
  data->set_num_cols(sheet.used_end_column() + 1);
  // The sheet's columns are its schema: each one names its spreadsheet
  // column and carries the declared width in the page unit.
  for (int column = 0; column < sheet.column_widths_twips_size(); column++) {
    docv1::TableColumnSchema* schema = data->add_columns();
    schema->set_name(column_name(column));
    schema->set_width(static_cast<double>(sheet.column_widths_twips(column)));
  }
  // A sheet has no rectangle of its own: the provenance names the sheet
  // grid (page and sheet below) rather than stamping a zero-area box as
  // if it were real page-local geometry.
  arena_.add_prov(table->mutable_prov(), sheet.index(), true, 0, 0, 0, 0, 0, 0,
                  false);
  // Said once per document: every sheet is alike in this, and a warning per
  // sheet would bury the ones that say something.
  if (!geometry_warned_) {
    arena_.warn("sheet '" + sheet.name()
                + "' has no geometry (nor does any other sheet); sheet "
                  "table provenance names the sheet grid only");
    geometry_warned_ = true;
  }
  if (table->prov_size() > 0 && !sheet.name().empty()) {
    table->mutable_prov(0)->mutable_grid()->set_sheet(sheet.name());
  }
}

void SheetFold::on_sheet_row(const officev1::SheetRow& row) {
  auto found = sheet_table_.find(row.sheet_index());
  const auto name = sheet_name_.find(row.sheet_index());
  // A cell the office core failed on names its sheet's table, and its place
  // in the grid in words (the wire's zero-based row and column, as GridCell
  // counts them): CollectorWarning locates an item, not a cell.
  const auto report_cell_gaps = [&](const std::string& table_ref) {
    for (const officev1::SheetCell& cell : row.cells()) {
      if (!cell.has_gap()) continue;
      arena_.report_gap(cell.gap(),
                        "cell at row " + std::to_string(row.row()) + ", column "
                            + std::to_string(cell.column()) + " of sheet "
                            + (name != sheet_name_.end()
                                   ? "'" + name->second + "'"
                                   : std::to_string(row.sheet_index())),
                        row.sheet_index(), table_ref);
    }
  };
  if (found == sheet_table_.end()) {
    // The row folds into nothing; what its cells lost is still reported.
    report_cell_gaps(std::string());
    return;
  }
  report_cell_gaps(arena_.document().tables(found->second).self_ref());
  docv1::TableData* data =
      arena_.document().mutable_tables(found->second)->mutable_data();
  // One provenance entry per used row, locating it in the sheet grid; the
  // cells themselves carry no provenance slot.
  if (!row.cells().empty()) {
    docv1::ProvenanceItem* row_prov = data->add_row_prov();
    row_prov->set_page_no(row.sheet_index() + 1);
    docv1::GridCell* grid = row_prov->mutable_grid();
    grid->set_row(row.row());
    grid->set_col(row.cells(0).column());
    if (name != sheet_name_.end()) grid->set_sheet(name->second);
  }
  for (const officev1::SheetCell& cell : row.cells()) {
    docv1::TableCell* out = place_sheet_cell(cell, row.row(), data);
    // A merge can reach past the used range the sheet header declared (the
    // used range counts filled cells, a merge covers blank ones too); the
    // table grows to hold it rather than claim a cell outside its grid.
    data->set_num_rows(std::max(data->num_rows(), out->end_row_offset_idx()));
    data->set_num_cols(std::max(data->num_cols(), out->end_col_offset_idx()));
    docv1::CellValue value;
    if (typed_cell_value(cell, &value)) *out->mutable_value() = value;
  }
}

void SheetFold::on_named_range(const officev1::SheetNamedRange& range) {
  docv1::NamedRange* out = arena_.document().add_named_ranges();
  out->set_name(range.name());
  set_named_range_kind("named", out);
  // The office core's NamedRangeFlag bits (com.sun.star.sheet), one typed
  // field each: what the workbook uses the name for.
  constexpr int32_t kFilterCriteria = 1;
  constexpr int32_t kPrintArea = 2;
  constexpr int32_t kColumnHeader = 4;
  constexpr int32_t kRowHeader = 8;
  constexpr int32_t kHidden = 16;
  const int32_t flags = range.type_flags();
  out->set_filter_criteria((flags & kFilterCriteria) != 0);
  out->set_print_area((flags & kPrintArea) != 0);
  out->set_repeat_columns((flags & kColumnHeader) != 0);
  out->set_repeat_rows((flags & kRowHeader) != 0);
  out->set_hidden((flags & kHidden) != 0);
  // A name pointing at cells resolves to a span; a name holding an
  // expression has no rectangle and keeps only its name. Workbook-scoped
  // names arrive before any sheet header, so the sheet is named later.
  if (range.has_range()) {
    set_grid_span(range.range(), std::string(), out->mutable_range());
    if (range.sheet_index() >= 0) {
      pending_range_sheets_.emplace_back(
          arena_.document().named_ranges_size() - 1, range.sheet_index());
    }
  } else if (!range.content().empty()) {
    out->set_expression(range.content());
  }
}

void SheetFold::on_database_range(const officev1::SheetDatabaseRange& range) {
  docv1::NamedRange* out = arena_.document().add_named_ranges();
  out->set_name(range.name());
  set_named_range_kind("database", out);
  set_grid_span(range.range(), std::string(), out->mutable_range());
  if (range.sheet_index() >= 0) {
    pending_range_sheets_.emplace_back(
        arena_.document().named_ranges_size() - 1, range.sheet_index());
  }
  out->set_has_headers(range.contains_header());
  out->set_has_totals(range.totals_row());
  out->set_auto_filter(range.auto_filter());
}

void SheetFold::on_cell_comment(const officev1::SheetCellComment& comment) {
  const std::string sheet_ref = group_ref(comment.sheet_index());
  // What people say about a cell is beside the sheet's content, not in it.
  const docv1::ContentLayer content_layer =
      layer(comment.sheet_index()) == docv1::CONTENT_LAYER_BODY
          ? docv1::CONTENT_LAYER_NOTES
          : layer(comment.sheet_index());
  auto comments = sheet_comments_.find(comment.sheet_index());
  if (comments == sheet_comments_.end()) {
    docv1::GroupItem* section = arena_.add_group(
        sheet_ref, docv1::GROUP_LABEL_COMMENT_SECTION, "comments",
        content_layer);
    comments = sheet_comments_
        .emplace(comment.sheet_index(), section->self_ref()).first;
  }
  std::string thread_ref;
  const std::vector<std::string> thread = comment_thread(comment.text());
  for (size_t at = 0; at < thread.size(); at++) {
    const std::string& text = thread[at];
    if (text.empty() && thread.size() > 1) continue;
    TextHandle handle = arena_.add_text(TextKind::kText,
                                        docv1::DOC_ITEM_LABEL_TEXT,
                                        content_layer, comments->second);
    handle.base->set_text(text);
    handle.base->set_orig(text);
    docv1::CommentMeta* identity = handle.base->mutable_comment_meta();
    if (at == 0) {
      thread_ref = handle.ref;
      if (!comment.author().empty()) identity->set_author(comment.author());
      // The office core hands a sheet annotation's date over as its own
      // string and does not say in what format, so it stays the raw spelling.
      if (!comment.date().empty()) identity->set_timestamp_raw(comment.date());
    } else if (!thread_ref.empty()) {
      // The author and date on the wire are the first comment's; the note
      // does not say who replied.
      identity->mutable_parent()->set_ref(thread_ref);
    }
    // The cell a note is attached to is a position in the sheet grid.
    docv1::ProvenanceItem* where = handle.base->add_prov();
    where->set_page_no(comment.sheet_index() + 1);
    docv1::GridCell* grid = where->mutable_grid();
    grid->set_row(comment.row());
    grid->set_col(comment.column());
    const std::string sheet = label(comment.sheet_index());
    if (!sheet.empty()) grid->set_sheet(sheet);
    identity->set_shown(comment.visible());
    auto table = sheet_table_.find(comment.sheet_index());
    if (table != sheet_table_.end()) {
      arena_.document().mutable_tables(table->second)->add_comments()->set_ref(
          handle.ref);
    }
  }
}

void SheetFold::on_chart(const officev1::SheetChart& chart, ChartFold& charts) {
  charts.place_sheet_chart(chart, group_ref(chart.sheet_index()),
                           layer(chart.sheet_index()));
}

void SheetFold::on_pivot_table(const officev1::SheetPivotTable& pivot) {
  // A pivot's output cells are cells of its sheet and arrive in the sheet's
  // own table, so the pivot adds no table of its own: a second TableItem
  // under the sheet would hold no cells (or a copy of them). The definition
  // is a declaration of the workbook, so it lives beside the document with
  // its source and output ranges as grid spans into that sheet table.
  const std::string sheet = label(pivot.sheet_index());
  docv1::PivotSpec* spec = arena_.document().add_pivots();
  spec->set_name(pivot.name());
  set_grid_span(pivot.source_range(), sheet, spec->mutable_source());
  set_grid_span(pivot.output_range(), sheet, spec->mutable_output());
  for (const std::string& name : pivot.row_fields()) spec->add_row_fields(name);
  for (const std::string& name : pivot.column_fields()) {
    spec->add_column_fields(name);
  }
  for (const std::string& name : pivot.data_fields()) {
    spec->add_data_fields(name);
  }
  for (const std::string& name : pivot.page_fields()) {
    spec->add_page_fields(name);
  }
}

void SheetFold::size_empty_tables() {
  for (const auto& [sheet_index, table_index] : sheet_table_) {
    docv1::TableData* data =
        arena_.document().mutable_tables(table_index)->mutable_data();
    if (data->table_cells_size() > 0) continue;
    data->set_num_rows(0);
    data->set_num_cols(0);
  }
}

void SheetFold::cut_tables_to_used_ranges() {
  for (const auto& [sheet_index, table_index] : sheet_table_) {
    cut_to_used_range(
        arena_.document().mutable_tables(table_index)->mutable_data());
  }
}

bool SheetFold::mark_declared_headers(int sheet_index,
                                      const docv1::TableData& data,
                                      const RowCells& rows, int* marked) {
  // A database range that declares a header names the row outright. The
  // range's sheet is still pending here (names resolve with the anchors),
  // so the pending list is what pairs a range with its sheet.
  // The range is in sheet addresses; the rows are the cut table's.
  bool declared = false;
  const GridOrigin origin = origin_of(data);
  const docv1::Document& document = arena_.document();
  for (const auto& [range_index, range_sheet] : pending_range_sheets_) {
    if (range_sheet != sheet_index
        || range_index >= document.named_ranges_size()) {
      continue;
    }
    const docv1::NamedRange& range = document.named_ranges(range_index);
    if (range.kind() != "database" || !range.has_headers()
        || !range.has_range()) {
      continue;
    }
    declared = true;
    auto found = rows.find(range.range().start().row() - origin.row);
    if (found == rows.end()) continue;
    for (docv1::TableCell* cell : found->second) {
      const int column = cell->start_col_offset_idx() + origin.column;
      if (column < range.range().start().col()
          || column > range.range().end().col()) {
        continue;
      }
      if (!cell->column_header()) (*marked)++;
      cell->set_column_header(true);
    }
  }
  return declared;
}

void SheetFold::mark_inferred_header(docv1::TableData* data,
                                     const RowCells& rows, int* marked) {
  // A lone merged label spanning the used width at the top is a section
  // row, not a header; the band rule reads the rows under it.
  auto it = rows.begin();
  if (it->second.size() == 1 && it->second[0]->col_span() >= 2
      && it->second[0]->col_span() >= data->num_cols()
      && label_cell(*it->second[0])) {
    it->second[0]->set_row_section(true);
    ++it;
  }
  std::vector<SheetRowShape> shapes;
  for (; it != rows.end(); ++it) {
    SheetRowShape shape = sheet_row_shape(it->first, it->second);
    if (shape.coverage > 0) shapes.push_back(shape);
  }
  for (const int row : header_band_rows(shapes)) {
    for (docv1::TableCell* cell : rows.at(row)) {
      if (cell->column_header()) continue;
      cell->set_column_header(true);
      (*marked)++;
    }
  }
}

void SheetFold::mark_header_rows() {
  for (const auto& [sheet_index, table_index] : sheet_table_) {
    docv1::TableData* data =
        arena_.document().mutable_tables(table_index)->mutable_data();
    RowCells rows;
    for (docv1::TableCell& cell : *data->mutable_table_cells()) {
      rows[cell.start_row_offset_idx()].push_back(&cell);
    }
    if (rows.empty()) continue;
    int marked = 0;
    if (!mark_declared_headers(sheet_index, *data, rows, &marked)) {
      const int before = marked;
      mark_inferred_header(data, rows, &marked);
      if (marked > before) {
        // The heuristic decided something downstream treats as fact; a
        // database range declaring the header would have made it one. The
        // guess is kept, and named, per the no-silent-defaults rule. Say
        // which case holds: fully inferred, or inferred on top of a
        // declaration that only partially covered the header rows.
        arena_.warn("sheet '" + label(sheet_index)
                    + "': header row inferred by the labels-over-data band "
                      "rule; "
                    + (before > 0
                           ? "a database range declares only part of it"
                           : "no database range declares it"));
      }
    }
    if (marked > 0) {
      data_counters().sheet_header_rows.fetch_add(1, std::memory_order_relaxed);
      data_log("sheet " + label(sheet_index) + ": header row marked ("
               + std::to_string(marked) + " cells)");
    }
  }
}

void SheetFold::resolve_named_range_sheets() {
  for (const auto& [range_index, sheet_index] : pending_range_sheets_) {
    const std::string sheet = label(sheet_index);
    if (sheet.empty()
        || range_index >= arena_.document().named_ranges_size()) {
      continue;
    }
    docv1::GridSpan* span =
        arena_.document().mutable_named_ranges(range_index)->mutable_range();
    span->mutable_start()->set_sheet(sheet);
    span->mutable_end()->set_sheet(sheet);
  }
}

}  // namespace grparse::office_fold
