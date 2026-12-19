// A backend table's grid must be num_rows rows of num_cols cells. The rule
// on its own, then collect_pdf refusing a pdf backend Document whose table
// has a short grid row (pdf-inspector's rows outside a detected grid).

#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/document_collectors.h"
#include "grparse/table_grid_shape.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::pipestream::pdf::v1;

namespace {

using grparse_test::require;

docv1::TableCell unit_cell(int row, int col) {
  docv1::TableCell cell;
  cell.set_row_span(1);
  cell.set_col_span(1);
  cell.set_start_row_offset_idx(row);
  cell.set_end_row_offset_idx(row + 1);
  cell.set_start_col_offset_idx(col);
  cell.set_end_col_offset_idx(col + 1);
  cell.set_text("v");
  return cell;
}

// A two-row, three-column table; the second row holds `second_row` cells.
docv1::Document table_document(int second_row) {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  auto* table = document.add_tables();
  table->set_self_ref("#/tables/0");
  table->mutable_parent()->set_ref("#/body");
  table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
  auto* data = table->mutable_data();
  data->set_num_rows(2);
  data->set_num_cols(3);
  const int widths[] = {3, second_row};
  for (int row = 0; row < 2; ++row) {
    auto* grid_row = data->add_grid();
    for (int col = 0; col < widths[row]; ++col) {
      *data->add_table_cells() = unit_cell(row, col);
      *grid_row->add_cells() = unit_cell(row, col);
    }
  }
  document.mutable_body()->add_children()->set_ref("#/tables/0");
  return document;
}

void verify_the_rule() {
  require(!grparse::table_grid_shape_error(table_document(3)).has_value(), "a full grid passes");
  const auto short_row = grparse::table_grid_shape_error(table_document(2));
  require(short_row.has_value() && *short_row == "tables[0].data.grid[1] has 2 cells, num_cols is 3",
          "a short row is named by path: " + short_row.value_or(""));

  docv1::Document rows_missing = table_document(3);
  rows_missing.mutable_tables(0)->mutable_data()->set_num_rows(4);
  const auto missing = grparse::table_grid_shape_error(rows_missing);
  require(missing.has_value() && missing->contains("has 2 rows, num_rows is 4"),
          "a grid with fewer rows than num_rows is named");

  docv1::Document no_grid = table_document(2);
  no_grid.mutable_tables(0)->mutable_data()->clear_grid();
  require(!grparse::table_grid_shape_error(no_grid).has_value(),
          "a table that sends no grid is not judged by one");
}

class ShortRowPdfBackend final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext* /*context*/,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream) override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    pdfv1::ParsePdfResponse info;
    info.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_TEXT_BASED);
    info.mutable_info()->set_page_count(1);
    stream->Write(info);
    pdfv1::ParsePdfResponse page;
    page.mutable_page()->set_page_no(1);
    page.mutable_page()->set_markdown("| a | b | c |\n| --- | --- | --- |\n| v | v |");
    stream->Write(page);
    pdfv1::ParsePdfResponse document;
    *document.mutable_document() = table_document(2);
    stream->Write(document);
    pdfv1::ParsePdfResponse trailer;
    trailer.mutable_status()->set_pages_extracted(1);
    stream->Write(trailer);
    return grpc::Status::OK;
  }
};

void verify_collect_pdf_refuses_a_short_grid_row() {
  ShortRowPdfBackend backend;
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&backend);
  const std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  if (!server || port == 0) throw std::runtime_error("failed to start the fake pdf backend");
  auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port),
                                     grpc::InsecureChannelCredentials());
  const grparse::PdfParseResult parsed =
      grparse::collect_pdf(channel, "%PDF-1.4\n", grparse::kNoCollectorDeadline, std::nullopt, {});
  server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  require(!parsed.outcome.success && parsed.outcome.code == grpc::StatusCode::INVALID_ARGUMENT &&
              parsed.outcome.error ==
                  "collector returned a malformed table: tables[0].data.grid[1] has 2 cells, "
                  "num_cols is 3",
          "the backend Document is refused with the table named: " + parsed.outcome.error);
}

}  // namespace

int main() {
  return grparse_test::run_test_main("table-grid-shape-test", {
      verify_the_rule,
      verify_collect_pdf_refuses_a_short_grid_row,
  });
}
