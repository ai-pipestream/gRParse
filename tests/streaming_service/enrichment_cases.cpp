// The enrichment leg on both surfaces, and what a caller is told when it is
// missing, fails or runs out of time.

#include "cases.h"
#include "pdf.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/imgcodecs.hpp>

#include "ai/pipestream/enrich/v1/enrich_service.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "grparse/stream_delta.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"

namespace streaming_service_test {

// Formula enrichment rewrites formula items, and the inspector's text-layer
// Document has none: a request for it takes the text-based document through
// layout instead of handing back the fold unchanged.
void verify_pdf_formula_enrichment_leaves_a_fold_without_formulas() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                                        {}, false, /*formula_enrichment=*/true);
  require(run.status.ok(), "formula-enrichment parse failed: " + run.status.error_message());
  const auto& document = run.response.response().document().doc();
  require(document.texts_size() > 0, "the layout path produced the document");
  for (const auto& item : document.texts()) {
    require(item.text().base().text() != "from pdf inspector",
            "a fold without formula items is not the parse result of a formula-enrichment request");
  }
}

namespace {

// A one-page text PDF whose fold holds a formula with a box on a sized
// page: the shape the enrich leg crops out of the rendered page.
class FormulaPdfInspector final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    pdfv1::ParsePdfResponse event;
    event.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_TEXT_BASED);
    event.mutable_info()->set_page_count(1);
    stream->Write(event);
    docv1::Document document;
    document.mutable_body()->set_self_ref("#/body");
    document.mutable_furniture()->set_self_ref("#/furniture");
    auto* text = document.add_texts()->mutable_text()->mutable_base();
    text->set_self_ref("#/texts/0");
    text->mutable_parent()->set_ref("#/body");
    text->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    text->set_text("The energy of a body at rest is given by");
    text->add_prov()->set_page_no(1);
    document.mutable_body()->add_children()->set_ref("#/texts/0");
    auto* formula = document.add_texts()->mutable_formula()->mutable_base();
    formula->set_self_ref("#/texts/1");
    formula->mutable_parent()->set_ref("#/body");
    formula->set_label(docv1::DOC_ITEM_LABEL_FORMULA);
    formula->set_text("E = mc2");
    auto* prov = formula->add_prov();
    prov->set_page_no(1);
    prov->mutable_bbox()->set_l(100);
    prov->mutable_bbox()->set_t(200);
    prov->mutable_bbox()->set_r(300);
    prov->mutable_bbox()->set_b(240);
    prov->mutable_bbox()->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
    document.mutable_body()->add_children()->set_ref("#/texts/1");
    auto& page = (*document.mutable_pages())[1];
    page.set_page_no(1);
    page.mutable_size()->set_width(612);
    page.mutable_size()->set_height(792);
    event.Clear();
    *event.mutable_document() = std::move(document);
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_pages_extracted(1);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// The status and errors of a conversion, for a failed check's message.
std::string said_errors(const pipestream::parse::v1::ConvertDocumentResponse& converted) {
  std::string text = pipestream::parse::v1::ConversionStatus_Name(converted.status());
  for (const auto& error : converted.errors()) text += "; " + error.ShortDebugString();
  return text;
}

}  // namespace

// A request that asks for formula enrichment where no enrich service is
// configured gets its document, as a partial conversion that says what was
// not done; a request that does not ask gets a plain success.
void verify_enrichment_without_a_service_is_partial() {
  FormulaPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun asked = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                                          {}, false, /*formula_enrichment=*/true);
  require(asked.status.ok(), "the document is delivered: " + asked.status.error_message());
  const auto& converted = asked.response.response();
  require(converted.status() == pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS &&
              converted.errors_size() == 1 &&
              converted.errors(0).error_message().contains("GRPARSE_ENRICH_TARGET"),
          "the enrichment that could not run is an error naming the setting: " +
              said_errors(converted));
  const UnaryPdfRun plain = run_unary_pdf(inspector_server.target());
  require(plain.status.ok() && plain.response.response().status() ==
                                   pipestream::parse::v1::CONVERSION_STATUS_SUCCESS,
          "nothing asked for, nothing lost");
}

// Formula enrichment reads each formula from a crop of the rendered page.
// When the PDF cannot be opened for that render the formula still goes to
// the enrich service, with its text alone, so the parse must say that the
// crop was missing: one typed warning from gRParse itself, counting the
// items it stands for. The parse is still OK.
void verify_unary_parse_says_when_enrichment_crops_are_missing() {
  // This backend holds no such document, so the crop session cannot open it.
  grparse_test::ScopedPdfBackend pdf_backend;
  FormulaPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RoutableDigitalSource>();
      });
  grparse::CollectorTargets targets;
  targets.pdf = inspector_server.target();
  // A reachable peer is enough to turn the enrich leg on; this one does not
  // serve it, which the leg reports and the parse survives.
  targets.derender.target = inspector_server.target();
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "enrichment crop test server failed to start");
  auto client = pipestream::parse::v1::ParseService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("formula.pdf");
  const std::string bytes = "%PDF-formula-crop-fixture";
  source->set_base64_string(grparse::encode_base64(bytes.data(), bytes.size()));
  request.mutable_request()->mutable_options()->set_do_formula_enrichment(true);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(status.ok(), "a missing crop must not fail the parse: " + status.error_message());
  const auto& document = response.response().document().doc();
  const auto missing =
      std::ranges::find_if(document.warnings(), [](const docv1::CollectorWarning& warning) {
        return warning.code() == docv1::WARNING_CODE_ENRICHMENT_CROP_MISSING;
      });
  require(missing != document.warnings().end(),
          "the document says the formula was enriched without its crop");
  require(missing->source().collector() == "grparse-cv",
          "gRParse renders the crops, so the warning is its own");
  require(missing->has_count() && missing->count() == 1,
          "the one warning counts the one formula left without a crop");
  require(!missing->has_page_no() && !missing->has_item_ref(),
          "a document that never opened names no page and no item");
}

namespace {

// A small real PNG: the pixels of the chart the enrichment tests send.
std::string chart_png() {
  std::vector<unsigned char> png;
  require(cv::imencode(".png", cv::Mat(8, 8, CV_8UC3, cv::Scalar(40, 90, 200)), png),
          "the chart fixture encodes");
  return std::string(png.begin(), png.end());
}

// The enrichment peer: answers every picture it is sent with one chart
// table, and counts its calls.
class ChartTableEnrichService final : public ai::pipestream::enrich::v1::EnrichService::Service {
 public:
  grpc::Status EnrichDocument(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::enrich::v1::EnrichDocumentResponse,
                               ai::pipestream::enrich::v1::EnrichDocumentRequest>* stream)
      override {
    calls_.fetch_add(1);
    std::vector<std::string> refs;
    ai::pipestream::enrich::v1::EnrichDocumentRequest request;
    while (stream->Read(&request)) {
      if (request.has_image()) refs.push_back(request.image().self_ref());
    }
    ai::pipestream::enrich::v1::EnrichDocumentResponse event;
    event.mutable_started()->set_chart_extractions(static_cast<uint32_t>(refs.size()));
    stream->Write(event);
    for (const std::string& ref : refs) {
      event.Clear();
      auto* annotation = event.mutable_annotation();
      annotation->set_self_ref(ref);
      annotation->set_model("chart-vlm");
      auto* chart = annotation->mutable_chart_table();
      chart->set_title("Revenue by region");
      const char* texts[2][2] = {{"Region", "Q1"}, {"North", "120"}};
      for (int row = 0; row < 2; ++row) {
        for (int column = 0; column < 2; ++column) {
          auto* cell = chart->mutable_table()->add_table_cells();
          cell->set_start_row_offset_idx(row);
          cell->set_end_row_offset_idx(row + 1);
          cell->set_start_col_offset_idx(column);
          cell->set_end_col_offset_idx(column + 1);
          cell->set_row_span(1);
          cell->set_col_span(1);
          cell->set_text(texts[row][column]);
          if (row == 0) cell->set_column_header(true);
        }
      }
      stream->Write(event);
    }
    event.Clear();
    event.mutable_complete()->set_succeeded(static_cast<uint32_t>(refs.size()));
    stream->Write(event);
    return grpc::Status::OK;
  }

  int calls() const { return calls_.load(); }

 private:
  std::atomic<int> calls_{0};
};

class EnrichServer {
 public:
  explicit EnrichServer(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (!server_ || port_ == 0) throw std::runtime_error("fake enrichment peer failed to start");
  }
  ~EnrichServer() {
    if (server_) server_->Shutdown();
  }
  std::string target() const { return "127.0.0.1:" + std::to_string(port_); }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

// The one picture of `document` the enrichment leg gave a chart table, as a
// comparable string of what the leg adds (the meta table and the wire
// annotations); empty when no picture has one.
std::string derendered_chart(const docv1::Document& document) {
  for (const auto& picture : document.pictures()) {
    if (!picture.meta().has_tabular_chart()) continue;
    std::string out = "meta " + picture.meta().tabular_chart().ShortDebugString();
    for (const auto& annotation : picture.annotations()) {
      if (annotation.has_tabular_chart()) {
        out += "\nannotation " + annotation.tabular_chart().ShortDebugString();
      }
    }
    return out;
  }
  return {};
}

}  // namespace

// The enrichment leg on the inspector's fast path: the chart table
// ConvertSource folds into the picture is in the stream's collector
// Document, and a client folding the pages gets it from the repair event.
void verify_streamed_fast_path_runs_the_enrichment_leg() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  inspector.set_chart_picture(chart_png());
  PdfInspectorServer inspector_server(&inspector);
  ChartTableEnrichService enrich;
  EnrichServer enrich_server(&enrich);

  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                                          enrich_server.target());
  require(unary.status.ok(), "enriched unary parse failed: " + unary.status.error_message());
  const std::string expected = derendered_chart(unary.response.response().document().doc());
  require(!expected.empty() && enrich.calls() == 1,
          "the unary Document's chart carries the table the enrichment peer answered");

  const StreamPdfRun stream =
      run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                     std::nullopt, enrich_server.target());
  require(stream.status.ok(), "enriched stream failed: " + stream.status.error_message());
  require_equal(enrich.calls(), 2, "the stream dials the enrichment peer once, as unary does");
  const docv1::Document* whole = nullptr;
  for (const auto& event : stream.events) {
    if (event.has_collector_document()) whole = &event.collector_document().document();
  }
  require(whole != nullptr, "the text PDF's collector Document streams");
  require_equal(derendered_chart(*whole), expected,
                "the collector Document's chart carries the unary Document's table");
  require_equal(derendered_chart(rebuild_streamed_pdf(stream, "enriched fast path")), expected,
                "the folded pages and the repair event rebuild the chart with its table");
  require(omitted_steps(stream.events.back().complete()).empty(),
          "the stream ran the enrichment leg, so it names no step it left out");
}

// The enrichment leg on the CV route: the pages streamed before anything
// whole-document ran, so the chart's table reaches the client in the
// repair event, and it is the table ConvertSource folds in.
void verify_streamed_cv_route_runs_the_enrichment_leg() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  PdfInspectorServer inspector_server(&inspector);
  ChartTableEnrichService enrich;
  EnrichServer enrich_server(&enrich);

  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                                          enrich_server.target(), true);
  require(unary.status.ok(), "enriched unary CV parse failed: " + unary.status.error_message());
  const std::string expected = derendered_chart(unary.response.response().document().doc());
  require(!expected.empty() && enrich.calls() == 1,
          "the unary Document's recognized chart carries the enrichment peer's table");

  const StreamPdfRun stream =
      run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                     std::nullopt, enrich_server.target(), true);
  require(stream.status.ok(), "enriched CV stream failed: " + stream.status.error_message());
  require_equal(enrich.calls(), 2, "the CV stream dials the enrichment peer once");
  bool chart_streamed_bare = false;
  for (const auto& event : stream.events) {
    if (!event.has_page()) continue;
    for (const auto& picture : event.page().pictures()) {
      chart_streamed_bare = chart_streamed_bare || !picture.meta().has_tabular_chart();
    }
  }
  require(chart_streamed_bare, "the chart's page went out before the enrichment leg ran");
  require_equal(derendered_chart(rebuild_streamed_pdf(stream, "enriched CV route")), expected,
                "the repair event brings the chart the table the unary Document has");
  require(omitted_steps(stream.events.back().complete()).empty(),
          "the CV stream ran the enrichment leg");

  // No repair event, no way to deliver the table: the leg is not run for
  // nobody, and the complete event says the step was left out.
  const StreamPdfRun without_delta =
      run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                     /*repair_delta=*/false, enrich_server.target(), true);
  require(without_delta.status.ok(),
          "CV stream without the repair event failed: " + without_delta.status.error_message());
  require_equal(enrich.calls(), 2, "a stream that cannot deliver the table does not ask for it");
  require(omitted_steps(without_delta.events.back().complete()) ==
              std::vector{pipestream::parse::v1::STREAM_OMITTED_STEP_ENRICHMENT},
          "without the repair event the enrichment leg is named as left out");
}

// An enrichment leg that fails is said, in the words and with the code the
// unary Document carries, on the complete event: the step ran, so it is not
// named as left out, and its failure does not pass for a chart without data.
void verify_streamed_enrichment_failure_is_stated() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_MIXED, {2});
  PdfInspectorServer inspector_server(&inspector);
  const std::string nobody = "127.0.0.1:1";

  const UnaryPdfRun unary = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory", {},
                                          nobody, true);
  require(unary.status.ok(), "unary parse with a dead enrichment peer failed: " +
                                 unary.status.error_message());
  std::vector<std::string> expected;
  for (const auto& warning : unary.response.response().document().doc().warnings()) {
    if (warning.message().starts_with("document enrich")) {
      expected.push_back(warning.ShortDebugString());
    }
  }
  require(!expected.empty(), "the unary Document says the enrichment leg failed");
  const auto& converted = unary.response.response();
  require(converted.status() == pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS &&
              converted.errors_size() == 1 &&
              converted.errors(0).error_message().contains("3 item(s) not enriched as asked") &&
              converted.errors(0).category() ==
                  pipestream::parse::v1::FAILURE_CATEGORY_BACKEND_FAILURE,
          "enrichment that did not happen is a partial conversion with its error: " +
              said_errors(converted));

  const StreamPdfRun stream =
      run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                     std::nullopt, nobody, true);
  require(stream.status.ok(), "stream with a dead enrichment peer failed: " +
                                  stream.status.error_message());
  const auto& complete = stream.events.back().complete();
  std::vector<std::string> said;
  for (const auto& warning : complete.typed_warnings()) {
    if (warning.message().starts_with("document enrich")) {
      docv1::CollectorWarning as_unary = warning;
      // The complete event files its warnings under the CV collector, as
      // the unary Document files this leg's.
      said.push_back(as_unary.ShortDebugString());
    }
  }
  require(said == expected,
          "the complete event states the failed enrichment leg as the unary Document does, "
          "got " + std::to_string(said.size()) + " statements for " +
              std::to_string(expected.size()));
  require(complete.collector_failures_size() == 1 &&
              complete.collector_failures(0).collector() ==
                  pipestream::parse::v1::COLLECTOR_GRPARSE_CV &&
              converted.errors(0).error_message().contains(complete.collector_failures(0).error()),
          "the stream reports the same failure, so its parse is partial too");
  require(derendered_chart(rebuild_streamed_pdf(stream, "failed enrichment")).empty(),
          "a failed leg leaves the chart without a table");
  require(omitted_steps(complete).empty(), "a leg that ran and failed is not named as left out");
}

namespace {

// An enrichment peer whose VLM never answers in time: every picture comes
// back as a timeout skip on a stream that ends OK, as grpc-enrich sends it.
class TimedOutEnrichService final : public ai::pipestream::enrich::v1::EnrichService::Service {
 public:
  grpc::Status EnrichDocument(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::enrich::v1::EnrichDocumentResponse,
                               ai::pipestream::enrich::v1::EnrichDocumentRequest>* stream)
      override {
    uint32_t skips = 0;
    ai::pipestream::enrich::v1::EnrichDocumentRequest request;
    ai::pipestream::enrich::v1::EnrichDocumentResponse event;
    while (stream->Read(&request)) {
      if (!request.has_image()) continue;
      event.Clear();
      event.mutable_skipped()->set_self_ref(request.image().self_ref());
      event.mutable_skipped()->set_reason(
          ai::pipestream::enrich::v1::SKIP_REASON_VLM_TIMEOUT);
      event.mutable_skipped()->set_detail("the per-call timeout was 300 s");
      stream->Write(event);
      ++skips;
    }
    event.Clear();
    event.mutable_complete()->set_skipped(skips);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

}  // namespace

// An enrichment that ran out of time fails the request and the stream
// alike, on the inspector's fast path and on the CV route: no response and
// no complete event passes the document off as enriched.
void verify_enrichment_timeout_fails_request_and_stream() {
  TimedOutEnrichService enrich;
  EnrichServer enrich_server(&enrich);
  for (const bool cv_route : {false, true}) {
    FakePdfInspector inspector(cv_route ? pdfv1::PDF_TYPE_MIXED : pdfv1::PDF_TYPE_TEXT_BASED,
                               cv_route ? std::vector<uint32_t>{2} : std::vector<uint32_t>{});
    if (!cv_route) inspector.set_chart_picture(chart_png());
    PdfInspectorServer inspector_server(&inspector);
    const std::string route = cv_route ? "CV route: " : "fast path: ";
    const UnaryPdfRun unary = run_unary_pdf(inspector_server.target(), false, "%PDF-in-memory",
                                            {}, enrich_server.target(), cv_route);
    require(unary.status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED &&
                unary.status.error_message().contains("the per-call timeout was 300 s"),
            route + "the request fails DEADLINE_EXCEEDED naming the limit: " +
                unary.status.error_message());
    const StreamPdfRun stream =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false,
                       std::nullopt, enrich_server.target(), cv_route);
    require(stream.status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
            route + "the stream fails DEADLINE_EXCEEDED: " + stream.status.error_message());
    for (const auto& event : stream.events) {
      require(!event.has_complete(), route + "no complete event follows a timed-out enrichment");
    }
  }
}

}  // namespace streaming_service_test
