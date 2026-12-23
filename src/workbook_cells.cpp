#include "grparse/workbook_cells.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>

#include "grparse/office_fold/grid_cells.h"
#include "grparse/office_fold/sheet_header_band.h"

namespace docv1 = ai::pipestream::document::v1;

namespace grparse {
namespace {

using Position = std::pair<int, int>;

Position position_of(const docv1::TableCell& cell) {
  return {cell.start_row_offset_idx(), cell.start_col_offset_idx()};
}

// The cell's sheet address: its grid position plus its table's origin.
Position address_of(const docv1::TableCell& cell, const office_fold::GridOrigin& origin) {
  return {cell.start_row_offset_idx() + origin.row,
          cell.start_col_offset_idx() + origin.column};
}

// Moves a cell from its place in a cut table to its sheet address.
void move_to_address(docv1::TableCell* cell, const office_fold::GridOrigin& origin) {
  cell->set_start_row_offset_idx(cell->start_row_offset_idx() + origin.row);
  cell->set_end_row_offset_idx(cell->end_row_offset_idx() + origin.row);
  cell->set_start_col_offset_idx(cell->start_col_offset_idx() + origin.column);
  cell->set_end_col_offset_idx(cell->end_col_offset_idx() + origin.column);
}

void set_spans(docv1::TableCell* cell, int rows, int columns) {
  cell->set_row_span(rows);
  cell->set_col_span(columns);
  cell->set_end_row_offset_idx(cell->start_row_offset_idx() + rows);
  cell->set_end_col_offset_idx(cell->start_col_offset_idx() + columns);
}

// The direct table of every SHEET group under the body, by sheet name. A
// sheet group holds exactly one table; a second one (never produced by
// either fold) is left alone rather than guessed at. A sheet group deeper
// down is a sheet of a workbook embedded in the document, which can share a
// name with a sheet of the document and is none of them.
std::map<std::string, int> sheet_tables(const docv1::Document& document) {
  std::map<std::string, int> tables;
  std::map<std::string_view, int> by_ref;
  for (int index = 0; index < document.tables_size(); ++index) {
    by_ref.emplace(document.tables(index).self_ref(), index);
  }
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.label() != docv1::GROUP_LABEL_SHEET) continue;
    if (group.parent().ref() != "#/body") continue;
    for (const docv1::RefItem& child : group.children()) {
      const auto found = by_ref.find(child.ref());
      if (found == by_ref.end()) continue;
      tables.emplace(group.name(), found->second);
      break;
    }
  }
  return tables;
}

// True when calamine's value names the number libreoffice read. calamine
// states an integer cell as an integer and libreoffice states every number
// as a double, so an integer agrees with the double that holds exactly it.
// The comparison is made in integers: an integer a double cannot hold (past
// 2^53) is not the rounded double beside it.
bool states_number(const docv1::CellValue& calamine, double number) {
  switch (calamine.kind_case()) {
    case docv1::CellValue::kNumber:
      return calamine.number() == number;
    case docv1::CellValue::kInteger: {
      // Doubles from -2^63 up to, not including, 2^63 convert to int64
      // without overflow; a double with a fraction equals no integer.
      constexpr double kLimit = 9223372036854775808.0;
      if (!(number >= -kLimit && number < kLimit) || number != std::trunc(number)) return false;
      return static_cast<int64_t>(number) == calamine.integer() &&
             static_cast<double>(calamine.integer()) == number;
    }
    default:
      return false;
  }
}

// Seconds since the Unix epoch of a sheet date's wall-clock fields, a missing
// time being midnight.
int64_t wall_clock_seconds(const docv1::CivilDateTime& when) {
  const std::chrono::sys_days day = std::chrono::year(when.year()) / std::chrono::month(when.month())
      / std::chrono::day(when.day());
  return std::chrono::duration_cast<std::chrono::seconds>(day.time_since_epoch()).count()
      + int64_t{when.hour()} * 3600 + int64_t{when.minute()} * 60 + when.second();
}

// True when the two readers name the same moment. A stored date can have a
// fraction of a second, which one reader rounds and the other cuts off. Where
// that makes it another day, the display says another day than the value.
bool same_datetime(const docv1::CivilDateTime& a, const docv1::CivilDateTime& b) {
  return a.day() == b.day() && std::abs(wall_clock_seconds(a) - wall_clock_seconds(b)) <= 1;
}

// The numbers of the first time of day in the display, written with colons:
// two of them, or three. None when it has no such time.
std::vector<int64_t> clock_numbers(std::string_view display) {
  const auto digit = [](char c) { return c >= '0' && c <= '9'; };
  std::vector<int64_t> numbers;
  size_t at = 0;
  while (at < display.size() && numbers.size() < 3) {
    if (!digit(display[at])) {
      // A colon with a digit after it goes on with the time.
      const bool goes_on = display[at] == ':' && !numbers.empty() && at + 1 < display.size() && digit(display[at + 1]);
      if (!goes_on && numbers.size() > 1) break;
      if (!goes_on) numbers.clear();
      ++at;
      continue;
    }
    int64_t number = 0;
    const auto [end, error] = std::from_chars(display.data() + at, display.data() + display.size(), number);
    if (error != std::errc()) return {};
    numbers.push_back(number);
    at = static_cast<size_t>(end - display.data());
  }
  if (numbers.size() < 2) numbers.clear();
  return numbers;
}

// True when the format code has the field: not in a quoted text, nor in a tag
// for a language or a currency.
bool has_field(std::string_view format, char small) {
  while (!format.empty()) {
    const bool quoted = format.front() == '"';
    if (quoted || format.starts_with("[$")) {
      const size_t end = format.find(quoted ? '"' : ']', 1);
      if (end == std::string_view::npos) return false;
      format.remove_prefix(end + 1);
      continue;
    }
    if (format.front() == small || format.front() == small - 'a' + 'A') return true;
    format.remove_prefix(1);
  }
  return false;
}

// True when the display says the moment of the value. A sum of times is often
// a hair under the minute it stands for: the value is rounded to it, while the
// display is cut off to the minute, the hour or the day before.
bool shows_moment(const std::string& display, const std::string& format,
                  const docv1::CivilDateTime& when) {
  if (!has_field(format, 'h') && !has_field(format, 's')) {
    // Only a cut across midnight shows another day.
    return when.hour() != 0 || when.minute() != 0 || when.second() != 0;
  }
  const std::vector<int64_t> shown = clock_numbers(display);
  if (shown.empty()) return false;
  // Twelve and twenty-four hours, and hours counted past a day, are alike here.
  if (has_field(format, 'h')) {
    return shown[0] % 12 == when.hour() % 12 && shown[1] == when.minute()
        && (shown.size() < 3 || shown[2] == when.second());
  }
  return shown.size() == 2 && shown[0] % 60 == when.minute() && shown[1] == when.second();
}

// True when no display of the date is the document's own: its number format
// follows the reader's own locale, so the same file shows 1/2/24 in one
// country and 02.01.2024 in another. Those are built-in formats known by their
// id, and formats that name the system's long date or time. Without an id (a
// format whose reader states none) it cannot be told.
bool may_follow_locale(const docv1::CellValue& value) {
  if (!value.has_number_format_id()) return true;
  const uint32_t id = value.number_format_id();
  if (id == 14 || id == 22 || (id >= 27 && id <= 36) || (id >= 50 && id <= 58)) return true;
  std::string code = value.number_format();
  std::ranges::transform(code, code.begin(), [](char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  });
  return std::ranges::any_of(
      std::initializer_list<std::string_view>{"[$-f800]", "[$-f400]", "[$-x-sysdate]",
                                              "[$-x-systime]"},
      [&code](std::string_view system) { return code.contains(system); });
}

// Refs of calamine's pictures to the refs they have in the merged document.
using PictureRefs = std::map<std::string, std::string>;

// One cell of the adopted table: calamine's text and value over the
// libreoffice cell at the same place when there is one, which keeps that
// cell's presentation (alignment, a cell's anchored ref, a number format,
// a formula's source). Inline runs index into libreoffice's text, so they
// survive only when the two texts agree. The one cell calamine does not
// override is a formula it read no result for.
docv1::TableCell adopted_cell(const docv1::TableCell& calamine,
                              const docv1::TableCell* libre) {
  // A picture inside the cell is its whole content; libreoffice sees only an
  // error there.
  if (libre == nullptr || calamine.has_ref()) return calamine;
  docv1::TableCell cell = *libre;
  // Placement is calamine's: its spans are the merges it read, and a cell
  // libreoffice spanned is respanned below only for a format calamine reads
  // no merges from.
  cell.set_start_row_offset_idx(calamine.start_row_offset_idx());
  cell.set_start_col_offset_idx(calamine.start_col_offset_idx());
  set_spans(&cell, std::max(1, calamine.row_span()), std::max(1, calamine.col_span()));
  cell.set_column_header(false);
  cell.set_row_header(false);
  cell.set_row_section(false);
  // Preserve a source display string only when both readers agree on the
  // value. A date the import made of a text, or a genuinely different number,
  // must still yield to calamine's stored value.
  const bool same_formatted_number = libre->has_value() && calamine.has_value()
      && libre->value().has_number_format()
      && libre->value().kind_case() == docv1::CellValue::kNumber
      && states_number(calamine.value(), libre->value().number());
  // The same for a date whose format is the document's own.
  const bool same_formatted_date = libre->has_value() && calamine.has_value()
      && libre->value().has_number_format() && libre->value().has_datetime()
      && calamine.value().has_datetime()
      && same_datetime(calamine.value().datetime(), libre->value().datetime())
      && !may_follow_locale(calamine.value())
      // calamine writes a time beside the date when the stored value has one. A
      // whole day has nothing to cut off.
      && (!calamine.text().contains(':')
          || shows_moment(libre->text(), calamine.value().has_number_format() ? calamine.value().number_format()
                                                                              : libre->value().number_format(),
                          calamine.value().datetime()));
  // A formula calamine has no result for is one the file stores with no
  // cached value. That is not a stored value to prefer over libreoffice's:
  // libreoffice computed the result when it loaded the file, and an empty
  // text here would erase it.
  const bool uncached_formula = calamine.text().empty() && calamine.has_value()
      && calamine.value().kind_case() == docv1::CellValue::KIND_NOT_SET
      && calamine.value().has_formula_source();
  if (!same_formatted_number && !same_formatted_date && !uncached_formula) {
    if (cell.text() != calamine.text()) cell.clear_spans();
    cell.set_text(calamine.text());
  }
  std::optional<std::string> number_format;
  std::optional<std::string> formula;
  if (libre->has_value()) {
    if (libre->value().has_number_format()) number_format = libre->value().number_format();
    if (libre->value().has_formula_source()) formula = libre->value().formula_source();
    else if (libre->value().kind_case() == docv1::CellValue::kFormula) {
      formula = libre->value().formula();
    }
  }
  // The computed result stays in `kind`; calamine's account of the cell (its
  // source, its style) joins it.
  if (uncached_formula) cell.mutable_value()->MergeFrom(calamine.value());
  else if (calamine.has_value()) *cell.mutable_value() = calamine.value();
  else cell.clear_value();
  if (number_format && !cell.value().has_number_format()) {
    cell.mutable_value()->set_number_format(*number_format);
  }
  // Keep the primary's formula source, but retain calamine's cached value.
  // A calamine-only cell already carries its own formula_source.
  if (formula) cell.mutable_value()->set_formula_source(*formula);
  return cell;
}

// Replaces the cells of `libre` with calamine's reading of the same sheet,
// keeping libreoffice's merged areas where calamine reported none. Each
// table is cut to its own used range, so the two are laid over each other
// at their sheet addresses, and the result is cut to the cells it holds.
void adopt_table(const docv1::TableData& calamine, const PictureRefs& pictures,
                 docv1::TableData* libre) {
  const office_fold::GridOrigin calamine_origin = office_fold::origin_of(calamine);
  const office_fold::GridOrigin libre_origin = office_fold::origin_of(*libre);
  std::map<Position, const docv1::TableCell*> libre_cells;
  std::vector<MergedArea> libre_merges;
  for (const docv1::TableCell& cell : libre->table_cells()) {
    const Position address = address_of(cell, libre_origin);
    libre_cells.emplace(address, &cell);
    if (cell.row_span() > 1 || cell.col_span() > 1) {
      libre_merges.push_back({address.first, address.second, std::max(1, cell.row_span()),
                              std::max(1, cell.col_span())});
    }
  }
  const bool calamine_merges = std::ranges::any_of(
      calamine.table_cells(),
      [](const docv1::TableCell& cell) { return cell.row_span() > 1 || cell.col_span() > 1; });

  // The adopted cells, at their sheet addresses.
  docv1::TableData adopted;
  for (const docv1::TableCell& cell : calamine.table_cells()) {
    const auto found = libre_cells.find(address_of(cell, calamine_origin));
    docv1::TableCell* placed = adopted.add_table_cells();
    *placed = adopted_cell(cell, found == libre_cells.end() ? nullptr : found->second);
    move_to_address(placed, calamine_origin);
    if (cell.has_ref()) placed->mutable_ref()->set_ref(pictures.at(cell.ref().ref()));
  }
  // A libreoffice cell with no text of its own still matters when it anchors
  // something (a picture or a control placed in the cell).
  std::set<Position> placed;
  for (const docv1::TableCell& cell : adopted.table_cells()) placed.insert(position_of(cell));
  for (const docv1::TableCell& cell : libre->table_cells()) {
    if (cell.has_ref() && !placed.contains(address_of(cell, libre_origin))) {
      docv1::TableCell* kept = adopted.add_table_cells();
      *kept = cell;
      move_to_address(kept, libre_origin);
      kept->set_column_header(false);
      kept->set_row_header(false);
      kept->set_row_section(false);
    }
  }
  // calamine's spans came with its cells; libreoffice's fill in only for a
  // format calamine reads no merges from (ODS, XLSB).
  if (!calamine_merges) apply_merged_areas(&adopted, libre_merges);

  // The sheet's extent, in sheet rows and columns.
  int rows = calamine.num_rows() + calamine_origin.row;
  int columns = calamine.num_cols() + calamine_origin.column;
  for (const docv1::TableCell& cell : adopted.table_cells()) {
    rows = std::max(rows, cell.end_row_offset_idx());
    columns = std::max(columns, cell.end_col_offset_idx());
  }
  libre->mutable_table_cells()->Swap(adopted.mutable_table_cells());
  libre->set_num_rows(rows);
  libre->set_num_cols(columns);
  libre->clear_grid();
  libre->clear_origin();
  *libre->mutable_declared_tables() = calamine.declared_tables();
  // A column schema describes libreoffice's columns, from its origin column
  // on; it no longer fits when calamine's sheet is a different width.
  if (libre->columns_size() + libre_origin.column != columns) libre->clear_columns();
  office_fold::cut_to_used_range(libre, libre_origin.column);
}

// Whether `position` lies inside `area`, other than at its top-left cell.
// The sums are 64-bit: an area reported across the 32-bit grid must not
// wrap.
bool covered_by(const MergedArea& area, Position position) {
  const auto [row, column] = position;
  if (row == area.row && column == area.column) return false;
  return row >= area.row &&
         static_cast<int64_t>(row) < static_cast<int64_t>(area.row) + area.rows &&
         column >= area.column &&
         static_cast<int64_t>(column) < static_cast<int64_t>(area.column) + area.columns;
}

// Copies the pictures calamine placed inside the cells of `table` to
// `merged`, under the table with index `target`.
PictureRefs adopt_cell_pictures(const docv1::Document& calamine, const docv1::TableItem& table,
                                int target, docv1::Document* merged) {
  PictureRefs refs;
  for (const docv1::PictureItem& picture : calamine.pictures()) {
    if (picture.parent().ref() != table.self_ref()) continue;
    const std::string ref = "#/pictures/" + std::to_string(merged->pictures_size());
    docv1::TableItem* parent = merged->mutable_tables(target);
    docv1::PictureItem* copy = merged->add_pictures();
    *copy = picture;
    copy->set_self_ref(ref);
    copy->mutable_parent()->set_ref(parent->self_ref());
    parent->add_children()->set_ref(ref);
    refs.emplace(picture.self_ref(), ref);
  }
  return refs;
}

}  // namespace

void apply_merged_areas(docv1::TableData* data, const std::vector<MergedArea>& areas) {
  if (areas.empty()) return;
  std::map<Position, int> index_at;
  for (int index = 0; index < data->table_cells_size(); ++index) {
    index_at.emplace(position_of(data->table_cells(index)), index);
  }
  // Bound each area's scan by min(area size, placed cells): small areas look
  // up their coordinates directly; vast areas scan only placed cells in row
  // range so neither many tiny areas nor one huge area stalls.
  constexpr int64_t kRowCap = static_cast<int64_t>(std::numeric_limits<int>::max()) + 1;
  std::set<int> covered;
  for (const MergedArea& area : areas) {
    if (area.rows < 1 || area.columns < 1 || (area.rows == 1 && area.columns == 1)) continue;
    const auto top_left = index_at.find({area.row, area.column});
    if (top_left == index_at.end()) continue;
    set_spans(data->mutable_table_cells(top_left->second), area.rows, area.columns);
    const int64_t end_row = static_cast<int64_t>(area.row) + area.rows;
    const int64_t end_col = static_cast<int64_t>(area.column) + area.columns;
    const uint64_t area_rows = static_cast<uint64_t>(area.rows);
    const uint64_t area_cols = static_cast<uint64_t>(area.columns);
    const bool iterate_area =
        area_rows <= index_at.size() && area_cols <= index_at.size() / area_rows;
    if (iterate_area) {
      const int64_t row_limit = std::min(end_row, kRowCap);
      const int64_t col_limit = std::min(end_col, kRowCap);
      for (int64_t r = area.row; r < row_limit; ++r) {
        for (int64_t c = area.column; c < col_limit; ++c) {
          if (r == area.row && c == area.column) continue;
          const auto found = index_at.find({static_cast<int>(r), static_cast<int>(c)});
          if (found != index_at.end()) covered.insert(found->second);
        }
      }
    } else {
      for (auto it = index_at.lower_bound({area.row, area.column});
           it != index_at.end() && static_cast<int64_t>(it->first.first) < end_row;
           ++it) {
        if (covered_by(area, it->first)) covered.insert(it->second);
      }
    }
  }
  if (covered.empty()) return;
  google::protobuf::RepeatedPtrField<docv1::TableCell> kept;
  for (int index = 0; index < data->table_cells_size(); ++index) {
    if (!covered.contains(index)) *kept.Add() = std::move(*data->mutable_table_cells(index));
  }
  data->mutable_table_cells()->Swap(&kept);
}

int mark_sheet_header(docv1::TableData* data) {
  if (!data->declared_tables().empty()) {
    // A declared range is in sheet addresses; the cells are the cut table's.
    const office_fold::GridOrigin origin = office_fold::origin_of(*data);
    int marked = 0;
    for (auto& cell : *data->mutable_table_cells()) {
      const auto [row, column] = address_of(cell, origin);
      cell.set_column_header(false);
      cell.set_row_section(false);
      for (const auto& table : data->declared_tables()) {
        const auto& first = table.range().start();
        const auto& last = table.range().end();
        const int64_t header_end = std::min<int64_t>(
            static_cast<int64_t>(last.row()) + 1,
            static_cast<int64_t>(first.row()) + table.header_row_count());
        if (row >= first.row() && row < header_end && column >= first.col()
            && column <= last.col()) {
          cell.set_column_header(true);
          ++marked;
          break;
        }
      }
    }
    // A sheet can contain several separately named tables. Only a single
    // width-spanning declaration describes the sheet table's whole schema.
    if (data->declared_tables_size() == 1) {
      const auto& table = data->declared_tables(0);
      if (table.range().start().col() == origin.column
          && static_cast<int64_t>(table.range().end().col()) + 1
                 == static_cast<int64_t>(origin.column) + data->num_cols()
          && table.columns_size() == data->num_cols()) {
        while (data->columns_size() < data->num_cols()) data->add_columns();
        for (int i = 0; i < table.columns_size(); ++i) {
          data->mutable_columns(i)->set_name(table.columns(i));
        }
      }
    }
    return marked;
  }
  std::map<int, std::vector<docv1::TableCell*>> rows;
  for (docv1::TableCell& cell : *data->mutable_table_cells()) {
    cell.set_column_header(false);
    cell.set_row_section(false);
    rows[cell.start_row_offset_idx()].push_back(&cell);
  }
  if (rows.empty()) return 0;
  // A lone merged label spanning the used width at the top is a section
  // row, not a header; the band rule reads the rows under it.
  auto it = rows.begin();
  if (it->second.size() == 1 && it->second[0]->col_span() >= 2
      && it->second[0]->col_span() >= data->num_cols()
      && office_fold::label_cell(*it->second[0])) {
    it->second[0]->set_row_section(true);
    ++it;
  }
  std::vector<office_fold::SheetRowShape> shapes;
  for (; it != rows.end(); ++it) {
    office_fold::SheetRowShape shape = office_fold::sheet_row_shape(it->first, it->second);
    if (shape.coverage > 0) shapes.push_back(shape);
  }
  int marked = 0;
  for (const int row : office_fold::header_band_rows(shapes)) {
    for (docv1::TableCell* cell : rows.at(row)) {
      cell->set_column_header(true);
      ++marked;
    }
  }
  return marked;
}

int adopt_calamine_cells(const docv1::Document& calamine,
                         const std::vector<IncompleteSheet>& incomplete,
                         docv1::Document* merged, std::vector<Warning>* warnings) {
  const std::map<std::string, int> targets = sheet_tables(*merged);
  // A sheet calamine did not read to its end keeps the cells it has: the
  // part calamine holds (which may be nothing) would replace a whole sheet
  // with fewer cells. The warning names the table, so a consumer knows by
  // code which sheets are the first reader's and which are calamine's.
  std::set<std::string_view> held_back;
  for (const IncompleteSheet& sheet : incomplete) {
    held_back.insert(sheet.name);
    const auto target = targets.find(sheet.name);
    if (target == targets.end()) continue;
    const docv1::TableItem& table = merged->tables(target->second);
    const std::string reader =
        table.source_size() > 0 && table.source(0).has_collector()
            ? table.source(0).collector().collector()
            : "the first reader";
    // A status can fail with no words of its own; the sentence stands
    // without them.
    const std::string why = sheet.reason.empty() ? "" : " (" + sheet.reason + ")";
    warnings->push_back(
        Warning(docv1::WARNING_CODE_SHEET_CELLS_NOT_ADOPTED,
                "sheet '" + sheet.name + "': calamine did not read it to the end" + why
                    + ", so its cells were not adopted; the sheet keeps " + reader
                    + "'s cells")
            .on_item(table.self_ref()));
  }
  int adopted = 0;
  for (const auto& [sheet, calamine_index] : sheet_tables(calamine)) {
    const auto target = targets.find(sheet);
    if (target == targets.end()) {
      warnings->push_back("sheet '" + sheet
                          + "': calamine read it but the document has no sheet table "
                            "for it, so its cells were left out");
      continue;
    }
    if (held_back.contains(sheet)) continue;
    docv1::TableItem* table = merged->mutable_tables(target->second);
    // Kept by sheet address: the adoption can move the table's origin.
    std::set<Position> libre_header;
    const office_fold::GridOrigin before = office_fold::origin_of(table->data());
    for (const docv1::TableCell& cell : table->data().table_cells()) {
      if (cell.column_header()) libre_header.insert(address_of(cell, before));
    }
    const docv1::TableItem& reading = calamine.tables(calamine_index);
    const PictureRefs pictures = adopt_cell_pictures(calamine, reading, target->second, merged);
    adopt_table(reading.data(), pictures, table->mutable_data());
    // The calamine fold already named the inference when it marked a band
    // over these cells, so the mark is not reported a second time here.
    // When the band finds nothing, libreoffice's header stands: a database
    // range can declare a header the rule would not infer.
    if (mark_sheet_header(table->mutable_data()) == 0
        && table->data().declared_tables().empty()) {
      const office_fold::GridOrigin after = office_fold::origin_of(table->data());
      for (docv1::TableCell& cell : *table->mutable_data()->mutable_table_cells()) {
        if (libre_header.contains(address_of(cell, after))) cell.set_column_header(true);
      }
    }
    // The cells are calamine's now; the item keeps libreoffice's account of
    // where the table sits.
    docv1::SourceType source;
    source.mutable_collector()->set_collector("calamine");
    table->mutable_source()->Add(std::move(source));
    std::rotate(table->mutable_source()->rbegin(), table->mutable_source()->rbegin() + 1,
                table->mutable_source()->rend());
    ++adopted;
  }
  return adopted;
}

}  // namespace grparse
