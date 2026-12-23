// Pictures inside the cells of a workbook, read through the calamine
// collector from a fake server, and where the exports show them.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "../src/targets/zip_writer.h"
#include "calamine/v1/calamine_service.grpc.pb.h"
#include "grparse/document_collectors.h"
#include "grparse/document_render.h"
#include "grparse/workbook_cells.h"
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
    grpc::ChannelArguments arguments;
    arguments.SetMaxReceiveMessageSize(-1);
    return grpc::CreateCustomChannel("127.0.0.1:" + std::to_string(port_),
                                     grpc::InsecureChannelCredentials(), arguments);
  }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

constexpr const char* kPng = "\x89PNG\r\n\x1a\n";

struct FakePicture {
  std::string sheet = "Stock";
  uint32_t column = 1;
  std::string name{};
  std::string data = kPng;
  std::string extension = "png";
};

enum class Fault {
  kNone,
  kPicturesFail,    // the call for the pictures fails after the last one
  kPictureInBand,   // it reports an error in the stream and ends well
  kPicturesNoDone,  // it ends well without its done event
  kPicturesStall,   // it sends nothing until the client gives up
  kSecondSheet,     // the stream of the cells fails inside the second sheet
  kCellsStall,      // it sends the first sheet's cells and nothing after them
};

// A workbook of one or two sheets, each with a text in A3 and #VALUE! in B3 and
// C3. The cells state the error for readers that know no pictures inside
// cells, and the pictures part, which the client asks for in a call of its
// own, says which cells hold one.
class CellPictureCalamineService final : public calaminev1::CalamineService::Service {
 public:
  Fault fault = Fault::kNone;
  std::vector<FakePicture> pictures = {
      {.column = 2, .name = "Picture 1"},  // floating over C3
      {.column = 1},                       // inside B3
  };
  std::vector<double> dates{};  // in D3 and on
  bool dates_from_1904 = false;
  bool dates_are_totals = false;
  bool merged = false;          // A3 and B3 are one area
  bool hidden_second_sheet = false;
  calaminev1::WorkbookFormat format = calaminev1::WORKBOOK_FORMAT_XLSX;

  // What the calls for the pictures were.
  std::atomic<int> picture_calls = 0;
  std::atomic<std::chrono::system_clock::time_point> picture_deadline{};

  grpc::Status ParseWorkbook(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<calaminev1::ParseWorkbookResponse,
                               calaminev1::ParseWorkbookRequest>* stream) override {
    calaminev1::ParseWorkbookRequest frame;
    stream->Read(&frame);
    const calaminev1::ParseWorkbookOpen open = frame.open();
    while (stream->Read(&frame)) {
    }
    const bool two_sheets = hidden_second_sheet || fault == Fault::kSecondSheet;
    calaminev1::ParseWorkbookResponse event;
    event.mutable_metadata()->set_detected_format(format);
    const auto add_sheet = [&event](const char* name, calaminev1::SheetVisible visible) {
      calaminev1::Sheet* sheet = event.mutable_metadata()->mutable_metadata()->add_sheets();
      sheet->set_name(name);
      sheet->set_visible(visible);
    };
    add_sheet("Stock", calaminev1::SHEET_VISIBLE_VISIBLE);
    if (two_sheets) {
      add_sheet("Later", hidden_second_sheet ? calaminev1::SHEET_VISIBLE_HIDDEN
                                             : calaminev1::SHEET_VISIBLE_VISIBLE);
    }
    stream->Write(event);
    if (open.emit_ranges()) {
      if (merged) {
        event.Clear();
        calaminev1::Dimensions* area =
            event.mutable_range()->mutable_event()->mutable_started()->add_merged_regions();
        area->mutable_start()->set_row(2);
        area->mutable_end()->set_row(2);
        area->mutable_end()->set_col(1);
        stream->Write(event);
      }
      event.Clear();
      calaminev1::WorksheetRow* row =
          event.mutable_range()->mutable_event()->mutable_rows()->add_rows();
      row->set_row_index(2);
      row->add_values()->set_string_value("apple");
      for (int i = 0; i < 2; ++i) row->add_values()->set_error(calaminev1::CELL_ERROR_TYPE_VALUE);
      for (const double date : dates) {
        calaminev1::ExcelDateTime* time = row->add_values()->mutable_date_time();
        time->set_value(date);
        time->set_is_1904(dates_from_1904);
        if (dates_are_totals) time->set_datetime_type(calaminev1::EXCEL_DATE_TIME_TYPE_TIME_DELTA);
      }
      stream->Write(event);
      if (two_sheets) {
        event.mutable_range()->set_sheet_index(1);
        stream->Write(event);
      }
      while (fault == Fault::kCellsStall && !context->IsCancelled()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      if (fault == Fault::kSecondSheet) return {grpc::StatusCode::INTERNAL, "sheet lost"};
    }
    if (open.emit_pictures()) {
      picture_deadline = context->deadline();
      ++picture_calls;
      while (fault == Fault::kPicturesStall && !context->IsCancelled()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      for (const FakePicture& fake : pictures) {
        event.Clear();
        calaminev1::Picture* picture = event.mutable_picture()->mutable_picture();
        picture->set_sheet_name(fake.sheet);
        picture->set_row(2);
        picture->set_col(fake.column);
        picture->set_name(fake.name);
        picture->set_data(fake.data);
        picture->set_extension(fake.extension);
        stream->Write(event);
      }
      if (fault == Fault::kPicturesFail) return {grpc::StatusCode::INTERNAL, "pictures lost"};
      if (fault == Fault::kPicturesNoDone) return grpc::Status::OK;
      if (fault == Fault::kPictureInBand) {
        event.Clear();
        event.mutable_picture()->mutable_error()->mutable_error()->set_message("part unreadable");
        stream->Write(event);
      }
    }
    event.Clear();
    event.mutable_done();
    stream->Write(event);
    return grpc::Status::OK;
  }
};

std::string package(const std::vector<std::string>& members) {
  std::vector<grparse::targets::BundleFile> files;
  files.reserve(members.size());
  for (const std::string& member : members) files.push_back({member, "x"});
  return grparse::targets::write_zip(files);
}

const docv1::TableCell& cell(const docv1::Document& document, int table, int index) {
  return document.tables(table).data().table_cells(index);
}

// The one warning of a leg that lost pictures.
void require_lost(const grparse::CollectorOutcome& outcome, const std::string& why,
                  bool out_of_time = false) {
  require(outcome.success, "the cells are read, so the leg succeeds");
  require(outcome.warnings.size() == 1, "one warning for: " + why);
  const grparse::Warning& warning = outcome.warnings[0];
  require(warning.message.find(why) != std::string::npos,
          "the warning says why, got: " + warning.message);
  require(warning.code == docv1::WARNING_CODE_COLLECTOR_STREAM_INCOMPLETE &&
              warning.ran_out_of_time == out_of_time,
          "by code, and whether the time ran out: " + why);
}

void verify_calamine_puts_pictures_inside_their_cells() {
  CellPictureCalamineService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.success && outcome.warnings.empty(), "the workbook reads whole");
  const docv1::Document& document = outcome.document;
  const docv1::TableItem& table = document.tables(0);
  const docv1::TableCell& photo = cell(document, 0, 1);
  require(photo.text().empty() && !photo.value().has_error() &&
              photo.ref().ref() == "#/pictures/0",
          "the picture is the cell's content, not the error in its place");
  require(document.pictures_size() == 1 &&
              document.pictures(0).parent().ref() == table.self_ref() &&
              document.pictures(0).content_layer() == docv1::CONTENT_LAYER_BODY &&
              document.pictures(0).image().mimetype() == "image/png" && table.children_size() == 1,
          "it is a picture under the table");
  require(document.pictures(0).prov_size() == 0, "with no place on a page that it does not have");
  require(cell(document, 0, 2).text() == "#VALUE!",
          "an error under a floating picture is still an error");
}

// The pictures are asked for only where there can be some: the call sends
// every floating picture too.
void verify_a_workbook_without_cell_pictures_is_read_once() {
  CellPictureCalamineService service;
  ServerFixture server(&service);
  const auto plain = grparse::collect_calamine_document(
      server.channel(), package({"xl/workbook.xml", "xl/media/image1.png"}));
  require(plain.success && plain.warnings.empty() && service.picture_calls == 0,
          "a package that lists no pictures inside cells has none");
  require(cell(plain.document, 0, 1).text() == "#VALUE!", "its error is an error");
  for (const char* part :
       {"xl/richData/richValueRel.xml", "xl/richData/rdRichValueWebImage.xml"}) {
    service.picture_calls = 0;
    const auto listed =
        grparse::collect_calamine_document(server.channel(), package({"xl/workbook.xml", part}));
    require(service.picture_calls == 1 && listed.document.pictures_size() == 1,
            std::string("read for ") + part);
  }
  service.picture_calls = 0;
  service.format = calaminev1::WORKBOOK_FORMAT_XLS;
  static_cast<void>(grparse::collect_calamine_document(server.channel(), "bytes"));
  require(service.picture_calls == 0, "another format knows no pictures inside cells");
}

// Some writers give a floating picture no name. calamine lists those first, so
// the cell's own picture is the last one.
void verify_an_unnamed_floating_picture_does_not_take_the_cell() {
  CellPictureCalamineService service;
  service.pictures = {{.data = "floating"}, {.data = "in the cell"}};
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.document.pictures_size() == 1 && outcome.document.tables(0).children_size() == 1,
          "the cell holds one picture");
  require(outcome.document.pictures(0).image().data() == "in the cell", "its own");
  // One that comes before the floating ones end floats too, whatever it is over.
  for (const std::vector<FakePicture>& pictures :
       {std::vector<FakePicture>{{.column = 1}, {.column = 2, .name = "Picture 1"}},
        std::vector<FakePicture>{{.column = 1}, {.column = 2}, {.column = 0}}}) {
    service.pictures = pictures;
    const auto over = grparse::collect_calamine_document(server.channel(), "bytes");
    require(over.document.pictures_size() == 0 && over.warnings.empty() &&
                cell(over.document, 0, 1).text() == "#VALUE!" && cell(over.document, 0, 2).text() == "#VALUE!",
            "the errors under floating pictures stay");
  }
}

// A picture goes to the sheet it names, and is hidden with it.
void verify_a_picture_belongs_to_its_sheet() {
  CellPictureCalamineService service;
  service.hidden_second_sheet = true;
  service.pictures = {{.sheet = "Later"}};
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  const docv1::Document& document = outcome.document;
  require(document.pictures_size() == 1 &&
              document.pictures(0).parent().ref() == document.tables(1).self_ref() &&
              document.pictures(0).content_layer() == docv1::CONTENT_LAYER_INVISIBLE,
          "under the hidden sheet's table, hidden");
  require(cell(document, 0, 1).text() == "#VALUE!" && cell(document, 1, 1).has_ref(),
          "the same cell of the other sheet has none");
}

void verify_metafiles_have_a_mimetype() {
  CellPictureCalamineService service;
  service.pictures = {{.column = 1, .data = std::string("\1\0\0\0\x6c\0\0\0", 8), .extension = "emf"},
                      {.column = 2, .data = "\xd7\xcd\xc6\x9a", .extension = "wmf"}};
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.document.pictures(0).image().mimetype() == "image/emf" &&
              outcome.document.pictures(1).image().mimetype() == "image/wmf",
          "a metafile is named by its extension");
}

// One image in very many cells would grow the document past what a response
// can carry, which would cost the cells too.
void verify_the_pictures_have_a_size_limit() {
  CellPictureCalamineService service;
  service.pictures = {{.column = 1, .data = std::string(50U << 20U, 'a')},
                      {.column = 2, .data = std::string(20U << 20U, 'b')}};
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require_lost(outcome, "more than 64 MB");
  require(outcome.document.pictures_size() == 1 && cell(outcome.document, 0, 1).has_ref() &&
              cell(outcome.document, 0, 2).text() == "#VALUE!",
          "the pictures up to the limit stay");
  // The one that a later picture of the cell replaces does not count.
  service.pictures.insert(service.pictures.begin(), {.column = 2, .data = std::string(40U << 20U, 'c')});
  service.pictures[1].data.resize(20U << 20U);
  // B3 has none, or the warning would have nothing to say.
  service.pictures.erase(service.pictures.begin() + 1);
  service.pictures.push_back({.column = 2, .data = std::string(30U << 20U, 'd')});
  const auto replaced = grparse::collect_calamine_document(server.channel(), "bytes");
  require(replaced.warnings.empty() && replaced.document.pictures_size() == 1 && replaced.document.pictures(0).image().data()[0] == 'd', "40 MB, 20 MB and 30 MB for one cell");
  // Past the limit a cell does not keep the picture that floats over it.
  service.pictures = {{.column = 1, .data = "floating"},
                      {.column = 2, .data = "floating"},
                      {.column = 1, .data = std::string(65U << 20U, 'a')}};
  const auto past = grparse::collect_calamine_document(server.channel(), "bytes");
  require_lost(past, "more than 64 MB");
  require(past.document.pictures_size() == 0 && cell(past.document, 0, 1).text() == "#VALUE!" &&
              cell(past.document, 0, 2).text() == "#VALUE!",
          "the cells show their errors again");
}

void verify_calamine_names_lost_cell_pictures() {
  const std::vector<std::pair<Fault, std::string>> cases = {
      {Fault::kPicturesFail, "pictures lost"},
      {Fault::kPictureInBand, "part unreadable"},
      {Fault::kPicturesNoDone, "without its done event"},
  };
  for (const auto& [fault, why] : cases) {
    CellPictureCalamineService service;
    service.fault = fault;
    ServerFixture server(&service);
    const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
    require_lost(outcome, why);
    require(cell(outcome.document, 0, 1).has_ref() &&
                cell(outcome.document, 0, 2).text() == "#VALUE!",
            "the picture that came is kept, the other cell keeps what the file states");
    // With a picture in every cell, one of them can still be a floating one,
    // unless the reader sent all it has: what it lost then floats.
    service.pictures = {{.column = 1}, {.column = 2}};
    const auto filled = grparse::collect_calamine_document(server.channel(), "bytes");
    if (fault == Fault::kPictureInBand) {
      require(filled.document.pictures_size() == 2 && filled.warnings.empty(), "no cell lost its picture");
    } else {
      require_lost(filled, "floats over it");
    }
  }
  CellPictureCalamineService service;
  ServerFixture server(&service);
  // calamine reads a folder of one spelling, and formats it has names for.
  for (const char* image : {"xl/MEDIA/image1.png", "xl\\media\\image1.png", "xl/media/image1.webp"}) {
    require_lost(grparse::collect_calamine_document(
                     server.channel(), package({"xl/richData/richValueRel.xml", image})),
                 "images that the reader does not know");
  }
  service.pictures = {{.column = 1, .data = ""}, {.column = 2}};
  require_lost(grparse::collect_calamine_document(server.channel(), "bytes"), "holds nothing");
}

// A time limit that cuts the pictures short is a partial reading, not a
// plain success, and the pictures leave the request time for the rest.
void verify_a_time_limit_on_the_pictures_is_reported() {
  CellPictureCalamineService service;
  service.fault = Fault::kPicturesStall;
  ServerFixture server(&service);
  const auto start = std::chrono::system_clock::now();
  const auto deadline = start + std::chrono::seconds(4);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes", deadline);
  require_lost(outcome, "time limit", true);
  require(outcome.document.pictures_size() == 0, "no picture came");
  require(service.picture_deadline.load() < deadline - std::chrono::seconds(1),
          "the pictures get half of the time that is left");
  require(std::chrono::system_clock::now() < deadline, "the request still has time");
  // When the cells take all of it, the pictures are not asked for.
  service.fault = Fault::kCellsStall;
  service.picture_calls = 0;
  const auto late = grparse::collect_calamine_document(
      server.channel(), "bytes", std::chrono::system_clock::now() + std::chrono::seconds(1));
  require(late.success && service.picture_calls == 0 && !late.warnings.empty() &&
              late.warnings.back().message.starts_with("no time was left") &&
              late.warnings.back().ran_out_of_time,
          "and that is said");
}

// The caller that leaves is not kept waiting for the pictures.
void verify_the_pictures_stop_with_the_caller() {
  CellPictureCalamineService service;
  service.fault = Fault::kPicturesStall;
  ServerFixture server(&service);
  const auto start = std::chrono::steady_clock::now();
  static_cast<void>(grparse::collect_calamine_document(
      server.channel(), "bytes", grparse::kNoCollectorDeadline,
      [&service] { return service.picture_calls > 0; }));
  require(service.picture_calls == 1, "the pictures were asked for");
  require(std::chrono::steady_clock::now() - start < std::chrono::seconds(30),
          "and given up with the caller");
}

// A failure in a later sheet costs the sheets before it nothing.
void verify_a_failed_sheet_leaves_the_pictures_of_the_others() {
  CellPictureCalamineService service;
  service.fault = Fault::kSecondSheet;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.success && outcome.incomplete_sheets.size() == 1 &&
              outcome.incomplete_sheets[0].name == "Later",
          "the second sheet is not read to its end");
  require(outcome.document.pictures_size() == 1 &&
              cell(outcome.document, 0, 1).ref().ref() == "#/pictures/0",
          "the first sheet's cell has its picture");
}

// The exports that can hold a picture in a cell show it there, once.
void verify_the_exports_show_a_picture_in_its_cell() {
  CellPictureCalamineService service;
  ServerFixture server(&service);
  docv1::Document document =
      grparse::collect_calamine_document(server.channel(), "bytes").document;
  const auto once_in_a_cell = [](const std::string& text, const std::string& picture) {
    const size_t at = text.find(picture);
    if (at == std::string::npos || text.find(picture, at + 1) != std::string::npos) return false;
    const size_t open = text.rfind("<td>", at);
    return open != std::string::npos && text.find("</td>", open) > at;
  };
  const std::string html = grparse::render_html(document);
  require(once_in_a_cell(html, "<figure>"), "HTML has the figure in the cell, got: " + html);
  // In LaTeX the row goes on after the picture: no float, and no comment.
  const std::string latex = grparse::render_latex(document);
  require(latex.contains("apple & [image] & \\#VALUE! \\\\ \\hline"), "LaTeX has the whole row, got: " + latex);
  const std::string doclang = grparse::render_doclang(document);
  require(once_in_a_cell(doclang, "<picture"), "DocLang has the picture in the cell, got: " + doclang);
  // A cell of another reader can have a text beside its picture.
  document.mutable_tables(0)->mutable_data()->mutable_table_cells(1)->set_text("5 < 6");
  for (const std::string& text : {grparse::render_html(document), grparse::render_doclang(document)}) {
    require(once_in_a_cell(text, "5 &lt; 6"), "and the cell's own text, got: " + text);
  }
  require(grparse::render_latex(document).contains("5 < 6 [image] &"), "in LaTeX as well");
}

// The cells are told of whose date is displayed as the second before the one
// the reader rounds it to, and no others.
void verify_dates_that_are_rounded_up_are_named() {
  CellPictureCalamineService service;
  // Whole days, times as typed, a sum of 18 times five minutes, a second and
  // its fractions, a midnight that a sum just misses, and a time that was saved
  // with fewer digits.
  service.dates = {45292, 45292.0625, 45292.06249999994, 45292 + 3900 / 86400.0, 45292 + 1.25 / 86400,
                   45292 + 1.75 / 86400, 45292.99999999994, 45292.2708333333, 0.270833333333333, 0.27083333};
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.rounded_up_dates == grparse::RoundedUpDates{{0, {{2, 5}, {2, 8}, {2, 9}, {2, 12}}}},
          "four dates are displayed cut off");
  require(cell(outcome.document, 0, 5).text() == "2024-01-01 01:30:00" &&
              cell(outcome.document, 0, 9).text() == "2024-01-02 00:00:00",
          "to the moment they mean");
}

// A day of quarter hours added up ends a hair under midnight, and dates are
// displayed with more digits the nearer they are to 1970.
void verify_the_ends_of_a_day_and_older_dates_are_named() {
  CellPictureCalamineService service;
  // 24:00 as 96 quarter hours, the typed 24:00, then 1996-05-18 16:51 and
  // 2024-05-18 16:51, each with fifteen digits and with all of them, and
  // 1970-12-22 08:24, which all of them do not reach.
  service.dates = {0.9999999999999986, 1.0,           35203.7020833333,
                   35203 + 1011 / 1440.0, 45430.7020833333, 45430 + 1011 / 1440.0,
                   25924 + 504 / 1440.0};
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.rounded_up_dates == grparse::RoundedUpDates{{0, {{2, 3}, {2, 5}, {2, 9}}}},
          "the added up midnight, the short date of 1996 and the one of 1970 are displayed cut off");
  require(cell(outcome.document, 0, 5).text() == "1996-05-18 16:51:00", "to the minute it means");

  // A total of 24 hours is displayed as that, a clock's midnight is not.
  CellPictureCalamineService total;
  total.dates = {0.9999999999999986};
  total.dates_are_totals = true;
  ServerFixture total_server(&total);
  require(grparse::collect_calamine_document(total_server.channel(), "bytes").rounded_up_dates.empty(),
          "the total of a day is displayed right");

  // The one of 1970 in the date system that starts in 1904.
  CellPictureCalamineService other;
  other.dates = {24462 + 504 / 1440.0};
  other.dates_from_1904 = true;
  ServerFixture other_server(&other);
  const auto from_1904 = grparse::collect_calamine_document(other_server.channel(), "bytes");
  require(from_1904.rounded_up_dates == grparse::RoundedUpDates{{0, {{2, 3}}}}, "also counted from 1904");
  require(cell(from_1904.document, 0, 3).text() == "1970-12-22 08:24:00", "the same moment");
}

// A cell that a merged area covers is dropped, and the dates after it are still
// told apart.
void verify_a_merged_area_does_not_move_the_dates() {
  CellPictureCalamineService service;
  service.merged = true;
  service.dates = {45292.0625, 45292.06249999994, 45292.125};
  ServerFixture server(&service);
  auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  docv1::Document merged = outcome.document;
  std::string texts;
  for (int index = 2; index < 5; ++index) {
    outcome.document.mutable_tables(0)->mutable_data()->mutable_table_cells(index)->mutable_value()->set_number_format_id(164);
    docv1::TableCell* shown = merged.mutable_tables(0)->mutable_data()->mutable_table_cells(index);
    shown->set_text("shown");
    shown->mutable_value()->set_number_format("hh:mm");
  }
  std::vector<grparse::Warning> warnings;
  grparse::adopt_calamine_cells(outcome.document, outcome.incomplete_sheets, &merged, &warnings,
                                outcome.rounded_up_dates);
  for (int index = 2; index < 5; ++index) texts += cell(merged, 0, index).text() + "|";
  require(texts == "shown|2024-01-01 01:30:00|shown|", "the second date is the cut-off one: " + texts);
}

}  // namespace

int main() {
  return grparse_test::run_test_main("cell_pictures_test", "ok", {
      verify_calamine_puts_pictures_inside_their_cells,
      verify_a_workbook_without_cell_pictures_is_read_once,
      verify_an_unnamed_floating_picture_does_not_take_the_cell,
      verify_a_picture_belongs_to_its_sheet,
      verify_metafiles_have_a_mimetype,
      verify_the_pictures_have_a_size_limit,
      verify_calamine_names_lost_cell_pictures,
      verify_a_time_limit_on_the_pictures_is_reported,
      verify_the_pictures_stop_with_the_caller,
      verify_a_failed_sheet_leaves_the_pictures_of_the_others,
      verify_the_exports_show_a_picture_in_its_cell,
      verify_dates_that_are_rounded_up_are_named,
      verify_the_ends_of_a_day_and_older_dates_are_named,
      verify_a_merged_area_does_not_move_the_dates,
  });
}
