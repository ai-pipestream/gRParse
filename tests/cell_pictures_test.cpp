// Pictures inside the cells of a workbook, read through the calamine
// collector from a fake server.

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>

#include <grpcpp/grpcpp.h>

#include "calamine/v1/calamine_service.grpc.pb.h"
#include "grparse/document_collectors.h"
#include "support/check.h"

namespace {

namespace calaminev1 = calamine::v1;
namespace docv1 = ai::pipestream::document::v1;
using grparse_test::require;

class ServerFixture {
 public:
  explicit ServerFixture(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) {
      throw std::runtime_error("fake collector server failed to start");
    }
  }
  ~ServerFixture() {
    if (server_ != nullptr) server_->Shutdown();
  }

  std::shared_ptr<grpc::Channel> channel() const {
    return grpc::CreateChannel("127.0.0.1:" + std::to_string(port_),
                               grpc::InsecureChannelCredentials());
  }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

// A workbook with a picture inside a cell: the cell states #VALUE! for older
// readers, and the pictures part, which the client asks for in a call of its
// own, says which cell it is in.
class CellPictureCalamineService final : public calaminev1::CalamineService::Service {
 public:
  explicit CellPictureCalamineService(bool pictures_fail) : pictures_fail_(pictures_fail) {}

  grpc::Status ParseWorkbook(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<calaminev1::ParseWorkbookResponse,
                               calaminev1::ParseWorkbookRequest>* stream) override {
    calaminev1::ParseWorkbookRequest frame;
    stream->Read(&frame);
    const calaminev1::ParseWorkbookOpen open = frame.open();
    while (stream->Read(&frame)) {
    }
    calaminev1::ParseWorkbookResponse event;
    event.mutable_metadata()->set_detected_format(calaminev1::WORKBOOK_FORMAT_XLSX);
    calaminev1::Sheet* sheet = event.mutable_metadata()->mutable_metadata()->add_sheets();
    sheet->set_name("Stock");
    sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    stream->Write(event);
    if (open.emit_ranges()) {
      event.Clear();
      calaminev1::WorksheetRow* row =
          event.mutable_range()->mutable_event()->mutable_rows()->add_rows();
      row->set_row_index(2);
      row->add_values()->set_string_value("apple");
      for (int i = 0; i < 2; ++i) row->add_values()->set_error(calaminev1::CELL_ERROR_TYPE_VALUE);
      stream->Write(event);
    }
    if (open.emit_pictures()) {
      if (pictures_fail_) return grpc::Status(grpc::StatusCode::INTERNAL, "pictures lost");
      const auto write = [&](uint32_t column, const std::string& name) {
        event.Clear();
        calaminev1::Picture* picture = event.mutable_picture()->mutable_picture();
        picture->set_sheet_name("Stock");
        picture->set_row(2);
        picture->set_col(column);
        picture->set_name(name);
        picture->set_data("\x89PNG\r\n\x1a\n");
        stream->Write(event);
      };
      write(1, "");           // inside B3
      write(2, "Picture 1");  // floating over C3
    }
    event.Clear();
    event.mutable_done();
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  bool pictures_fail_;
};

void verify_calamine_puts_pictures_inside_their_cells() {
  CellPictureCalamineService service(false);
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.success && outcome.warnings.empty(), "the workbook reads whole");
  const docv1::Document& document = outcome.document;
  const docv1::TableItem& table = document.tables(0);
  const docv1::TableCell& photo = table.data().table_cells(1);
  require(photo.text().empty() && !photo.value().has_error() &&
              photo.ref().ref() == "#/pictures/0",
          "the picture is the cell's content, not the error in its place");
  require(document.pictures_size() == 1 &&
              document.pictures(0).parent().ref() == table.self_ref() &&
              document.pictures(0).image().mimetype() == "image/png" &&
              document.pictures(0).prov(0).grid().row() == 2 &&
              document.pictures(0).prov(0).grid().col() == 1,
          "it is a picture under the table, at its cell");
  require(table.data().table_cells(2).text() == "#VALUE!",
          "an error under a floating picture is still an error");
}

void verify_calamine_names_lost_cell_pictures() {
  CellPictureCalamineService service(true);
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.success, "the cells are read, so the leg succeeds");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0].message.find("pictures lost") != std::string::npos,
          "and says which part it lost");
  require(outcome.document.tables(0).data().table_cells(1).text() == "#VALUE!",
          "the cell keeps what the file states");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("cell_pictures_test", "ok", {
      verify_calamine_puts_pictures_inside_their_cells,
      verify_calamine_names_lost_cell_pictures,
  });
}
