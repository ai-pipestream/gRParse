// The calamine collector: a workbook's sheets, on both wires, and its failures.

#include "cases.h"
#include "calamine_fakes.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "calamine/v1/calamine_service.grpc.pb.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_collectors.h"
#include "support/check.h"

namespace document_collectors_test {

namespace {

// Opens the handle, then fails the only sheet's read.
class FailingSheetCalamineService final : public calaminev1::CalamineService::Service {
 public:
  grpc::Status OpenWorkbook(
      grpc::ServerContext*,
      grpc::ServerReader<calaminev1::OpenWorkbookRequest>* reader,
      calaminev1::OpenWorkbookResponse* response) override {
    calaminev1::OpenWorkbookRequest frame;
    while (reader->Read(&frame)) {
    }
    response->set_workbook_id("wb-9");
    calaminev1::Sheet* sheet = response->mutable_metadata()->add_sheets();
    sheet->set_name("Broken");
    sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    return grpc::Status::OK;
  }

  grpc::Status StreamWorksheetRange(
      grpc::ServerContext*, const calaminev1::StreamWorksheetRangeRequest*,
      grpc::ServerWriter<calaminev1::StreamWorksheetRangeResponse>*) override {
    return grpc::Status(grpc::StatusCode::INTERNAL, "sheet read blew up");
  }

  grpc::Status CloseWorkbook(grpc::ServerContext*,
                             const calaminev1::CloseWorkbookRequest*,
                             calaminev1::CloseWorkbookResponse* response) override {
    ++closed_;
    response->set_closed(true);
    return grpc::Status::OK;
  }

  int closed() const { return closed_; }

 private:
  int closed_ = 0;
};

// "row R, col C" of a table's origin, for a failure message.
std::string origin_text(const docv1::TableData& data) {
  return "row " + std::to_string(data.origin().row()) + ", col " +
         std::to_string(data.origin().col());
}

// One sheet whose cells sit at C5:E7 under a declared table of the same
// range. The row stream anchors every row at column A, so each row leads
// with two empty values.
class OffsetSheetCalamineService final : public calaminev1::CalamineService::Service {
 public:
  grpc::Status OpenWorkbook(
      grpc::ServerContext*,
      grpc::ServerReader<calaminev1::OpenWorkbookRequest>* reader,
      calaminev1::OpenWorkbookResponse* response) override {
    calaminev1::OpenWorkbookRequest frame;
    while (reader->Read(&frame)) {
    }
    response->set_workbook_id("wb-5");
    response->set_detected_format(calaminev1::WORKBOOK_FORMAT_XLSX);
    calaminev1::Sheet* sheet = response->mutable_metadata()->add_sheets();
    sheet->set_name("Stock");
    sheet->set_typ(calaminev1::SHEET_TYPE_WORKSHEET);
    sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    return grpc::Status::OK;
  }

  grpc::Status StreamWorksheetRange(
      grpc::ServerContext*, const calaminev1::StreamWorksheetRangeRequest*,
      grpc::ServerWriter<calaminev1::StreamWorksheetRangeResponse>* writer) override {
    calaminev1::StreamWorksheetRangeResponse event;
    event.mutable_started()->set_sheet_name("Stock");
    auto* declared = event.mutable_started()->add_tables();
    declared->set_name("StockList");
    declared->mutable_range()->mutable_start()->set_row(4);
    declared->mutable_range()->mutable_start()->set_col(2);
    declared->mutable_range()->mutable_end()->set_row(6);
    declared->mutable_range()->mutable_end()->set_col(4);
    declared->set_header_row_count(1);
    for (const auto* name : {"Region", "Units", "Price"}) declared->add_columns(name);
    writer->Write(event);
    event.Clear();
    calaminev1::WorksheetRowGap* gap = event.mutable_row_gap();
    gap->set_first_row_index(0);
    gap->set_row_count(4);
    writer->Write(event);
    event.Clear();
    calaminev1::WorksheetRowBatch* batch = event.mutable_rows();
    calaminev1::WorksheetRow* labels = batch->add_rows();
    labels->set_row_index(4);
    labels->add_values()->mutable_empty();
    labels->add_values()->mutable_empty();
    for (const auto* label : {"Region", "Units", "Price"}) {
      labels->add_values()->set_string_value(label);
    }
    for (uint32_t row = 5; row < 7; ++row) {
      calaminev1::WorksheetRow* line = batch->add_rows();
      line->set_row_index(row);
      line->add_values()->mutable_empty();
      line->add_values()->mutable_empty();
      line->add_values()->set_string_value(row == 5 ? "North" : "South");
      line->add_values()->set_int_value(row == 5 ? 12 : 7);
      line->add_values()->set_float_value(row == 5 ? 3.5 : 4.25);
    }
    writer->Write(event);
    return grpc::Status::OK;
  }

  grpc::Status CloseWorkbook(grpc::ServerContext*,
                             const calaminev1::CloseWorkbookRequest*,
                             calaminev1::CloseWorkbookResponse* response) override {
    response->set_closed(true);
    return grpc::Status::OK;
  }
};

// What both wires must fold the fake's workbook into.
void require_calamine_fold(const grparse::CollectorOutcome& outcome) {
  const docv1::Document& document = outcome.document;
  require(document.groups_size() == 2 && document.tables_size() == 2,
          "each sheet folds into a group holding one table");
  require(document.groups(0).label() == docv1::GROUP_LABEL_SHEET &&
              document.groups(0).name() == "First" &&
              document.groups(0).content_layer() == docv1::CONTENT_LAYER_BODY,
          "a visible sheet folds onto the body layer");
  require(document.groups(1).name() == "Second" &&
              document.groups(1).content_layer() == docv1::CONTENT_LAYER_INVISIBLE,
          "a hidden sheet folds onto the invisible layer");
  require(document.named_ranges_size() == 1 &&
              document.named_ranges(0).name() == "Answer" &&
              document.named_ranges(0).expression() == "First!$B$2" &&
              document.named_ranges(0).kind() == "named",
          "defined names fold into named ranges");

  require(document.source_meta().title() == "Quarterly totals"
              && document.source_meta().authors(0) == "Example author"
              && document.source_meta().has_created()
              && document.source_meta().created_raw() == "2026-01-02T03:04:05Z"
              && !document.source_meta().has_modified()
              && document.source_meta().modified_raw() == "source-specific date"
              && document.source_meta().revision() == "003"
              && document.source_meta().company() == "Example Ltd",
          "workbook metadata preserves typed facts and unparseable raw dates");
  const docv1::TableData& data = document.tables(0).data();
  require(document.tables(0).source(0).collector().collector() == "calamine",
          "the sheet table carries the calamine collector source");
  require(data.declared_tables_size() == 1 && data.declared_tables(0).name() == "Scores"
              && data.columns_size() == 6 && data.columns(1).name() == "Score"
              && data.table_cells(0).column_header(),
          "declared table headers and column names replace inference");
  require(data.num_rows() == 3 && data.num_cols() == 6,
          "the table sizes from the populated cells, gaps included");
  require(data.table_cells_size() == 9, "only unstyled empty cells fold to nothing");
  require(data.table_cells(2).text().empty()
              && data.table_cells(2).value().style_id() == 2
              && data.table_cells(2).value().number_format() == "0.00",
          "styled empty cells retain their source format");

  const docv1::TableCell* cells[6] = {nullptr};
  for (const auto& cell : data.table_cells()) {
    if (cell.start_row_offset_idx() == 2 &&
        cell.start_col_offset_idx() < 6) {
      cells[cell.start_col_offset_idx()] = &cell;
    }
  }
  // The source states an integer, so the cell holds that integer: a double
  // would hold 9007199254740992 and say nothing.
  require(cells[0] != nullptr && cells[0]->text() == "9007199254740993" &&
              cells[0]->value().kind_case() == docv1::CellValue::kInteger &&
              cells[0]->value().integer() == 9007199254740993,
          "an int cell folds as the exact integer, got " +
              (cells[0] != nullptr ? cells[0]->value().ShortDebugString() : std::string("no cell")));
  require(cells[1] != nullptr && cells[1]->text() == "2.5" &&
              cells[1]->value().number() == 2.5 && cells[1]->value().formula_source() == "5/2",
          "a float cell folds as a number with its shortest spelling");
  require(cells[1]->value().number_format() == "0.00"
              && cells[1]->value().style_id() == 2
              && cells[1]->value().number_format_id() == 2,
          "calamine-only cells retain format code and source style identity");
  require(cells[2] != nullptr && cells[2]->text() == "TRUE" &&
              cells[2]->value().boolean(),
          "a bool cell folds as a boolean");
  require(cells[3] != nullptr && cells[3]->text() == "2025-10-13 12:00:00" &&
              cells[3]->value().datetime().year() == 2025 &&
              cells[3]->value().datetime().month() == 10 &&
              cells[3]->value().datetime().day() == 13 &&
              cells[3]->value().datetime().hour() == 12,
          "a serial datetime folds as a civil datetime");
  require(cells[4] != nullptr && cells[4]->text() == "2023-03-15" &&
              cells[4]->value().datetime().year() == 2023 &&
              cells[4]->value().datetime().month() == 3 &&
              cells[4]->value().datetime().day() == 15,
          "a whole-day serial folds as a date without a time");
  require(cells[5] != nullptr && cells[5]->text() == "#DIV/0!" &&
              cells[5]->value().error() == "#DIV/0!",
          "an error cell folds as its error literal");
  require(data.row_prov_size() == 2 && data.row_prov(1).grid().row() == 2 &&
              data.row_prov(1).grid().sheet() == "First",
          "rows carry grid provenance in the sheet's absolute addresses");
  const docv1::TableData& second = document.tables(1).data();
  require(second.table_cells_size() == 3, "the covered cell of a merge is dropped");
  require(second.table_cells(1).text() == "2015-04-13" &&
              second.table_cells(1).value().datetime().year() == 2015 &&
              second.table_cells(1).value().datetime().day() == 13 &&
              second.table_cells(1).col_span() == 2 &&
              second.table_cells(1).end_col_offset_idx() == 3,
          "an ISO date is typed as a date and spans its merged area");
  require(second.table_cells(2).text() == "10412459" &&
              second.table_cells(2).value().number() == 10412459,
          "a large float keeps plain notation");
  require(second.table_cells(0).text() == "2023-03-16 00:00:00" &&
              second.table_cells(0).value().datetime().day() == 16 &&
              second.table_cells(0).value().datetime().hour() == 0,
          "a time that rounds up to midnight lands on the next day");
}

}  // namespace

void verify_calamine_folds_sheets() {
  FakeCalamineService service;
  ServerFixture server(&service);
  // Large enough to prove multi-chunk uploads reassemble.
  const std::string bytes(600U * 1024U, 'c');
  const auto outcome = grparse::collect_calamine_document(server.channel(), bytes);
  require(outcome.success, "calamine collection succeeds: " + outcome.error);
  require(outcome.protocol == grparse::CollectorProtocol::kCurrent,
          "a server with ParseWorkbook is read over it");
  require(service.bytes_received() == bytes.size(),
          "every chunk of the upload reaches the stream");
  require(service.closed() == 0, "the stream leaves no handle to close");
  require(outcome.warnings.empty(), "declared headers produce no inference warning");
  require(outcome.incomplete_sheets.empty(),
          "a stream read to its done event leaves no sheet short");
  require_calamine_fold(outcome);
}

void verify_calamine_falls_back_to_handles_on_unimplemented() {
  FakeCalamineService service(/*bidi=*/false);
  ServerFixture server(&service);
  const std::string bytes(600U * 1024U, 'c');
  const auto outcome = grparse::collect_calamine_document(server.channel(), bytes);
  require(outcome.success, "the handle path succeeds: " + outcome.error);
  require(outcome.protocol == grparse::CollectorProtocol::kLegacyFallback,
          "the fallback is recorded in the outcome's protocol");
  require(outcome.warnings.size() == 1 && outcome.warnings[0].message.contains("ParseWorkbook")
              && outcome.warnings[0].message.contains("handle path"),
          "the fallback is announced as a warning, never silent");
  require(service.closed() == 1, "the workbook handle is closed on success");
  require(outcome.incomplete_sheets.empty(),
          "every sheet's stream ended OK, so none is short");
  require_calamine_fold(outcome);
}

namespace {

bool has_calamine_warning(const grparse::CollectorOutcome& outcome, const std::string& needle) {
  for (const auto& warning : outcome.warnings) {
    if (warning.message.contains(needle)) return true;
  }
  return false;
}

}  // namespace

void verify_calamine_stream_failures() {
  int handle_calls = 0;
  auto outcome = run_calamine_script(CalamineScript::kFirstSheetFails, &handle_calls);
  require(outcome.success && outcome.document.tables_size() == 2
              && outcome.document.tables(1).data().table_cells_size() == 1,
          "a sheet after a failed one still folds: " + outcome.error);
  require(has_calamine_warning(outcome, "Alpha failed: cell table corrupt"),
          "the failed sheet is a warning naming it");
  require(incomplete_sheet_names(outcome) == std::vector<std::string>{"Alpha"} &&
              outcome.incomplete_sheets[0].reason == "cell table corrupt",
          "the failed sheet, and only it, is named as not read to the end");

  outcome = run_calamine_script(CalamineScript::kOnlySheetFails, &handle_calls);
  require(!outcome.success && outcome.code == grpc::StatusCode::INVALID_ARGUMENT
              && outcome.error.contains("cell table corrupt"),
          "a workbook whose every sheet failed is a failed leg: " + outcome.error);

  outcome = run_calamine_script(CalamineScript::kNoDoneAfterCells, &handle_calls);
  require(outcome.success && has_calamine_warning(outcome, "without its done event"),
          "a stream cut short after cells is a partial success with a warning");
  require(incomplete_sheet_names(outcome) == std::vector<std::string>{"Alpha"},
          "the sheet the stream stopped in is named as not read to the end");
  for (const auto& warning : outcome.warnings) {
    require(!warning.message.contains("without its done event") ||
                warning.code == docv1::WARNING_CODE_COLLECTOR_STREAM_INCOMPLETE,
            "the cut-short stream states its code");
  }

  outcome = run_calamine_script(CalamineScript::kNoDoneNoCells, &handle_calls);
  require(!outcome.success && outcome.code == grpc::StatusCode::UNAVAILABLE,
          "a stream cut short before any cell fails the leg: " + outcome.error);

  outcome = run_calamine_script(CalamineScript::kExhausted, &handle_calls);
  require(!outcome.success && outcome.code == grpc::StatusCode::RESOURCE_EXHAUSTED
              && outcome.protocol == grparse::CollectorProtocol::kCurrent,
          "the collector's own status class survives: " + outcome.error);
  require(handle_calls == 0, "only UNIMPLEMENTED falls back to the handle path");
}

namespace {

// A terminal in-band sheet error, then a server that keeps the stream open:
// the client must cancel the call rather than wait in Finish for messages
// it will never read.
class TerminalErrorCalamineService final : public calaminev1::CalamineService::Service {
 public:
  grpc::Status OpenWorkbook(
      grpc::ServerContext*,
      grpc::ServerReader<calaminev1::OpenWorkbookRequest>* reader,
      calaminev1::OpenWorkbookResponse* response) override {
    calaminev1::OpenWorkbookRequest frame;
    while (reader->Read(&frame)) {
    }
    response->set_workbook_id("wb-7");
    calaminev1::Sheet* sheet = response->mutable_metadata()->add_sheets();
    sheet->set_name("Poisoned");
    sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    return grpc::Status::OK;
  }

  grpc::Status StreamWorksheetRange(
      grpc::ServerContext* context, const calaminev1::StreamWorksheetRangeRequest*,
      grpc::ServerWriter<calaminev1::StreamWorksheetRangeResponse>* writer) override {
    calaminev1::StreamWorksheetRangeResponse event;
    event.mutable_error()->set_terminal(true);
    event.mutable_error()->mutable_error()->set_message("cell table corrupt");
    writer->Write(event);
    while (!context->IsCancelled()) {
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return grpc::Status::OK;
  }

  grpc::Status CloseWorkbook(grpc::ServerContext*,
                             const calaminev1::CloseWorkbookRequest*,
                             calaminev1::CloseWorkbookResponse* response) override {
    response->set_closed(true);
    return grpc::Status::OK;
  }
};

}  // namespace

void verify_calamine_terminal_error_does_not_wait_out_the_deadline() {
  TerminalErrorCalamineService service;
  ServerFixture server(&service);
  const auto started = std::chrono::steady_clock::now();
  const auto outcome = grparse::collect_calamine_document(
      server.channel(), "bytes", std::chrono::system_clock::now() + std::chrono::seconds{60});
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(!outcome.success && outcome.error.contains("cell table corrupt") &&
              outcome.code == grpc::StatusCode::INVALID_ARGUMENT,
          "the terminal in-band error is the outcome: " + outcome.error);
  require(elapsed < std::chrono::seconds{30},
          "the leg cancels the sheet call instead of waiting on its deadline");
}

void verify_calamine_sheet_failure_still_closes() {
  FailingSheetCalamineService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(!outcome.success && outcome.error.contains("Broken"),
          "a sheet that produced nothing fails the leg naming the sheet");
  require(service.closed() == 1,
          "the workbook handle is closed even when the read fails");
}

// The shared schema's TableData.origin: a sheet table holds its used range
// only, and says where grid cell (0, 0) sits in the sheet. calamine's rows
// arrive anchored at column A and at their sheet rows, so the fold used to
// write a table with four blank rows and two blank columns ahead of the
// data.
void verify_calamine_cuts_a_sheet_table_to_its_used_range() {
  OffsetSheetCalamineService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.success, "calamine collection succeeds: " + outcome.error);
  require(outcome.document.tables_size() == 1, "the sheet folds into one table");
  const docv1::TableData& data = outcome.document.tables(0).data();
  require(data.has_origin() && data.origin().row() == 4 && data.origin().col() == 2,
          "the table's origin is its first cell, C5, got " + origin_text(data));
  require(data.num_rows() == 3 && data.num_cols() == 3,
          "the table holds the used range only, got " + std::to_string(data.num_rows()) +
              " x " + std::to_string(data.num_cols()));
  require(data.table_cells_size() == 9, "every cell of the range folds");
  const docv1::TableCell& first = data.table_cells(0);
  require(first.start_row_offset_idx() == 0 && first.start_col_offset_idx() == 0 &&
              first.text() == "Region" && first.column_header(),
          "grid cell (0, 0) is C5, and the declared header row is marked there");
  const docv1::TableCell& last = data.table_cells(8);
  require(last.start_row_offset_idx() == 2 && last.end_row_offset_idx() == 3 &&
              last.start_col_offset_idx() == 2 && last.end_col_offset_idx() == 3 &&
              last.value().number() == 4.25 && !last.column_header(),
          "E7 sits at its sheet address minus the origin");
  require(data.columns_size() == 3 && data.columns(1).name() == "Units",
          "a declared table across the used width names the columns");
  require(data.declared_tables(0).range().start().row() == 4 &&
              data.declared_tables(0).range().start().col() == 2,
          "the declaration keeps the sheet's own addresses");
  require(data.row_prov_size() == 3 && data.row_prov(0).grid().row() == 4,
          "row provenance keeps the sheet's own rows");
}

void verify_calamine_unreachable_endpoint_degrades() {
  const auto channel = grpc::CreateChannel("127.0.0.1:1",
                                           grpc::InsecureChannelCredentials());
  const auto outcome = grparse::collect_calamine_document(channel, "bytes");
  require(!outcome.success && outcome.code == grpc::StatusCode::UNAVAILABLE,
          "an unreachable calamine collector degrades to UNAVAILABLE");
}

}  // namespace document_collectors_test

