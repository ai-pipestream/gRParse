#pragma once

// The workbook the calamine fakes serve, and the services that serve it.

#include "common.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "calamine/v1/calamine_service.grpc.pb.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_collectors.h"

namespace document_collectors_test {

namespace calaminev1 = calamine::v1;

// The two-sheet workbook every calamine fake serves, on both wires: the
// metadata names two sheets and a defined name, and each sheet's range
// events carry typed cells. ParseWorkbook serves it on one stream; with
// `bidi` off the fake predates that RPC and answers UNIMPLEMENTED, and the
// handle lifecycle serves it instead: OpenWorkbook uploads and names the
// sheets, StreamWorksheetRange serves cells per sheet index, CloseWorkbook
// counts its calls so the tests can prove the handle is always released.
inline void fill_calamine_metadata(calaminev1::Metadata* metadata) {
  auto* properties = metadata->mutable_properties();
  properties->set_title("Quarterly totals");
  properties->set_creator("Example author");
  properties->set_created("2026-01-02T03:04:05Z");
  properties->set_modified("source-specific date");
  properties->set_revision("003");
  properties->set_company("Example Ltd");
  properties->set_description("Declared workbook metadata");
  calaminev1::Sheet* first = metadata->add_sheets();
  first->set_name("First");
  first->set_typ(calaminev1::SHEET_TYPE_WORKSHEET);
  first->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
  calaminev1::Sheet* second = metadata->add_sheets();
  second->set_name("Second");
  second->set_typ(calaminev1::SHEET_TYPE_WORKSHEET);
  second->set_visible(calaminev1::SHEET_VISIBLE_HIDDEN);
  calaminev1::DefinedName* name = metadata->add_defined_names();
  name->set_name("Answer");
  name->set_definition("First!$B$2");
}

inline std::vector<calaminev1::StreamWorksheetRangeResponse> calamine_sheet_events(uint32_t index) {
  std::vector<calaminev1::StreamWorksheetRangeResponse> events;
  calaminev1::StreamWorksheetRangeResponse event;
  event.mutable_started()->set_sheet_name(index == 0 ? "First" : "Second");
  if (index == 0) {
    auto* declared = event.mutable_started()->add_tables();
    declared->set_name("Scores");
    declared->mutable_range()->mutable_start()->set_row(0);
    declared->mutable_range()->mutable_start()->set_col(0);
    declared->mutable_range()->mutable_end()->set_row(2);
    declared->mutable_range()->mutable_end()->set_col(5);
    declared->set_header_row_count(1);
    for (const auto* name : {"Name", "Score", "Enabled", "When", "Date", "Error"}) {
      declared->add_columns(name);
    }
    auto* format = event.mutable_started()->add_number_formats();
    format->set_style_id(2);
    format->set_format_id(2);
    format->set_code("0.00");
    format->set_kind(calaminev1::NUMBER_FORMAT_KIND_OTHER);
  }
  if (index == 1) {
    // B1:C1 is merged: the ISO date at B1 spans it, C1 is covered.
    calaminev1::Dimensions* area = event.mutable_started()->add_merged_regions();
    area->mutable_start()->set_row(0);
    area->mutable_start()->set_col(1);
    area->mutable_end()->set_row(0);
    area->mutable_end()->set_col(2);
  }
  events.push_back(event);
  if (index == 0) {
    event.Clear();
    calaminev1::WorksheetRowBatch* batch = event.mutable_rows();
    calaminev1::WorksheetRow* header = batch->add_rows();
    header->set_row_index(0);
    header->add_values()->set_string_value("Name");
    header->add_values()->set_string_value("Score");
    auto* styled_empty = header->add_values();
    styled_empty->mutable_empty();
    styled_empty->set_style_id(2);
    events.push_back(event);
    // Row 1 holds nothing: the contract says so with one row_gap event
    // rather than a blank row, and the fold must not count it as data.
    event.Clear();
    calaminev1::WorksheetRowGap* gap = event.mutable_row_gap();
    gap->set_first_row_index(1);
    gap->set_row_count(1);
    events.push_back(event);
    event.Clear();
    batch = event.mutable_rows();
    calaminev1::WorksheetRow* data = batch->add_rows();
    data->set_row_index(2);
    // One past 2^53: the first integer a double cannot hold.
    data->add_values()->set_int_value(9007199254740993);
    auto* formula_cell = data->add_values();
    formula_cell->set_float_value(2.5);
    formula_cell->set_formula("5/2");
    formula_cell->set_style_id(2);
    data->add_values()->set_bool_value(true);
    // 45943.5 is 2025-10-13 12:00:00 in the 1900 date system (the
    // contract's own example); 45000 is 2023-03-15 with no time of day.
    calaminev1::CellData* when = data->add_values();
    when->mutable_date_time()->set_value(45943.5);
    calaminev1::CellData* day = data->add_values();
    day->mutable_date_time()->set_value(45000);
    data->add_values()->set_error(calaminev1::CELL_ERROR_TYPE_DIV0);
    data->add_values()->mutable_empty();
    events.push_back(event);
  } else {
    // 45000.999999 rounds up to midnight: 2023-03-16 00:00:00.
    event.Clear();
    calaminev1::WorksheetRow* row = event.mutable_rows()->add_rows();
    row->set_row_index(0);
    row->add_values()->mutable_date_time()->set_value(45000.999999);
    // ODS spells its dates as ISO text; a bare time of day stays text.
    row->add_values()->set_date_time_iso("2015-04-13");
    row->add_values()->set_date_time_iso("09:30:00");
    // An eight-digit reference keeps plain notation.
    row->add_values()->set_float_value(10412459);
    events.push_back(event);
  }
  return events;
}

class FakeCalamineService final : public calaminev1::CalamineService::Service {
 public:
  explicit FakeCalamineService(bool bidi = true) : bidi_(bidi) {}

  grpc::Status ParseWorkbook(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<calaminev1::ParseWorkbookResponse,
                               calaminev1::ParseWorkbookRequest>* stream) override {
    if (!bidi_) {
      return grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "ParseWorkbook");
    }
    calaminev1::ParseWorkbookRequest frame;
    if (!stream->Read(&frame) || !frame.has_open()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "open must come first");
    }
    const calaminev1::ParseWorkbookOpen open = frame.open();
    if (!open.emit_ranges() || !open.range_options().include_formulas()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "ranges with formulas must be requested");
    }
    while (stream->Read(&frame)) {
      if (!frame.has_chunk()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "only chunks follow open");
      }
      bytes_received_ += frame.chunk().data().size();
      if (frame.chunk().last()) break;
    }
    if (bytes_received_ == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "no bytes");
    }
    calaminev1::ParseWorkbookResponse event;
    event.mutable_metadata()->set_detected_format(calaminev1::WORKBOOK_FORMAT_XLSX);
    fill_calamine_metadata(event.mutable_metadata()->mutable_metadata());
    stream->Write(event);
    for (uint32_t index = 0; index < 2; ++index) {
      for (const auto& range : calamine_sheet_events(index)) {
        event.Clear();
        event.mutable_range()->set_sheet_index(index);
        *event.mutable_range()->mutable_event() = range;
        stream->Write(event);
      }
    }
    event.Clear();
    event.mutable_done()->set_range_sheets(2);
    stream->Write(event);
    return grpc::Status::OK;
  }

  grpc::Status OpenWorkbook(
      grpc::ServerContext*,
      grpc::ServerReader<calaminev1::OpenWorkbookRequest>* reader,
      calaminev1::OpenWorkbookResponse* response) override {
    calaminev1::OpenWorkbookRequest frame;
    bool options_seen = false;
    std::string bytes;
    while (reader->Read(&frame)) {
      if (frame.has_options()) {
        options_seen = true;
      } else {
        bytes += frame.chunk();
      }
    }
    if (!options_seen || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake calamine expects options then bytes");
    }
    response->set_workbook_id("wb-1");
    response->set_detected_format(calaminev1::WORKBOOK_FORMAT_XLSX);
    fill_calamine_metadata(response->mutable_metadata());
    return grpc::Status::OK;
  }

  grpc::Status StreamWorksheetRange(
      grpc::ServerContext*, const calaminev1::StreamWorksheetRangeRequest* request,
      grpc::ServerWriter<calaminev1::StreamWorksheetRangeResponse>* writer) override {
    if (request->workbook_id() != "wb-1") {
      return grpc::Status(grpc::StatusCode::NOT_FOUND, "unknown handle");
    }
    if (!request->include_formulas()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "formulas must be requested");
    }
    for (const auto& event : calamine_sheet_events(request->sheet().sheet_index())) {
      writer->Write(event);
    }
    return grpc::Status::OK;
  }

  grpc::Status CloseWorkbook(grpc::ServerContext*,
                             const calaminev1::CloseWorkbookRequest* request,
                             calaminev1::CloseWorkbookResponse* response) override {
    if (request->workbook_id() == "wb-1") {
      ++closed_;
      response->set_closed(true);
    }
    return grpc::Status::OK;
  }

  int closed() const { return closed_; }
  size_t bytes_received() const { return bytes_received_; }

 private:
  bool bidi_;
  int closed_ = 0;
  size_t bytes_received_ = 0;
};

// ParseWorkbook outcomes the fold has to survive, one script per test.
enum class CalamineScript {
  kFirstSheetFails,    // sheet 0 terminal in band, sheet 1 has a cell
  kOnlySheetFails,     // the only sheet terminal in band
  kNoDoneAfterCells,   // one cell, then the stream ends without done
  kNoDoneNoCells,      // metadata, then the stream ends without done
  kExhausted,          // metadata, then RESOURCE_EXHAUSTED
  kDiesInSecondSheet,  // three sheets: one whole, one cell of the second, UNAVAILABLE
};

class ScriptedParseWorkbookService final : public calaminev1::CalamineService::Service {
 public:
  explicit ScriptedParseWorkbookService(CalamineScript script) : script_(script) {}

  grpc::Status ParseWorkbook(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<calaminev1::ParseWorkbookResponse,
                               calaminev1::ParseWorkbookRequest>* stream) override {
    calaminev1::ParseWorkbookRequest frame;
    while (stream->Read(&frame)) {
    }
    const int sheet_count = script_ == CalamineScript::kDiesInSecondSheet ? 3
                            : script_ == CalamineScript::kFirstSheetFails ? 2
                            : 1;
    calaminev1::ParseWorkbookResponse event;
    for (const char* name : {"Alpha", "Beta", "Gamma"}) {
      if (event.metadata().metadata().sheets_size() == sheet_count) break;
      calaminev1::Sheet* sheet = event.mutable_metadata()->mutable_metadata()->add_sheets();
      sheet->set_name(name);
      sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    }
    stream->Write(event);
    auto range = [&](uint32_t index, auto fill) {
      event.Clear();
      event.mutable_range()->set_sheet_index(index);
      fill(event.mutable_range()->mutable_event());
      stream->Write(event);
    };
    auto fail = [](calaminev1::StreamWorksheetRangeResponse* inner) {
      inner->mutable_error()->set_terminal(true);
      inner->mutable_error()->mutable_error()->set_message("cell table corrupt");
    };
    auto one_cell = [](calaminev1::StreamWorksheetRangeResponse* inner) {
      calaminev1::WorksheetRow* row = inner->mutable_rows()->add_rows();
      row->set_row_index(0);
      row->add_values()->set_int_value(42);
    };
    switch (script_) {
      case CalamineScript::kFirstSheetFails:
        range(0, fail);
        range(1, one_cell);
        break;
      case CalamineScript::kOnlySheetFails:
        range(0, fail);
        break;
      case CalamineScript::kNoDoneAfterCells:
        range(0, one_cell);
        return grpc::Status::OK;
      case CalamineScript::kNoDoneNoCells:
        return grpc::Status::OK;
      case CalamineScript::kExhausted:
        return grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED, "dense-cell budget");
      case CalamineScript::kDiesInSecondSheet:
        range(0, one_cell);
        range(1, one_cell);
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "worker died");
    }
    event.Clear();
    event.mutable_done();
    stream->Write(event);
    return grpc::Status::OK;
  }

  grpc::Status OpenWorkbook(grpc::ServerContext*,
                            grpc::ServerReader<calaminev1::OpenWorkbookRequest>*,
                            calaminev1::OpenWorkbookResponse*) override {
    ++handle_calls_;
    return grpc::Status(grpc::StatusCode::INTERNAL, "the handle path must not run");
  }

  int handle_calls() const { return handle_calls_; }

 private:
  CalamineScript script_;
  std::atomic<int> handle_calls_{0};
};

// The names of the sheets the leg says it did not read to the end, in the
// order it lists them.
inline std::vector<std::string> incomplete_sheet_names(const grparse::CollectorOutcome& outcome) {
  std::vector<std::string> names;
  for (const auto& sheet : outcome.incomplete_sheets) names.push_back(sheet.name);
  return names;
}

inline grparse::CollectorOutcome run_calamine_script(CalamineScript script, int* handle_calls) {
  ScriptedParseWorkbookService service(script);
  ServerFixture server(&service);
  auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  *handle_calls = service.handle_calls();
  return outcome;
}

}  // namespace document_collectors_test

