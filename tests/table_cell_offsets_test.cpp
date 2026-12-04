// docling-core 7ae50c5 (#887) TableCell offset rules (#514): every offset
// >= 0 and no inverted range, checked when a collector's Document is
// accepted. Cells are built as protobuf, round-tripped on the wire, and the
// coordinator is driven with a collector that returns them.

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/email/v1/email_service.grpc.pb.h"
#include "ai/pipestream/enrich/v1/enrich_service.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/chart_derender.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_collectors.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "grparse/table_cell_offsets.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace emailv1 = ai::pipestream::email::v1;
namespace enrichv1 = ai::pipestream::enrich::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace pdfv1 = ai::pipestream::pdf::v1;

namespace {

using grparse_test::require;
using grparse_test::require_equal;

docv1::Document round_trip(const docv1::Document& document) {
  std::string bytes;
  require(document.SerializeToString(&bytes), "serializes");
  docv1::Document parsed;
  require(parsed.ParseFromString(bytes), "parses back");
  return parsed;
}

docv1::TableCell cell(int start_row, int end_row, int start_col, int end_col) {
  docv1::TableCell out;
  out.set_start_row_offset_idx(start_row);
  out.set_end_row_offset_idx(end_row);
  out.set_start_col_offset_idx(start_col);
  out.set_end_col_offset_idx(end_col);
  out.set_row_span(end_row - start_row);
  out.set_col_span(end_col - start_col);
  out.set_text("x");
  return out;
}

docv1::Document table_document(const docv1::TableCell& one) {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  auto* table = document.add_tables();
  table->set_self_ref("#/tables/0");
  table->mutable_parent()->set_ref("#/body");
  table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
  auto* data = table->mutable_data();
  data->set_num_rows(4);
  data->set_num_cols(4);
  *data->add_table_cells() = cell(0, 1, 0, 1);
  *data->add_table_cells() = one;
  document.mutable_body()->add_children()->set_ref("#/tables/0");
  return document;
}

void verify_valid_cells_pass_and_round_trip() {
  // 0-based, a span, and an empty range (end == start) are all valid.
  for (const auto& one : {cell(0, 1, 0, 1), cell(1, 3, 2, 4), cell(2, 2, 3, 3)}) {
    auto document = table_document(one);
    auto* typed = document.mutable_tables(0)->mutable_data()->mutable_table_cells(1);
    typed->mutable_value()->set_integer(42);
    auto* span = typed->add_spans();
    span->mutable_range()->set_start(0);
    span->mutable_range()->set_end(1);
    typed->set_source_name("B2");
    const auto parsed = round_trip(document);
    require(!grparse::table_cell_offset_error(parsed).has_value(),
            "a valid cell is accepted after the wire");
    const auto& back = parsed.tables(0).data().table_cells(1);
    require(back.start_row_offset_idx() == one.start_row_offset_idx() &&
                back.end_col_offset_idx() == one.end_col_offset_idx() &&
                back.has_value() && back.value().integer() == 42 && back.spans_size() == 1 &&
                back.source_name() == "B2",
            "offsets and the extension fields (CellValue 14, InlineSpan 15, source_name 18) "
            "round-trip");
  }
}

void verify_each_rule_is_rejected_by_path() {
  const struct {
    docv1::TableCell cell;
    std::string expected;
  } cases[] = {
      {cell(-1, 1, 0, 1), "tables[0].data.table_cells[1].start_row_offset_idx (-1) must be >= 0"},
      {cell(0, -1, 0, 1), "tables[0].data.table_cells[1].end_row_offset_idx (-1) must be >= 0"},
      {cell(0, 1, -2, 1), "tables[0].data.table_cells[1].start_col_offset_idx (-2) must be >= 0"},
      {cell(0, 1, 0, -5), "tables[0].data.table_cells[1].end_col_offset_idx (-5) must be >= 0"},
      {cell(3, 1, 0, 1),
       "tables[0].data.table_cells[1].end_row_offset_idx (1) must be >= start_row_offset_idx (3)"},
      {cell(0, 1, 4, 2),
       "tables[0].data.table_cells[1].end_col_offset_idx (2) must be >= start_col_offset_idx (4)"},
  };
  for (const auto& entry : cases) {
    const auto error = grparse::table_cell_offset_error(round_trip(table_document(entry.cell)));
    require(error.has_value(), "rejected: " + entry.expected);
    require_equal(*error, entry.expected, "the rule and its path");
  }
}

void verify_cells_outside_table_cells_are_checked() {
  {
    docv1::Document document = table_document(cell(0, 1, 0, 1));
    *document.mutable_tables(0)->mutable_data()->add_grid()->add_cells() = cell(2, 1, 0, 1);
    const auto error = grparse::table_cell_offset_error(round_trip(document));
    require(error.has_value() && error->starts_with("tables[0].data.grid[0].cells[0]."),
            "a grid cell is checked: " + error.value_or("none"));
  }
  {
    docv1::Document document = table_document(cell(0, 1, 0, 1));
    *document.mutable_tables(0)->mutable_data()->add_unplaced_cells() = cell(0, 0, -1, 0);
    const auto error = grparse::table_cell_offset_error(round_trip(document));
    require(error.has_value() && error->starts_with("tables[0].data.unplaced_cells[0]."),
            "an unplaced cell is checked: " + error.value_or("none"));
  }
  {
    // A default unplaced cell (all offsets 0) is valid, which is how the
    // office fold writes one (arena.cpp).
    docv1::Document document = table_document(cell(0, 1, 0, 1));
    document.mutable_tables(0)->mutable_data()->add_unplaced_cells()->set_text("orphan");
    require(!grparse::table_cell_offset_error(round_trip(document)).has_value(),
            "an unplaced cell with zero offsets is accepted");
  }
}

grparse::CollectorOutcome outcome_of(docv1::Document document) {
  grparse::CollectorOutcome outcome;
  outcome.success = true;
  outcome.document = std::move(document);
  return outcome;
}

void verify_the_coordinator_refuses_a_collector_document() {
  docv1::Document base;
  base.mutable_body()->set_self_ref("#/body");
  std::vector<grparse::PlannedCollector> plan;
  plan.push_back({.id = parsev1::COLLECTOR_LIBREOFFICE,
                  .run = [] { return outcome_of(table_document(cell(0, 2, 3, 1))); }});
  plan.push_back({.id = parsev1::COLLECTOR_MARKUP,
                  .run = [] { return outcome_of(table_document(cell(1, 2, 1, 2))); }});
  const auto result = grparse::run_collectors(std::move(plan), base);
  require_equal(result.succeeded, 1, "the valid collector still merges");
  require(result.failures.size() == 1 &&
              result.failures[0].id == parsev1::COLLECTOR_LIBREOFFICE &&
              result.failures[0].code == grpc::StatusCode::INVALID_ARGUMENT &&
              result.failures[0].error.contains("invalid TableCell") &&
              result.failures[0].error.contains(
                  "end_col_offset_idx (1) must be >= start_col_offset_idx (3)"),
          "the invalid collector document is a typed INVALID_ARGUMENT failure");
  require(result.document.tables_size() == 1 &&
              result.document.tables(0).data().table_cells(1).start_row_offset_idx() == 1,
          "only the valid document's table is in the merge");
}

class FakeEmailCollector final : public emailv1::EmailParseService::Service {
 public:
  explicit FakeEmailCollector(docv1::Document document) : document_(std::move(document)) {}

  grpc::Status ParseEmail(
      grpc::ServerContext* /*context*/,
      grpc::ServerReaderWriter<emailv1::ParseEmailResponse, emailv1::ParseEmailRequest>* stream)
      override {
    emailv1::ParseEmailRequest request;
    while (stream->Read(&request)) {
    }
    emailv1::ParseEmailResponse info;
    info.mutable_email_info()->set_format(emailv1::EMAIL_FORMAT_EML);
    info.mutable_email_info()->set_subject("cells");
    stream->Write(info);

    emailv1::ParseEmailResponse doc_event;
    *doc_event.mutable_document() = document_;
    stream->Write(doc_event);

    emailv1::ParseEmailResponse trailer;
    trailer.mutable_status()->set_state(emailv1::ParseStatus::STATE_OK);
    stream->Write(trailer);
    return grpc::Status::OK;
  }

 private:
  docv1::Document document_;
};

class FakePdfCollector final : public pdfv1::PdfParseService::Service {
 public:
  FakePdfCollector(docv1::Document whole, std::optional<docv1::Document> page_slice = std::nullopt)
      : whole_(std::move(whole)), page_slice_(std::move(page_slice)) {}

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
    page.mutable_page()->set_markdown("| a |\n| --- |\n| x |");
    stream->Write(page);

    if (page_slice_.has_value()) {
      pdfv1::ParsePdfResponse slice;
      slice.mutable_page_document()->set_page_no(1);
      *slice.mutable_page_document()->mutable_document() = *page_slice_;
      stream->Write(slice);
    }

    pdfv1::ParsePdfResponse doc_event;
    *doc_event.mutable_document() = whole_;
    stream->Write(doc_event);

    pdfv1::ParsePdfResponse trailer;
    trailer.mutable_status()->set_pages_extracted(1);
    stream->Write(trailer);
    return grpc::Status::OK;
  }

 private:
  docv1::Document whole_;
  std::optional<docv1::Document> page_slice_;
};

class FakeEnrichPeer final : public enrichv1::EnrichService::Service {
 public:
  explicit FakeEnrichPeer(docv1::TableData table) : table_(std::move(table)) {}

  grpc::Status EnrichDocument(
      grpc::ServerContext* /*context*/,
      grpc::ServerReaderWriter<enrichv1::EnrichDocumentResponse, enrichv1::EnrichDocumentRequest>*
          stream) override {
    enrichv1::EnrichDocumentRequest request;
    while (stream->Read(&request)) {
    }
    enrichv1::EnrichDocumentResponse started;
    started.mutable_started()->set_chart_extractions(1);
    stream->Write(started);

    enrichv1::EnrichDocumentResponse note;
    auto* annotation = note.mutable_annotation();
    annotation->set_self_ref("#/pictures/0");
    annotation->set_model("granite-vision");
    *annotation->mutable_chart_table()->mutable_table() = table_;
    stream->Write(note);

    enrichv1::EnrichDocumentResponse done;
    done.mutable_complete()->set_succeeded(1);
    stream->Write(done);
    return grpc::Status::OK;
  }

 private:
  docv1::TableData table_;
};

class UnusedPageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  cv::Mat render_page(int /*page_number*/) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(0));
  }
};

class UnusedRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& /*image*/) override { return {10, 10, {}}; }
};

struct BoundService {
  std::unique_ptr<grpc::Server> server;
  int port = 0;

  explicit BoundService(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(service);
    server = builder.BuildAndStart();
    if (!server || port == 0) throw std::runtime_error("failed to start fake service");
  }

  ~BoundService() {
    if (server) server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  }

  std::string target() const { return "127.0.0.1:" + std::to_string(port); }
};

void verify_stream_process_document_refuses_invalid_collector_cells() {
  FakeEmailCollector bad_email(table_document(cell(-1, 1, 0, 1)));
  FakePdfCollector good_pdf(table_document(cell(0, 1, 0, 1)));
  BoundService email_server(&bad_email);
  BoundService pdf_server(&good_pdf);

  grparse::CollectorTargets targets;
  targets.email = email_server.target();
  targets.pdf = pdf_server.target();
  UnusedRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<UnusedPageSource>();
      });
  grparse::DocumentStreamingService streaming(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  BoundService stream_server(&streaming);
  auto channel =
      grpc::CreateChannel(stream_server.target(), grpc::InsecureChannelCredentials());
  auto stub = parsev1::ParseStreamingService::NewStub(channel);

  // Sole collector with an invalid TableCell fails the stream INVALID_ARGUMENT.
  {
    grpc::ClientContext ctx;
    auto call = stub->StreamProcessDocument(&ctx);
    parsev1::DocumentChunk chunk;
    chunk.set_document_id("doc-bad");
    chunk.set_filename("bad.eml");
    chunk.set_content_type("message/rfc822");
    chunk.add_collectors(parsev1::COLLECTOR_EMAIL);
    chunk.set_data("From: a@b\r\n\r\nhi");
    chunk.set_complete(true);
    require(call->Write(chunk), "writes chunk");
    call->WritesDone();
    parsev1::DocumentStreamEvent event;
    int collector_docs = 0;
    while (call->Read(&event)) {
      if (event.has_collector_document()) ++collector_docs;
    }
    const grpc::Status status = call->Finish();
    require_equal(collector_docs, 0, "no invalid collector_document is emitted");
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("collector returned an invalid TableCell") &&
                status.error_message().contains(
                    "tables[0].data.table_cells[1].start_row_offset_idx (-1) must be >= 0"),
            "StreamProcessDocument fails INVALID_ARGUMENT naming the invalid cell: " +
                status.error_message());
  }

  // Paired with a valid collector, the stream keeps the valid Document and
  // reports the invalid collector in DocumentComplete.collector_failures.
  {
    grpc::ClientContext ctx;
    auto call = stub->StreamProcessDocument(&ctx);
    parsev1::DocumentChunk chunk;
    chunk.set_document_id("doc-mixed");
    chunk.set_filename("mixed.bin");
    chunk.add_collectors(parsev1::COLLECTOR_EMAIL);
    chunk.add_collectors(parsev1::COLLECTOR_PDF);
    chunk.set_data("%PDF-1.4\n");
    chunk.set_complete(true);
    require(call->Write(chunk), "writes mixed chunk");
    call->WritesDone();
    parsev1::DocumentStreamEvent event;
    std::vector<parsev1::Collector> delivered;
    parsev1::DocumentComplete complete;
    bool saw_complete = false;
    while (call->Read(&event)) {
      if (event.has_collector_document()) {
        delivered.push_back(event.collector_document().collector());
      } else if (event.has_complete()) {
        complete = event.complete();
        saw_complete = true;
      }
    }
    const grpc::Status status = call->Finish();
    require(status.ok() && saw_complete, "surviving collector finishes the stream OK");
    require(delivered.size() == 1 && delivered[0] == parsev1::COLLECTOR_PDF,
            "only the valid PDF collector document is emitted");
    require(complete.collector_failures_size() == 1 &&
                complete.collector_failures(0).collector() == parsev1::COLLECTOR_EMAIL &&
                complete.collector_failures(0).error().contains(
                    "collector returned an invalid TableCell"),
            "the invalid email collector is reported on DocumentComplete");
  }
}

void verify_pdf_fast_path_refuses_invalid_page_slice_cells() {
  docv1::Document valid = table_document(cell(0, 1, 0, 1));
  docv1::Document bad_slice = table_document(cell(2, 1, 0, 1));
  FakePdfCollector bad_pdf(valid, bad_slice);
  BoundService pdf_server(&bad_pdf);
  auto channel = grpc::CreateChannel(pdf_server.target(), grpc::InsecureChannelCredentials());

  int sink_calls = 0;
  const grparse::PdfParseResult parsed = grparse::collect_pdf(
      channel, "%PDF-1.4\n", grparse::kNoCollectorDeadline, std::nullopt, {},
      [&sink_calls](grparse::PdfPageSlice /*slice*/) {
        ++sink_calls;
        return true;
      });
  require_equal(sink_calls, 0, "an invalid page_document slice is never handed to page_sink");
  require_equal(parsed.streamed_pages, 0, "streamed_pages stays 0");
  require(!parsed.outcome.success &&
              parsed.outcome.code == grpc::StatusCode::INVALID_ARGUMENT &&
              parsed.outcome.error.contains(
                  "page_document[1].tables[0].data.table_cells[1].end_row_offset_idx (1) "
                  "must be >= start_row_offset_idx (2)"),
          "collect_pdf convicts the outcome with the slice path: " + parsed.outcome.error);
}

void verify_chart_derender_refuses_invalid_chart_table_cells() {
  static constexpr std::string_view kPng = "\x89PNG\r\n\x1a\nchart";
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  docv1::PictureItem* picture = document.add_pictures();
  picture->set_self_ref("#/pictures/0");
  picture->mutable_parent()->set_ref("#/body");
  picture->set_label(docv1::DOC_ITEM_LABEL_CHART);
  document.mutable_body()->add_children()->set_ref("#/pictures/0");
  picture->mutable_image()->set_mimetype("image/png");
  picture->mutable_image()->set_uri(
      "data:image/png;base64," + grparse::encode_base64(kPng.data(), kPng.size()));

  docv1::TableData bad_table;
  bad_table.set_num_rows(2);
  bad_table.set_num_cols(2);
  *bad_table.add_table_cells() = cell(0, 1, 0, 1);
  *bad_table.add_table_cells() = cell(0, -1, 0, 1);

  enrichv1::ItemAnnotation direct;
  direct.set_self_ref("#/pictures/0");
  direct.set_model("granite-vision");
  *direct.mutable_chart_table()->mutable_table() = bad_table;
  require(!grparse::fold_chart_table(direct, "http://vlm", &document),
          "fold_chart_table refuses an invalid TableCell");
  require(document.pictures(0).annotations_size() == 0 && !document.pictures(0).has_meta(),
          "picture stays untouched after fold_chart_table refusal");

  FakeEnrichPeer enrich_peer(bad_table);
  BoundService enrich_server(&enrich_peer);
  auto channel =
      grpc::CreateChannel(enrich_server.target(), grpc::InsecureChannelCredentials());
  grparse::ChartDerenderOptions options;
  options.target = enrich_server.target();
  options.do_chart_extraction = true;
  const grparse::ChartDerenderReport report = grparse::derender_charts(channel, options, &document);
  require_equal(report.chart_tables, 0, "no invalid chart table folded");
  require_equal(report.annotations_not_applied, 1, "counted as not applied");
  require(document.pictures(0).annotations_size() == 0, "picture still has no tabular_chart");
  require(!report.warnings.empty() &&
              report.warnings[0].code == docv1::WARNING_CODE_ENRICHMENT_NOT_APPLIED &&
              report.warnings[0].message.contains(
                  "table_cells[1].end_row_offset_idx (-1) must be >= 0"),
          "derender_charts emits WARNING_CODE_ENRICHMENT_NOT_APPLIED naming the cell path");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("table-cell-offsets-test", "all checks passed", {
      verify_valid_cells_pass_and_round_trip,
      verify_each_rule_is_rejected_by_path,
      verify_cells_outside_table_cells_are_checked,
      verify_the_coordinator_refuses_a_collector_document,
      verify_stream_process_document_refuses_invalid_collector_cells,
      verify_pdf_fast_path_refuses_invalid_page_slice_cells,
      verify_chart_derender_refuses_invalid_chart_table_cells,
  });
}
