// Calamine is the primary reader of workbook cells: a routed workbook's
// sheet tables keep libreoffice's item (its place, its refs) and take
// calamine's cells. Each case builds the two collector documents by hand,
// the way the two folds shape them, and checks the merged result: values
// and text are calamine's, a merged area libreoffice saw survives when
// calamine reports none, calamine's own merges win when it has them, the
// header band is marked over the adopted cells, a sheet with no table to
// land in is named, not dropped silently, and a sheet calamine did not read
// to its end keeps libreoffice's cells under a typed warning.

#include <chrono>
#include <cstdint>
#include <limits>
#include <print>
#include <string>
#include <vector>

#include <google/protobuf/util/message_differencer.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/collector_coordinator.h"
#include "grparse/workbook_cells.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using grparse_test::require;
using grparse_test::require_equal;

// A workbook document with one sheet group per name, each holding one
// table, built the way both folds lay a sheet out.
class Workbook {
 public:
  explicit Workbook(std::string collector) : collector_(std::move(collector)) {}

  docv1::TableData* sheet(const std::string& name) {
    const int group_index = document_.groups_size();
    docv1::GroupItem* group = document_.add_groups();
    group->set_self_ref("#/groups/" + std::to_string(group_index));
    group->mutable_parent()->set_ref("#/body");
    group->set_name(name);
    group->set_label(docv1::GROUP_LABEL_SHEET);
    document_.mutable_body()->add_children()->set_ref(group->self_ref());
    docv1::TableItem* table = document_.add_tables();
    table->set_self_ref("#/tables/" + std::to_string(document_.tables_size() - 1));
    table->mutable_parent()->set_ref(group->self_ref());
    table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
    table->add_source()->mutable_collector()->set_collector(collector_);
    group->add_children()->set_ref(table->self_ref());
    return table->mutable_data();
  }

  docv1::Document& document() { return document_; }

 private:
  std::string collector_;
  docv1::Document document_;
};

docv1::TableCell* text(docv1::TableData* data, int row, int column, const std::string& value,
                       int columns = 1) {
  docv1::TableCell* cell = data->add_table_cells();
  cell->set_start_row_offset_idx(row);
  cell->set_end_row_offset_idx(row + 1);
  cell->set_start_col_offset_idx(column);
  cell->set_end_col_offset_idx(column + columns);
  cell->set_row_span(1);
  cell->set_col_span(columns);
  cell->set_text(value);
  data->set_num_rows(std::max(data->num_rows(), row + 1));
  data->set_num_cols(std::max(data->num_cols(), column + columns));
  return cell;
}

docv1::TableCell* number(docv1::TableData* data, int row, int column, double value,
                         const std::string& display) {
  docv1::TableCell* cell = text(data, row, column, display);
  cell->mutable_value()->set_number(value);
  return cell;
}

const docv1::TableCell* at(const docv1::TableData& data, int row, int column) {
  for (const docv1::TableCell& cell : data.table_cells()) {
    if (cell.start_row_offset_idx() == row && cell.start_col_offset_idx() == column) {
      return &cell;
    }
  }
  return nullptr;
}

// A report sheet as libreoffice folds it: a merged title over the width, a
// header, and records whose amounts it displays with two decimals and whose
// reference text it turned into a date.
void report_libre(docv1::TableData* data) {
  text(data, 0, 0, "Expenditure over threshold", 3);
  text(data, 1, 0, "Supplier")->set_column_header(true);
  text(data, 1, 1, "Reference")->set_column_header(true);
  text(data, 1, 2, "Amount")->set_column_header(true);
  text(data, 2, 0, "NEMS");
  docv1::TableCell* misread = text(data, 2, 1, "2016-01-31");
  misread->mutable_value()->mutable_datetime()->set_year(2016);
  number(data, 2, 2, 3495, "3495.00")->mutable_value()->set_number_format("0.00");
  text(data, 3, 0, "BMI");
  text(data, 3, 1, "1-31-16");
  number(data, 3, 2, 30697.43, "30697.43")->mutable_value()->set_number_format("0.00");
}

// The same sheet as calamine reads it: the stored values, no merge (an ODS
// read reports none), the reference text as written.
void report_calamine(docv1::TableData* data) {
  text(data, 0, 0, "Expenditure over threshold");
  text(data, 1, 0, "Supplier");
  text(data, 1, 1, "Reference");
  text(data, 1, 2, "Amount");
  text(data, 2, 0, "NEMS");
  text(data, 2, 1, "1-31-16");
  number(data, 2, 2, 3495, "3495");
  text(data, 3, 0, "BMI");
  text(data, 3, 1, "1-31-16");
  number(data, 3, 2, 30697.43, "30697.43");
  data->set_num_cols(3);
}

void verify_values_and_text_are_calamine() {
  Workbook libre("libreoffice");
  report_libre(libre.sheet("Report"));
  Workbook calamine("calamine");
  report_calamine(calamine.sheet("Report"));
  std::vector<grparse::Warning> warnings;
  const int adopted =
      grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  require_equal(adopted, 1, "sheet tables adopted");
  require(warnings.empty(), "no warning for a sheet both read");
  const docv1::TableItem& table = libre.document().tables(0);
  const docv1::TableCell* reference = at(table.data(), 2, 1);
  require(reference != nullptr, "the reference cell is placed");
  require_equal(reference->text(), std::string("1-31-16"), "reference text");
  require(!reference->has_value(), "a text cell carries no date value");
  const docv1::TableCell* amount = at(table.data(), 2, 2);
  require_equal(amount->text(), std::string("3495.00"), "equal numeric value keeps the source display");
  require_equal(amount->value().number(), 3495.0, "amount value");
  require_equal(amount->value().number_format(), std::string("0.00"),
                "libreoffice's number format stays");
  require_equal(table.source(0).collector().collector(), std::string("calamine"),
                "the table names calamine first");
  require_equal(table.source(1).collector().collector(), std::string("libreoffice"),
                "and keeps libreoffice");
}

void verify_libre_merges_fill_in_for_calamine() {
  Workbook libre("libreoffice");
  report_libre(libre.sheet("Report"));
  Workbook calamine("calamine");
  report_calamine(calamine.sheet("Report"));
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const docv1::TableData& data = libre.document().tables(0).data();
  const docv1::TableCell* title = at(data, 0, 0);
  require_equal(title->col_span(), 3, "the title keeps libreoffice's span");
  require_equal(title->end_col_offset_idx(), 3, "and its end offset");
  require(title->row_section(), "a lone merged title is a section row");
  for (int column = 0; column < 3; ++column) {
    require(at(data, 1, column)->column_header(), "the header line is marked");
  }
  require(!at(data, 2, 0)->column_header(), "records are not header");
}

void verify_calamine_merges_win() {
  Workbook libre("libreoffice");
  docv1::TableData* libre_data = libre.sheet("S");
  text(libre_data, 0, 0, "Group", 2);
  text(libre_data, 1, 0, "a");
  text(libre_data, 1, 1, "b");
  number(libre_data, 2, 0, 1, "1");
  number(libre_data, 2, 1, 2, "2");
  Workbook calamine("calamine");
  docv1::TableData* calamine_data = calamine.sheet("S");
  text(calamine_data, 0, 0, "Group");
  text(calamine_data, 1, 0, "a");
  text(calamine_data, 1, 1, "b");
  number(calamine_data, 2, 0, 1, "1");
  number(calamine_data, 2, 1, 2, "2");
  // calamine read a different merge: the label over rows 0 and 1 of column 0.
  grparse::apply_merged_areas(calamine_data, {{0, 0, 2, 1}});
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const docv1::TableData& data = libre.document().tables(0).data();
  require_equal(at(data, 0, 0)->row_span(), 2, "calamine's row span");
  require_equal(at(data, 0, 0)->col_span(), 1, "libreoffice's column span is not applied");
  require(at(data, 1, 0) == nullptr, "the covered cell is dropped");
  require(at(data, 1, 1) != nullptr, "a cell outside the area stays");
}

void verify_apply_merged_areas() {
  docv1::TableData data;
  text(&data, 0, 0, "Title");
  text(&data, 0, 1, "");
  text(&data, 2, 0, "x");
  grparse::apply_merged_areas(&data, {{0, 0, 1, 2}, {1, 0, 2, 2}});
  require_equal(data.table_cells_size(), 2, "the covered cell of the first area is dropped");
  require_equal(at(data, 0, 0)->col_span(), 2, "the title spans two columns");
  require(at(data, 1, 0) == nullptr, "a blank merge places nothing");
  require_equal(at(data, 2, 0)->row_span(), 1, "a cell below a blank merge keeps its span");
}

// A merged area is the collector's word: the wire can size one across the
// whole 32-bit grid, by mistake or on purpose. Applying it must visit the
// cells placed inside the area, never every slot of it, or one such range
// holds the parse for good.
void verify_vast_merged_area_visits_only_its_cells() {
  docv1::TableData data;
  text(&data, 0, 0, "Title");
  text(&data, 0, 1, "");
  text(&data, 3, 2, "x");
  constexpr int kEdge = std::numeric_limits<int32_t>::max();
  grparse::apply_merged_areas(&data, {{0, 0, kEdge, kEdge}});
  require_equal(data.table_cells_size(), 1, "every other cell lies inside the area");
  require_equal(at(data, 0, 0)->row_span(), kEdge, "the title takes the area's row span");
  require_equal(at(data, 0, 0)->col_span(), kEdge, "and its column span");
}

void verify_many_small_merged_areas_stay_fast() {
  constexpr int kRows = 10000;
  docv1::TableData data;
  std::vector<grparse::MergedArea> areas;
  areas.reserve(kRows);
  for (int row = 0; row < kRows; ++row) {
    text(&data, row, 0, "k");
    text(&data, row, 1, "");
    areas.push_back({row, 0, 1, 2});
  }
  const auto started = std::chrono::steady_clock::now();
  grparse::apply_merged_areas(&data, areas);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(elapsed < std::chrono::seconds(5), "many small merged areas stay fast");
  require_equal(data.table_cells_size(), kRows, "one kept cell per merged row");
  for (int row : {0, 5000, kRows - 1}) {
    const docv1::TableCell* kept = at(data, row, 0);
    require(kept != nullptr && kept->row_span() == 1 && kept->col_span() == 2,
            "row keeps top-left 1x2 spans");
    require(at(data, row, 1) == nullptr, "covered right cell is removed");
  }
}

void verify_sheet_without_table_is_named() {
  Workbook libre("libreoffice");
  report_libre(libre.sheet("Report"));
  Workbook calamine("calamine");
  report_calamine(calamine.sheet("Report"));
  text(calamine.sheet("Hidden"), 0, 0, "x");
  std::vector<grparse::Warning> warnings;
  const int adopted =
      grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  require_equal(adopted, 1, "only the matched sheet is adopted");
  require_equal(warnings.size(), size_t{1}, "the unmatched sheet is named");
  require(warnings[0].message.contains("'Hidden'"), "by its name");
}

// A sheet calamine did not read to its end is not adopted, whether a part
// of it arrived or none did: the table keeps every cell it had, and the
// warning that says so names the table by ref, the reader whose cells stand
// and the reason, under the code a consumer acts on.
void verify_incomplete_sheet_keeps_the_first_reader_cells() {
  Workbook libre("libreoffice");
  report_libre(libre.sheet("Report"));
  report_libre(libre.sheet("Unread"));
  text(libre.sheet("Whole"), 0, 0, "as libreoffice read it");
  Workbook calamine("calamine");
  // The part of Report that arrived before its read stopped.
  text(calamine.sheet("Report"), 0, 0, "Expenditure over threshold");
  text(calamine.sheet("Whole"), 0, 0, "as calamine read it");
  const docv1::Document before = libre.document();
  std::vector<grparse::Warning> warnings;
  const int adopted = grparse::adopt_calamine_cells(
      calamine.document(),
      {{"Report", "cell table corrupt"}, {"Unread", "worker died"}, {"Absent", "worker died"}},
      &libre.document(), &warnings);
  require_equal(adopted, 1, "only the sheet read to its end is adopted");
  using google::protobuf::util::MessageDifferencer;
  require(MessageDifferencer::Equals(libre.document().tables(0), before.tables(0)),
          "a sheet calamine read in part is left exactly as libreoffice read it");
  require(MessageDifferencer::Equals(libre.document().tables(1), before.tables(1)),
          "a sheet calamine never reached is left exactly as libreoffice read it");
  require_equal(at(libre.document().tables(2).data(), 0, 0)->text(),
                std::string("as calamine read it"), "the whole sheet's text");
  require_equal(warnings.size(), size_t{2},
                "one warning per sheet held back; a sheet with no table has none to keep");
  for (size_t index = 0; index < warnings.size(); ++index) {
    require(warnings[index].code == docv1::WARNING_CODE_SHEET_CELLS_NOT_ADOPTED,
            "the warning states its code");
    require_equal(warnings[index].item_ref, "#/tables/" + std::to_string(index),
                  "the table the warning is about");
    require(warnings[index].message.contains("libreoffice's cells"),
            "the words name the reader whose cells stand");
  }
  require(warnings[0].message.contains("'Report'") &&
              warnings[0].message.contains("cell table corrupt"),
          "the words name the sheet and the reason: " + warnings[0].message);
}

// The coordinator hands the leg's own account of what it did not finish to
// the adoption, and the typed warning comes back attributed to calamine.
void verify_coordinator_holds_back_an_incomplete_sheet() {
  std::vector<grparse::PlannedCollector> plan;
  plan.push_back({parsev1::COLLECTOR_LIBREOFFICE, [] {
                    grparse::CollectorOutcome outcome;
                    Workbook libre("libreoffice");
                    report_libre(libre.sheet("Report"));
                    outcome.document = libre.document();
                    outcome.success = true;
                    return outcome;
                  }});
  plan.push_back({parsev1::COLLECTOR_CALAMINE, [] {
                    grparse::CollectorOutcome outcome;
                    Workbook calamine("calamine");
                    text(calamine.sheet("Report"), 0, 0, "Expenditure over threshold");
                    outcome.document = calamine.document();
                    outcome.incomplete_sheets.push_back({"Report", "worker died"});
                    outcome.success = true;
                    return outcome;
                  }, true});
  const grparse::CoordinatorResult result = grparse::run_collectors(std::move(plan), {});
  require_equal(result.succeeded, 2, "both legs merged");
  require_equal(result.document.tables(0).data().table_cells_size(), 10,
                "every cell libreoffice read is still there");
  require_equal(result.warnings.size(), size_t{1}, "the held-back sheet is one warning");
  require(result.warnings[0].first == parsev1::COLLECTOR_CALAMINE &&
              result.warnings[0].second.code == docv1::WARNING_CODE_SHEET_CELLS_NOT_ADOPTED &&
              result.warnings[0].second.item_ref == result.document.tables(0).self_ref(),
          "calamine's warning names the table by code and ref");
}

void verify_coordinator_adopts_calamine_cells() {
  std::vector<grparse::PlannedCollector> plan;
  plan.push_back({parsev1::COLLECTOR_LIBREOFFICE, [] {
                    grparse::CollectorOutcome outcome;
                    Workbook libre("libreoffice");
                    report_libre(libre.sheet("Report"));
                    outcome.document = libre.document();
                    outcome.success = true;
                    return outcome;
                  }});
  plan.push_back({parsev1::COLLECTOR_CALAMINE, [] {
                    grparse::CollectorOutcome outcome;
                    Workbook calamine("calamine");
                    report_calamine(calamine.sheet("Report"));
                    outcome.document = calamine.document();
                    outcome.success = true;
                    return outcome;
                  }, true});
  const grparse::CoordinatorResult result = grparse::run_collectors(std::move(plan), {});
  require_equal(result.succeeded, 2, "both legs merged");
  require_equal(result.document.tables_size(), 1, "one table, not a second copy");
  require_equal(at(result.document.tables(0).data(), 2, 2)->text(), std::string("3495.00"),
                "the merged table retains the source numeric display");
}

void verify_calamine_alone_is_the_body() {
  std::vector<grparse::PlannedCollector> plan;
  plan.push_back({parsev1::COLLECTOR_LIBREOFFICE, [] {
                    grparse::CollectorOutcome outcome;
                    outcome.error = "libreoffice down";
                    return outcome;
                  }});
  plan.push_back({parsev1::COLLECTOR_CALAMINE, [] {
                    grparse::CollectorOutcome outcome;
                    Workbook calamine("calamine");
                    report_calamine(calamine.sheet("Report"));
                    outcome.document = calamine.document();
                    outcome.success = true;
                    return outcome;
                  }, true});
  const grparse::CoordinatorResult result = grparse::run_collectors(std::move(plan), {});
  require_equal(result.succeeded, 1, "calamine merged");
  require_equal(result.document.tables_size(), 1, "its table is the body");
}

void verify_formatted_values_and_formula_caches() {
  Workbook libre("libreoffice");
  auto* left = libre.sheet("S");
  number(left, 0, 0, 0.125, "12.5%")->mutable_value()->set_number_format("0.0%");
  number(left, 0, 1, 1234.5, "$1,234.50")->mutable_value()->set_number_format("$#,##0.00");
  number(left, 0, 2, 9, "9.00")->mutable_value()->set_number_format("0.00");
  text(left, 1, 0, "3")->mutable_value()->set_formula("SUM(A1:A2)");
  // A formula as the libreoffice fold shapes it when the worker states the
  // result: the cached number typed, the source beside it.
  auto* typed = number(left, 1, 2, 1234.5, "$1,234.50");
  typed->mutable_value()->set_number_format("$#,##0.00");
  typed->mutable_value()->set_formula_source("SUM(B1:B1)");
  Workbook calamine("calamine");
  auto* right = calamine.sheet("S");
  number(right, 0, 0, 0.125, "0.125");
  number(right, 0, 1, 1234.5, "1234.5");
  number(right, 0, 2, 10, "10");
  auto* formula = number(right, 1, 0, 3, "3");
  formula->mutable_value()->set_formula_source("SUM(A1:A2)");
  auto* only = number(right, 1, 1, 42, "42");
  only->mutable_value()->set_formula_source("6*7");
  number(right, 1, 2, 1234.5, "1234.5")->mutable_value()->set_formula_source("SUM(B1:B1)");
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const auto& result = libre.document().tables(0).data();
  require_equal(at(result, 0, 0)->text(), std::string("12.5%"), "percent display retained");
  require_equal(at(result, 0, 1)->text(), std::string("$1,234.50"), "currency display retained");
  require_equal(at(result, 0, 2)->text(), std::string("10"), "different value uses calamine text");
  require_equal(at(result, 1, 0)->value().number(), 3.0, "formula cached value retained");
  require_equal(at(result, 1, 0)->value().formula_source(), std::string("SUM(A1:A2)"),
                "formula and cache coexist");
  require_equal(at(result, 1, 1)->value().formula_source(), std::string("6*7"),
                "calamine-only formula retained");
  require_equal(at(result, 1, 2)->text(), std::string("$1,234.50"),
                "a typed formula result keeps its display like any formatted number");
  require_equal(at(result, 1, 2)->value().number(), 1234.5, "typed formula value retained");
  require_equal(at(result, 1, 2)->value().formula_source(), std::string("SUM(B1:B1)"),
                "typed formula source retained");
}

// calamine states an integer cell as an integer and libreoffice states every
// number as a double. The two agree when they name the same value, so the
// display string libreoffice read survives, as it does for two doubles; an
// integer a double cannot hold is not the same value as its rounded double.
void verify_an_integer_agrees_with_the_same_number() {
  Workbook libre("libreoffice");
  auto* left = libre.sheet("S");
  number(left, 0, 0, 1234, "1,234")->mutable_value()->set_number_format("#,##0");
  number(left, 0, 1, 9, "9.00")->mutable_value()->set_number_format("0.00");
  number(left, 0, 2, 9007199254740992.0, "9.00719925474099E+15")
      ->mutable_value()
      ->set_number_format("0.00000000000000E+00");
  Workbook calamine("calamine");
  auto* right = calamine.sheet("S");
  text(right, 0, 0, "1234")->mutable_value()->set_integer(1234);
  text(right, 0, 1, "10")->mutable_value()->set_integer(10);
  text(right, 0, 2, "9007199254740993")->mutable_value()->set_integer(9007199254740993);
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const auto& result = libre.document().tables(0).data();
  require_equal(at(result, 0, 0)->text(), std::string("1,234"),
                "the display of a number both readers agree on is retained");
  require(at(result, 0, 0)->value().kind_case() == docv1::CellValue::kInteger &&
              at(result, 0, 0)->value().integer() == 1234,
          "the stored value is calamine's integer");
  require_equal(at(result, 0, 0)->value().number_format(), std::string("#,##0"),
                "the number format rides along");
  require_equal(at(result, 0, 1)->text(), std::string("10"),
                "a different integer uses calamine's text");
  require_equal(at(result, 0, 2)->text(), std::string("9007199254740993"),
                "an integer a double cannot hold is not the double next to it");
  require(at(result, 0, 2)->value().integer() == 9007199254740993,
          "and keeps every digit");
}

// A formula the file stores with no cached result (a workbook a library
// wrote and no spreadsheet program ever saved): calamine reads the source
// and nothing else, libreoffice computed the result when it loaded the file.
// calamine's empty reading is not a stored value to prefer, so the computed
// text and value stand, in both shapes the libreoffice fold gives a formula.
void verify_uncached_formula_keeps_libreoffice_result() {
  Workbook libre("libreoffice");
  auto* left = libre.sheet("S");
  number(left, 0, 0, 1, "1");
  number(left, 1, 0, 2, "2");
  number(left, 2, 0, 3, "3")->mutable_value()->set_formula_source("SUM(A1:A2)");
  text(left, 2, 1, "3")->mutable_value()->set_formula("SUM(A1:A2)");
  Workbook calamine("calamine");
  auto* right = calamine.sheet("S");
  number(right, 0, 0, 1, "1");
  number(right, 1, 0, 2, "2");
  text(right, 2, 0, "")->mutable_value()->set_formula_source("SUM(A1:A2)");
  text(right, 2, 1, "")->mutable_value()->set_formula_source("SUM(A1:A2)");
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const auto& result = libre.document().tables(0).data();
  require_equal(at(result, 2, 0)->text(), std::string("3"),
                "the computed text of a formula calamine has no result for");
  require_equal(at(result, 2, 0)->value().number(), 3.0, "its computed value");
  require_equal(at(result, 2, 0)->value().formula_source(), std::string("SUM(A1:A2)"),
                "its source");
  require_equal(at(result, 2, 1)->text(), std::string("3"),
                "the computed text of a formula on the legacy arm");
  require_equal(at(result, 2, 1)->value().formula_source(), std::string("SUM(A1:A2)"),
                "its source, beside the legacy arm");
}

void verify_declared_headers_survive_adoption() {
  Workbook libre("libreoffice");
  auto* left = libre.sheet("S");
  text(left, 0, 0, "A"); text(left, 0, 1, "B");
  number(left, 1, 0, 1, "1"); number(left, 1, 1, 2, "2");
  Workbook calamine("calamine");
  auto* right = calamine.sheet("S");
  *right = *left;
  auto* table = right->add_declared_tables();
  table->set_name("Declared");
  table->mutable_range()->mutable_start()->set_row(0);
  table->mutable_range()->mutable_start()->set_col(0);
  table->mutable_range()->mutable_end()->set_row(1);
  table->mutable_range()->mutable_end()->set_col(1);
  table->set_header_row_count(1);
  table->add_columns("Alpha"); table->add_columns("Beta");
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const auto& result = libre.document().tables(0).data();
  require(result.declared_tables_size() == 1 && result.columns(1).name() == "Beta",
          "table declarations and named columns survive adoption");
  require(at(result, 0, 0)->column_header() && !at(result, 1, 0)->column_header(),
          "declared range controls headers");
  // Explicitly headerless declarations must suppress inference and the
  // primary's old header flags, including on small all-text tables.
  right->mutable_declared_tables(0)->set_header_row_count(0);
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  require(!at(libre.document().tables(0).data(), 0, 0)->column_header(),
          "explicit zero headers is not overwritten by inference");
}

// A workbook embedded in a sheet folds into sheet groups of its own, under
// the embedded object's group. One of them can share a sheet's name
// ("Sheet1" inside "Sheet1" is the common case); calamine reads the
// workbook's own sheets, so its cells go to the sheet under the body and
// never to the embedded one.
void verify_an_embedded_workbooks_sheet_is_not_adopted_into() {
  Workbook libre("libreoffice");
  docv1::Document& document = libre.document();
  // The embedded workbook streams ahead of the sheets, so its groups come
  // first in the arena.
  docv1::GroupItem* book = document.add_groups();
  book->set_self_ref("#/groups/0");
  book->mutable_parent()->set_ref("#/body");
  book->set_name("Object 1");
  document.mutable_body()->add_children()->set_ref(book->self_ref());
  docv1::GroupItem* inner = document.add_groups();
  inner->set_self_ref("#/groups/1");
  inner->mutable_parent()->set_ref(book->self_ref());
  inner->set_name("Report");
  inner->set_label(docv1::GROUP_LABEL_SHEET);
  document.mutable_groups(0)->add_children()->set_ref(inner->self_ref());
  docv1::TableItem* inner_table = document.add_tables();
  inner_table->set_self_ref("#/tables/0");
  inner_table->mutable_parent()->set_ref("#/groups/1");
  inner_table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
  document.mutable_groups(1)->add_children()->set_ref(inner_table->self_ref());
  text(inner_table->mutable_data(), 0, 0, "embedded cell");
  report_libre(libre.sheet("Report"));

  Workbook calamine("calamine");
  report_calamine(calamine.sheet("Report"));
  std::vector<grparse::Warning> warnings;
  const int adopted =
      grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  require_equal(adopted, 1, "the sheet under the body is adopted");
  require_equal(document.tables(0).data().table_cells_size(), 1,
                "the embedded workbook's table keeps its own cells");
  require_equal(document.tables(0).data().table_cells(0).text(), std::string("embedded cell"),
                "and its own text");
  require_equal(at(document.tables(1).data(), 2, 1)->text(), std::string("1-31-16"),
                "the real sheet takes calamine's reading");
}

// "row R, col C" of a table's origin, for a failure message.
std::string origin_text(const docv1::TableData& data) {
  return "row " + std::to_string(data.origin().row()) + ", col " +
         std::to_string(data.origin().col());
}

void set_origin(docv1::TableData* data, int row, int column) {
  data->mutable_origin()->set_row(row);
  data->mutable_origin()->set_col(column);
}

void name_columns(docv1::TableData* data, std::initializer_list<const char*> names) {
  for (const char* name : names) data->add_columns()->set_name(name);
}

// Both folds cut a sheet table to its used range and state where it starts
// in TableData.origin. The two readers do not always agree on that start: a
// styled blank cell is a cell to calamine and nothing to libreoffice. So
// the adoption pairs cells by their sheet address (grid position plus
// origin), never by grid position alone, and the adopted table is cut to
// the cells it ends up holding.
void verify_adoption_pairs_cells_by_sheet_address() {
  // libreoffice: used range C5:D6.
  Workbook libre("libreoffice");
  docv1::TableData* left = libre.sheet("Stock");
  text(left, 0, 0, "Region")->set_column_header(true);
  text(left, 0, 1, "Units")->set_column_header(true);
  text(left, 1, 0, "North");
  number(left, 1, 1, 12, "12.00")->mutable_value()->set_number_format("0.00");
  set_origin(left, 4, 2);
  name_columns(left, {"C", "D"});
  // calamine: the same cells and a styled blank at B5, so its range starts
  // one column earlier.
  Workbook calamine("calamine");
  docv1::TableData* right = calamine.sheet("Stock");
  text(right, 0, 0, "")->mutable_value()->set_style_id(3);
  text(right, 0, 1, "Region");
  text(right, 0, 2, "Units");
  text(right, 1, 1, "North");
  number(right, 1, 2, 12, "12");
  set_origin(right, 4, 1);

  std::vector<grparse::Warning> warnings;
  const int adopted =
      grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  require_equal(adopted, 1, "sheet tables adopted");
  const docv1::TableData& result = libre.document().tables(0).data();
  require(result.origin().row() == 4 && result.origin().col() == 1,
          "the adopted table starts where its cells start, B5, got " +
              origin_text(result));
  require_equal(result.num_rows(), 2, "rows of the adopted table");
  require_equal(result.num_cols(), 3, "columns of the adopted table");
  const docv1::TableCell* units = at(result, 1, 2);
  require(units != nullptr && units->value().number() == 12, "D6 holds calamine's number");
  require(units != nullptr && units->text() == "12.00" &&
              units->value().number_format() == "0.00",
          "and libreoffice's display and number format for D6, not for another cell");
  require(at(result, 0, 1) != nullptr && at(result, 0, 1)->text() == "Region",
          "C5 sits one column in from the adopted origin");
  require(result.columns_size() == 0,
          "libreoffice's column schema began at C; it does not describe a table from B");
}

// libreoffice keeps a cell that only anchors something (a picture placed in
// the cell). When that cell lies above calamine's range, the adopted table
// starts at it, and calamine's cells move down to their sheet rows.
void verify_an_anchor_cell_outside_calamines_range_moves_the_origin() {
  Workbook libre("libreoffice");
  docv1::TableData* left = libre.sheet("Stock");
  text(left, 0, 0, "")->mutable_ref()->set_ref("#/pictures/0");
  text(left, 1, 0, "Region");
  text(left, 1, 1, "Units");
  text(left, 2, 0, "North");
  number(left, 2, 1, 12, "12");
  set_origin(left, 3, 2);
  name_columns(left, {"C", "D"});
  Workbook calamine("calamine");
  docv1::TableData* right = calamine.sheet("Stock");
  text(right, 0, 0, "Region");
  text(right, 0, 1, "Units");
  text(right, 1, 0, "North");
  number(right, 1, 1, 12, "12");
  set_origin(right, 4, 2);

  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const docv1::TableData& result = libre.document().tables(0).data();
  require(result.origin().row() == 3 && result.origin().col() == 2,
          "the adopted table starts at the anchor cell, C4, got " +
              origin_text(result));
  require_equal(result.num_rows(), 3, "rows of the adopted table");
  require_equal(result.num_cols(), 2, "columns of the adopted table");
  require(at(result, 0, 0) != nullptr && at(result, 0, 0)->ref().ref() == "#/pictures/0",
          "the anchor cell keeps its ref at the top");
  require(at(result, 1, 0) != nullptr && at(result, 1, 0)->text() == "Region" &&
              at(result, 2, 1) != nullptr && at(result, 2, 1)->value().number() == 12,
          "calamine's cells sit at their sheet rows under it");
  require(result.columns_size() == 2 && result.columns(0).name() == "C",
          "the column schema still starts at the table's first column");
}

// A declared table's range is in sheet addresses. In a table cut to its
// used range the header cells are found at the range minus the origin, and
// a declaration that spans the cut table's width names its columns.
void verify_a_declared_table_marks_headers_in_a_cut_sheet() {
  docv1::TableData data;
  text(&data, 0, 0, "Region");
  text(&data, 0, 1, "Units");
  text(&data, 1, 0, "North");
  number(&data, 1, 1, 12, "12");
  set_origin(&data, 4, 2);
  auto* table = data.add_declared_tables();
  table->set_name("Stock");
  table->mutable_range()->mutable_start()->set_row(4);
  table->mutable_range()->mutable_start()->set_col(2);
  table->mutable_range()->mutable_end()->set_row(5);
  table->mutable_range()->mutable_end()->set_col(3);
  table->set_header_row_count(1);
  table->add_columns("Region name");
  table->add_columns("Unit count");
  require_equal(grparse::mark_sheet_header(&data), 2, "header cells marked");
  require(at(data, 0, 0)->column_header() && at(data, 0, 1)->column_header() &&
              !at(data, 1, 0)->column_header(),
          "the declared header row is the cut grid's first row");
  require(data.columns_size() == 2 && data.columns(1).name() == "Unit count",
          "a declaration across the cut table's width names its columns");
}

docv1::TableCell* date(docv1::TableData* data, int row, int column, int day,
                       const std::string& display) {
  docv1::TableCell* cell = text(data, row, column, display);
  docv1::CivilDateTime* when = cell->mutable_value()->mutable_datetime();
  when->set_year(2024);
  when->set_month(3);
  when->set_day(day);
  return cell;
}

// A date both readers agree on keeps the display its format gives it, as a
// number does. A format that follows the reader's locale has no display of
// the document's own, so the date is written the one unambiguous way.
void verify_a_date_keeps_the_display_of_its_format() {
  Workbook libre("libreoffice");
  auto* left = libre.sheet("S");
  date(left, 0, 0, 1, "1 March 2024")->mutable_value()->set_number_format("D MMMM YYYY");
  date(left, 0, 1, 2, "2 March 2024")->mutable_value()->set_number_format("D MMMM YYYY");
  date(left, 0, 2, 3, "03/03/24")->mutable_value()->set_number_format("MM/DD/YY");
  Workbook calamine("calamine");
  auto* right = calamine.sheet("S");
  date(right, 0, 0, 1, "2024-03-01")->mutable_value()->set_number_format_id(164);
  date(right, 0, 1, 9, "2024-03-09");
  date(right, 0, 2, 3, "2024-03-03")->mutable_value()->set_number_format_id(14);
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const auto& result = libre.document().tables(0).data();
  require_equal(at(result, 0, 0)->text(), std::string("1 March 2024"), "the format's display");
  require_equal(at(result, 0, 0)->value().datetime().day(), 1, "beside the typed date");
  require_equal(at(result, 0, 1)->text(), std::string("2024-03-09"),
                "a date the readers do not agree on is the stored one");
  require_equal(at(result, 0, 2)->text(), std::string("2024-03-03"),
                "a format of the reader's locale is no display of the document");
}

// The formats whose display is the reader's, by id and by name, and the dates
// of a reader that states no format.
void verify_a_display_of_the_readers_locale_is_not_kept() {
  struct Case {
    std::optional<uint32_t> id;
    std::string code;
    bool kept;
  };
  const std::vector<Case> cases = {
      {15, "", true},           {14, "", false},
      {22, "", false},          {27, "", false},
      {36, "", false},          {37, "", true},
      {50, "", false},          {58, "", false},
      {59, "", true},           {164, "yyyy/m/d", true},
      {164, "[$-409]d mmm", true}, {165, "[$-F800]dddd, mmmm dd", false},
      {165, "[$-f400]h:mm", false}, {165, "[$-x-sysdate]dddd", false},
      {165, "[$-x-systime]h:mm", false}, {std::nullopt, "", false},
  };
  Workbook libre("libreoffice");
  auto* left = libre.sheet("S");
  Workbook calamine("calamine");
  auto* right = calamine.sheet("S");
  for (int column = 0; column < static_cast<int>(cases.size()); ++column) {
    const Case& one = cases[static_cast<size_t>(column)];
    date(left, 0, column, 1, "shown")->mutable_value()->set_number_format("D MMMM YYYY");
    docv1::CellValue* value = date(right, 0, column, 1, "2024-03-01")->mutable_value();
    if (one.id) value->set_number_format_id(*one.id);
    if (!one.code.empty()) value->set_number_format(one.code);
  }
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const auto& result = libre.document().tables(0).data();
  for (int column = 0; column < static_cast<int>(cases.size()); ++column) {
    const Case& one = cases[static_cast<size_t>(column)];
    require_equal(at(result, 0, column)->text(), std::string(one.kept ? "shown" : "2024-03-01"),
                  "format " + (one.id ? std::to_string(*one.id) : "not stated") + " " + one.code);
  }
}

// One reader rounds a fraction of a second and the other cuts it off. Across
// midnight the display would say another day than the value. A time further
// apart is another moment.
void verify_dates_a_rounded_second_apart_are_the_same() {
  Workbook libre("libreoffice");
  auto* left = libre.sheet("S");
  Workbook calamine("calamine");
  auto* right = calamine.sheet("S");
  const auto put = [](docv1::TableData* data, int column, int day, int hour, int minute,
                      int second, const std::string& display) {
    docv1::CellValue* value = date(data, 0, column, day, display)->mutable_value();
    value->mutable_datetime()->set_hour(hour);
    value->mutable_datetime()->set_minute(minute);
    value->mutable_datetime()->set_second(second);
    value->set_number_format_id(164);
    value->set_number_format("d mmm hh:mm");
  };
  put(left, 0, 1, 10, 30, 14, "shown");
  put(right, 0, 1, 10, 30, 15, "stored");
  put(left, 1, 1, 23, 59, 59, "shown");
  put(right, 1, 2, 0, 0, 0, "stored");
  put(left, 2, 1, 10, 30, 13, "shown");
  put(right, 2, 1, 10, 30, 15, "stored");
  put(left, 3, 1, 9, 30, 15, "shown");
  put(right, 3, 1, 10, 30, 15, "stored");
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const auto& result = libre.document().tables(0).data();
  require_equal(at(result, 0, 0)->text(), std::string("shown"), "a rounded second");
  require_equal(at(result, 0, 1)->text(), std::string("stored"), "rounded into the next day");
  require_equal(at(result, 0, 2)->text(), std::string("stored"), "two seconds apart");
  require_equal(at(result, 0, 3)->text(), std::string("stored"), "an hour apart");
}

// A sum of times is stored a hair under the minute it stands for. Both readers
// round the value, but the display is cut off: it says the minute before.
void verify_a_display_cut_off_below_the_value_is_not_kept() {
  struct Case {
    int day, hour, minute, second;
    std::string format, shown;
    bool kept;
  };
  const std::vector<Case> cases = {
      {2, 1, 30, 0, "D MMM YYYY HH:MM", "2 Mar 2024 01:29", false},
      {2, 1, 30, 0, "D MMM YYYY HH:MM", "2 Mar 2024 01:30", true},
      {2, 13, 0, 0, "H:MM AM/PM", "12:59 PM", false},
      {2, 13, 0, 0, "H:MM AM/PM", "1:00 PM", true},
      {2, 1, 30, 0, "[H]:MM", "1056961:30", true},
      {2, 1, 1, 0, "H:MM", "1:00", false},
      {2, 0, 0, 0, "M/D/YYYY H:MM:SS", "3/1/2024 23:59:59", false},
      {2, 10, 30, 15, "HH:MM:SS", "10:30:14", false},
      {2, 10, 30, 15, "HH:MM:SS", "10:30:15", true},
      {2, 10, 30, 15, "HH:MM", "10:30", true},
      {2, 10, 30, 15, "MM:SS", "30:15", true},
      {2, 10, 30, 0, "MM:SS", "29:59", false},
      {2, 0, 0, 0, "D MMM YYYY", "1 Mar 2024", false},
      {2, 9, 0, 0, "D MMM YYYY", "2 Mar 2024", true},
      {2, 9, 0, 0, "[$-es-ES]D \"de las horas\" YYYY", "2 de las horas 2024", true},
      {2, 9, 0, 0, "H AM/PM", "8 AM", false},
      {2, 9, 30, 0, "HH.MM", "09.29", false},
  };
  Workbook libre("libreoffice");
  auto* left = libre.sheet("S");
  Workbook calamine("calamine");
  auto* right = calamine.sheet("S");
  for (int column = 0; column < static_cast<int>(cases.size()); ++column) {
    const Case& one = cases[static_cast<size_t>(column)];
    for (auto* data : {left, right}) {
      docv1::TableCell* cell = date(data, 0, column, one.day, data == left ? one.shown : "2024-03-02 0:00:00");
      cell->mutable_value()->mutable_datetime()->set_hour(one.hour);
      cell->mutable_value()->mutable_datetime()->set_minute(one.minute);
      cell->mutable_value()->mutable_datetime()->set_second(one.second);
      cell->mutable_value()->set_number_format(one.format);
      cell->mutable_value()->set_number_format_id(164);
    }
  }
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const auto& result = libre.document().tables(0).data();
  for (int column = 0; column < static_cast<int>(cases.size()); ++column) {
    const Case& one = cases[static_cast<size_t>(column)];
    require_equal(at(result, 0, column)->text(), one.kept ? one.shown : std::string("2024-03-02 0:00:00"),
                  one.format + " shown as " + one.shown);
  }
}

// Each table takes its own pictures only.
void verify_pictures_stay_with_their_table() {
  Workbook libre("libreoffice");
  Workbook calamine("calamine");
  for (const char* name : {"S", "T"}) {
    text(libre.sheet(name), 0, 0, "#VALUE!");
    docv1::TableCell* cell = text(calamine.sheet(name), 0, 0, "");
    const std::string index = std::to_string(calamine.document().pictures_size());
    cell->mutable_ref()->set_ref("#/pictures/" + index);
    docv1::PictureItem* picture = calamine.document().add_pictures();
    picture->set_self_ref("#/pictures/" + index);
    picture->mutable_parent()->set_ref("#/tables/" + index);
    picture->mutable_image()->set_data(name);
  }
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const docv1::Document& result = libre.document();
  require_equal(result.pictures_size(), 2, "one picture for each table");
  for (int index = 0; index < 2; ++index) {
    require_equal(result.tables(index).children_size(), 1, "listed by its own table");
    require_equal(result.pictures(index).parent().ref(), result.tables(index).self_ref(),
                  "under it");
    require_equal(at(result.tables(index).data(), 0, 0)->ref().ref(),
                  result.pictures(index).self_ref(), "and in its cell");
  }
}

// A picture inside a cell is the cell's content. It moves with the cell, and
// the error libreoffice shows in its place, formula or not, does not stay.
void verify_a_picture_inside_a_cell_moves_with_it() {
  Workbook libre("libreoffice");
  auto* left = libre.sheet("S");
  text(left, 0, 0, "name");
  text(left, 0, 1, "#NAME?")->mutable_value()->set_error("#NAME?");
  libre.document().add_pictures()->set_self_ref("#/pictures/0");
  Workbook calamine("calamine");
  auto* right = calamine.sheet("S");
  text(right, 0, 0, "name");
  docv1::TableCell* cell = text(right, 0, 1, "");
  cell->mutable_value()->set_formula_source("IMAGE(A2)");
  cell->mutable_ref()->set_ref("#/pictures/0");
  docv1::PictureItem* picture = calamine.document().add_pictures();
  picture->set_self_ref("#/pictures/0");
  picture->mutable_parent()->set_ref("#/tables/0");
  picture->mutable_image()->set_data("png");
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(calamine.document(), {}, &libre.document(), &warnings);
  const docv1::Document& result = libre.document();
  const docv1::TableCell* adopted = at(result.tables(0).data(), 0, 1);
  require_equal(adopted->text(), std::string(), "no error text over the picture");
  require_equal(adopted->value().formula_source(), std::string("IMAGE(A2)"), "its formula stays");
  require_equal(adopted->ref().ref(), std::string("#/pictures/1"), "the cell holds the picture");
  require_equal(result.pictures_size(), 2, "which is a picture of the document");
  require_equal(result.pictures(1).image().data(), std::string("png"), "with its bytes");
  require_equal(result.pictures(1).parent().ref(), std::string("#/tables/0"), "under the table");
  require_equal(result.tables(0).children(0).ref(), std::string("#/pictures/1"),
                "which lists it");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("workbook_cells_test", "ok", {
      verify_values_and_text_are_calamine,
      verify_formatted_values_and_formula_caches,
      verify_a_date_keeps_the_display_of_its_format,
      verify_a_display_of_the_readers_locale_is_not_kept,
      verify_dates_a_rounded_second_apart_are_the_same,
      verify_a_display_cut_off_below_the_value_is_not_kept,
      verify_pictures_stay_with_their_table,
      verify_a_picture_inside_a_cell_moves_with_it,
      verify_declared_headers_survive_adoption,
      verify_an_integer_agrees_with_the_same_number,
      verify_uncached_formula_keeps_libreoffice_result,
      verify_libre_merges_fill_in_for_calamine,
      verify_calamine_merges_win,
      verify_apply_merged_areas,
      verify_vast_merged_area_visits_only_its_cells,
      verify_many_small_merged_areas_stay_fast,
      verify_sheet_without_table_is_named,
      verify_incomplete_sheet_keeps_the_first_reader_cells,
      verify_coordinator_holds_back_an_incomplete_sheet,
      verify_an_embedded_workbooks_sheet_is_not_adopted_into,
      verify_adoption_pairs_cells_by_sheet_address,
      verify_an_anchor_cell_outside_calamines_range_moves_the_origin,
      verify_a_declared_table_marks_headers_in_a_cut_sheet,
      verify_coordinator_adopts_calamine_cells,
      verify_calamine_alone_is_the_body,
  });
}
