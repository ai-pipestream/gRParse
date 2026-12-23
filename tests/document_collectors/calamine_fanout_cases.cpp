// A workbook read by calamine beside the office collector: whose body and
// whose cells stand.

#include "cases.h"
#include "calamine_fakes.h"

#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse.pb.h"
#include "calamine/v1/calamine_service.grpc.pb.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_collectors.h"
#include "grparse/document_merge.h"
#include "support/check.h"

namespace document_collectors_test {

namespace parsev1 = ai::pipestream::parse::v1;

namespace {

const docv1::FieldSource* meta_source_of(const docv1::DocumentMeta& meta,
                                         const std::string& field) {
  for (const auto& entry : meta.field_sources()) {
    if (entry.field() == field) return &entry;
  }
  return nullptr;
}

// The base the service stamps before any collector runs, the way
// parse_source does: the origin's mimetype is what the claim ranks score
// against, and the stamp is attributed like any other claimant.
docv1::Document stamped_base(const std::string& mimetype) {
  docv1::Document base;
  base.mutable_body()->set_self_ref("#/body");
  base.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base.mutable_furniture()->set_self_ref("#/furniture");
  base.mutable_furniture()->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
  base.mutable_origin()->set_filename("book.xlsx");
  base.mutable_origin()->set_mimetype(mimetype);
  docv1::CollectorSource stamp;
  stamp.set_collector("grparse");
  grparse::claim_fields(base.mutable_origin(), stamp);
  return base;
}

// The routed libreoffice primary's reading of the same bytes: a title and a
// paragraph in the body, plus its own idea of the document's title.
grparse::CollectorOutcome office_outcome() {
  grparse::CollectorOutcome outcome;
  outcome.success = true;
  outcome.document.mutable_body()->set_self_ref("#/body");
  outcome.document.mutable_furniture()->set_self_ref("#/furniture");
  outcome.document.mutable_source_meta()->set_title("Office Title");
  auto* title = outcome.document.add_texts()->mutable_title()->mutable_base();
  title->set_self_ref("#/texts/0");
  title->mutable_parent()->set_ref("#/body");
  title->set_label(docv1::DOC_ITEM_LABEL_TITLE);
  title->set_text("Converted Title");
  outcome.document.mutable_body()->add_children()->set_ref("#/texts/0");
  auto* paragraph = outcome.document.add_texts()->mutable_text()->mutable_base();
  paragraph->set_self_ref("#/texts/1");
  paragraph->mutable_parent()->set_ref("#/body");
  paragraph->set_label(docv1::DOC_ITEM_LABEL_PARAGRAPH);
  paragraph->set_text("office paragraph");
  outcome.document.mutable_body()->add_children()->set_ref("#/texts/1");
  return outcome;
}

constexpr const char* kXlsxMimetype =
    "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet";

}  // namespace

// A routed workbook plan with calamine wired runs the leg beside the
// libreoffice default. The leg reads the same bytes, so its body reading
// must not merge on top of the primary's: the merged document carries the
// body once.
void verify_calamine_fanout_merges_without_a_second_body() {
  FakeCalamineService service;
  ServerFixture server(&service);

  std::vector<grparse::PlannedCollector> plan;
  plan.push_back({parsev1::COLLECTOR_LIBREOFFICE, [] { return office_outcome(); }});
  grparse::PlannedCollector calamine;
  calamine.id = parsev1::COLLECTOR_CALAMINE;
  calamine.office_fanout = true;
  calamine.run = [channel = server.channel()] {
    return grparse::collect_calamine_document(channel, std::string(100, 'x'));
  };
  plan.push_back(std::move(calamine));

  auto result = grparse::run_collectors(std::move(plan), stamped_base(kXlsxMimetype));
  require(result.succeeded == 2 && result.failures.empty(),
          "both the primary and the fan-out leg contribute");
  require(result.document.texts_size() == 2 &&
              result.document.texts(0).title().base().text() == "Converted Title" &&
              result.document.texts(1).text().base().text() == "office paragraph",
          "the body lands once, from the primary");
  require(result.document.tables_size() == 0 && result.document.groups_size() == 0 &&
              result.document.named_ranges_size() == 0,
          "the fan-out leg's sheet groups, tables and named ranges drop with its "
          "body reading");
  require(result.document.source_meta().title() == "Quarterly totals" &&
              meta_source_of(result.document.source_meta(), "title") != nullptr &&
              meta_source_of(result.document.source_meta(), "title")->source().collector() ==
                  "calamine",
          "source workbook metadata follows the existing spreadsheet claim rank");
  bool kept_office_title = false;
  for (const auto& claim : result.document.claims()) {
    if (claim.source().collector() == "libreoffice"
        && claim.source_meta().title() == "Office Title") kept_office_title = true;
  }
  require(kept_office_title, "the competing office title remains a typed claim");
}

// A workbook whose libreoffice leg fails still parses: the calamine leg is
// the only body the parse gets, and its full reading lands.
void verify_calamine_fanout_keeps_its_body_when_the_primary_failed() {
  FakeCalamineService service;
  ServerFixture server(&service);

  std::vector<grparse::PlannedCollector> plan;
  plan.push_back({parsev1::COLLECTOR_LIBREOFFICE, [] {
                    grparse::CollectorOutcome outcome;
                    outcome.error = "libreoffice collector: worker crashed";
                    outcome.code = grpc::StatusCode::UNAVAILABLE;
                    return outcome;
                  }});
  grparse::PlannedCollector calamine;
  calamine.id = parsev1::COLLECTOR_CALAMINE;
  calamine.office_fanout = true;
  calamine.run = [channel = server.channel()] {
    return grparse::collect_calamine_document(channel, std::string(100, 'x'));
  };
  plan.push_back(std::move(calamine));

  auto result = grparse::run_collectors(std::move(plan), stamped_base(kXlsxMimetype));
  require(result.succeeded == 1 && result.failures.size() == 1 &&
              result.failures[0].id == parsev1::COLLECTOR_LIBREOFFICE &&
              result.failures[0].code == grpc::StatusCode::UNAVAILABLE,
          "the failed primary degrades to a failure entry and the fan-out leg survives");
  require(result.document.groups_size() == 2 && result.document.tables_size() == 2 &&
              result.document.named_ranges_size() == 1,
          "with no primary body, the calamine reading is the document");
}

namespace {

// The routed libreoffice primary's reading of a workbook: one sheet group
// per name, each holding a table of two rows it read in full.
grparse::CollectorOutcome office_workbook_outcome(const std::vector<std::string>& sheets) {
  grparse::CollectorOutcome outcome;
  outcome.success = true;
  docv1::Document& document = outcome.document;
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  for (const std::string& name : sheets) {
    docv1::GroupItem* group = document.add_groups();
    group->set_self_ref("#/groups/" + std::to_string(document.groups_size() - 1));
    group->mutable_parent()->set_ref("#/body");
    group->set_name(name);
    group->set_label(docv1::GROUP_LABEL_SHEET);
    document.mutable_body()->add_children()->set_ref(group->self_ref());
    docv1::TableItem* table = document.add_tables();
    table->set_self_ref("#/tables/" + std::to_string(document.tables_size() - 1));
    table->mutable_parent()->set_ref(group->self_ref());
    table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
    table->add_source()->mutable_collector()->set_collector("libreoffice");
    group->add_children()->set_ref(table->self_ref());
    for (int row = 0; row < 2; ++row) {
      docv1::TableCell* cell = table->mutable_data()->add_table_cells();
      cell->set_start_row_offset_idx(row);
      cell->set_end_row_offset_idx(row + 1);
      cell->set_start_col_offset_idx(0);
      cell->set_end_col_offset_idx(1);
      cell->set_row_span(1);
      cell->set_col_span(1);
      cell->set_text("libreoffice " + name + " row " + std::to_string(row));
    }
    table->mutable_data()->set_num_rows(2);
    table->mutable_data()->set_num_cols(1);
  }
  return outcome;
}

// Runs the routed workbook plan: the libreoffice reading of `sheets`, then
// `calamine` as the fan-out leg beside it.
grparse::CoordinatorResult run_workbook_plan(const std::vector<std::string>& sheets,
                                             grparse::CollectorOutcome calamine) {
  std::vector<grparse::PlannedCollector> plan;
  plan.push_back({parsev1::COLLECTOR_LIBREOFFICE,
                  [sheets] { return office_workbook_outcome(sheets); }});
  grparse::PlannedCollector leg;
  leg.id = parsev1::COLLECTOR_CALAMINE;
  leg.office_fanout = true;
  leg.run = [calamine = std::move(calamine)] { return calamine; };
  plan.push_back(std::move(leg));
  return grparse::run_collectors(std::move(plan), stamped_base(kXlsxMimetype));
}

// The sheet table at `index` still holds the two rows libreoffice read, the
// table names libreoffice alone as its reader, and the caller is told so by
// code: a calamine warning that names the table and says its cells were
// not adopted.
void require_libreoffice_cells_stand(const grparse::CoordinatorResult& result, int index,
                                     const std::string& sheet) {
  const docv1::TableItem& table = result.document.tables(index);
  require(table.data().table_cells_size() == 2 &&
              table.data().table_cells(0).text() == "libreoffice " + sheet + " row 0" &&
              table.data().table_cells(1).text() == "libreoffice " + sheet + " row 1",
          "sheet " + sheet + " keeps the cells libreoffice read in full, found " +
              std::to_string(table.data().table_cells_size()) + " cell(s)");
  require(table.source_size() == 1 && table.source(0).collector().collector() == "libreoffice",
          "sheet " + sheet + " names libreoffice alone as the reader of its cells");
  bool told = false;
  for (const auto& [collector, warning] : result.warnings) {
    if (collector == parsev1::COLLECTOR_CALAMINE &&
        warning.code == docv1::WARNING_CODE_SHEET_CELLS_NOT_ADOPTED &&
        warning.item_ref == table.self_ref()) {
      require(warning.message.contains("'" + sheet + "'"), "the words name the sheet too");
      told = true;
    }
  }
  require(told, "sheet " + sheet + " has a SHEET_CELLS_NOT_ADOPTED warning on " +
                    table.self_ref());
}

// The sheet table at `index` took calamine's one cell, and nothing says its
// cells were held back.
void require_calamine_cells_adopted(const grparse::CoordinatorResult& result, int index,
                                    const std::string& sheet) {
  const docv1::TableItem& table = result.document.tables(index);
  require(table.data().table_cells_size() == 1 && table.data().table_cells(0).text() == "42" &&
              table.source(0).collector().collector() == "calamine",
          "sheet " + sheet + ", read to its end, takes calamine's cells");
  for (const auto& [collector, warning] : result.warnings) {
    require(warning.item_ref != table.self_ref(),
            "no warning is about sheet " + sheet + ": " + warning.message);
  }
}

}  // namespace

// A calamine leg that reads a workbook only in part is still a successful
// leg, but a sheet it did not read to the end is not the sheet: libreoffice
// read every cell of it, and those cells must stand. Swapping them for the
// part calamine got through loses cells behind an OK status.
void verify_calamine_partial_read_keeps_libreoffice_cells() {
  int handle_calls = 0;
  // The stream dies inside the second of three sheets. Nothing marks the
  // end of a sheet's part but the next sheet's first event or the done
  // event, so the second sheet cannot be told from a complete one by its
  // cells; the third never started.
  auto outcome = run_calamine_script(CalamineScript::kDiesInSecondSheet, &handle_calls);
  require(outcome.success, "a stream cut short after cells is a partial success: " +
                               outcome.error);
  require(incomplete_sheet_names(outcome) == std::vector<std::string>{"Beta", "Gamma"},
          "the sheet the stream stopped in and the one never begun are named");
  auto result = run_workbook_plan({"Alpha", "Beta", "Gamma"}, std::move(outcome));
  require(result.succeeded == 2 && result.document.tables_size() == 3,
          "both legs contribute and the workbook keeps its three sheet tables");
  require_calamine_cells_adopted(result, 0, "Alpha");
  require_libreoffice_cells_stand(result, 1, "Beta");
  require_libreoffice_cells_stand(result, 2, "Gamma");

  // A terminal in-band error ends one sheet's part and the stream goes on:
  // the failed sheet keeps libreoffice's cells, the one after it is adopted.
  outcome = run_calamine_script(CalamineScript::kFirstSheetFails, &handle_calls);
  require(outcome.success, "a sheet after a failed one still folds: " + outcome.error);
  result = run_workbook_plan({"Alpha", "Beta"}, std::move(outcome));
  require_libreoffice_cells_stand(result, 0, "Alpha");
  require_calamine_cells_adopted(result, 1, "Beta");
}

namespace {

// The handle path of a server that predates ParseWorkbook: three sheets, of
// which the first reads whole and the second fails after one cell.
class DiesInSecondSheetHandleService final : public calaminev1::CalamineService::Service {
 public:
  grpc::Status OpenWorkbook(
      grpc::ServerContext*,
      grpc::ServerReader<calaminev1::OpenWorkbookRequest>* reader,
      calaminev1::OpenWorkbookResponse* response) override {
    calaminev1::OpenWorkbookRequest frame;
    while (reader->Read(&frame)) {
    }
    response->set_workbook_id("wb-3");
    for (const char* name : {"Alpha", "Beta", "Gamma"}) {
      calaminev1::Sheet* sheet = response->mutable_metadata()->add_sheets();
      sheet->set_name(name);
      sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    }
    return grpc::Status::OK;
  }

  grpc::Status StreamWorksheetRange(
      grpc::ServerContext*, const calaminev1::StreamWorksheetRangeRequest* request,
      grpc::ServerWriter<calaminev1::StreamWorksheetRangeResponse>* writer) override {
    calaminev1::StreamWorksheetRangeResponse event;
    calaminev1::WorksheetRow* row = event.mutable_rows()->add_rows();
    row->set_row_index(0);
    row->add_values()->set_int_value(42);
    writer->Write(event);
    if (request->sheet().sheet_index() == 1) {
      return grpc::Status(grpc::StatusCode::INTERNAL, "sheet read blew up");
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

// The handle path stops at the first sheet that fails, so the failed sheet
// and every sheet after it keep libreoffice's cells.
void verify_calamine_handle_partial_read_keeps_libreoffice_cells() {
  DiesInSecondSheetHandleService service;
  ServerFixture server(&service);
  auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.success && outcome.protocol == grparse::CollectorProtocol::kLegacyFallback,
          "a later sheet's failure on the handle path is a partial success: " + outcome.error);
  require(incomplete_sheet_names(outcome) == std::vector<std::string>{"Beta", "Gamma"},
          "the failed sheet and the one never asked for are named");
  const auto result = run_workbook_plan({"Alpha", "Beta", "Gamma"}, std::move(outcome));
  require(result.succeeded == 2 && result.document.tables_size() == 3,
          "both legs contribute and the workbook keeps its three sheet tables");
  require_calamine_cells_adopted(result, 0, "Alpha");
  require_libreoffice_cells_stand(result, 1, "Beta");
  require_libreoffice_cells_stand(result, 2, "Gamma");
}

}  // namespace document_collectors_test

