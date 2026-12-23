// The repair event: the streamed pages plus it rebuild the unary Document,
// whatever the worker counts.

#include "cases.h"
#include "pdf.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>
#include <google/protobuf/util/message_differencer.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_assembly.h"
#include "grparse/document_parser_service.h"
#include "grparse/document_render.h"
#include "grparse/layout_engine.h"
#include "grparse/page_scheduler.h"
#include "grparse/stream_delta.h"
#include "grparse/structure_rules.h"
#include "support/check.h"

namespace streaming_service_test {
namespace {

// Streams a three-page text document page by page whose whole-document
// repair has work to do: a running header in the top band of every page,
// and a paragraph the page break splits between pages one and two.
class RepairablePdfInspector final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    bool page_documents = false;
    while (stream->Read(&request)) {
      if (request.has_options()) page_documents = request.options().emit_page_documents();
    }
    pdfv1::ParsePdfResponse event;
    event.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_TEXT_BASED);
    event.mutable_info()->set_page_count(3);
    stream->Write(event);
    docv1::Document whole;
    whole.mutable_body()->set_self_ref("#/body");
    whole.mutable_furniture()->set_self_ref("#/furniture");
    const std::vector<std::vector<std::tuple<std::string, double, double>>> lines{
        {{"ACME REPORT", 20, 40}, {"Minutes of the meeting.", 100, 120},
         {"The committee decided that the", 900, 920}},
        {{"ACME REPORT", 20, 40}, {"budget would be approved.", 100, 120}},
        {{"ACME REPORT", 20, 40}, {"Closing remarks.", 300, 320}}};
    for (const uint32_t page_no : {1U, 2U, 3U}) {
      docv1::Document slice;
      slice.mutable_body()->set_self_ref("#/body");
      slice.mutable_furniture()->set_self_ref("#/furniture");
      std::string markdown;
      for (const auto& [text, top, bottom] : lines.at(page_no - 1)) {
        const std::string self_ref = "#/texts/" + std::to_string(whole.texts_size());
        auto* base = slice.add_texts()->mutable_text()->mutable_base();
        base->set_self_ref(self_ref);
        base->mutable_parent()->set_ref("#/body");
        base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
        base->set_content_layer(docv1::CONTENT_LAYER_BODY);
        base->set_text(text);
        base->add_source()->mutable_collector()->set_collector("pdf");
        auto* prov = base->add_prov();
        prov->set_page_no(static_cast<int>(page_no));
        prov->mutable_bbox()->set_l(60);
        prov->mutable_bbox()->set_t(top);
        prov->mutable_bbox()->set_r(740);
        prov->mutable_bbox()->set_b(bottom);
        prov->mutable_bbox()->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
        slice.mutable_body()->add_children()->set_ref(self_ref);
        *whole.add_texts() = *slice.mutable_texts()->rbegin();
        whole.mutable_body()->add_children()->set_ref(self_ref);
        markdown += text + "\n";
      }
      auto& page = (*slice.mutable_pages())[static_cast<int>(page_no)];
      page.set_page_no(static_cast<int>(page_no));
      page.mutable_size()->set_width(800);
      page.mutable_size()->set_height(1000);
      (*whole.mutable_pages())[static_cast<int>(page_no)] = page;
      event.Clear();
      event.mutable_page()->set_page_no(page_no);
      event.mutable_page()->set_markdown(markdown);
      stream->Write(event);
      if (page_documents) {
        event.Clear();
        event.mutable_page_document()->set_page_no(page_no);
        *event.mutable_page_document()->mutable_document() = std::move(slice);
        stream->Write(event);
      }
    }
    event.Clear();
    *event.mutable_document() = std::move(whole);
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_pages_extracted(3);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// The fields page events plus a repair event rebuild.
docv1::Document rebuilt_part(const docv1::Document& document) {
  docv1::Document part;
  *part.mutable_texts() = document.texts();
  *part.mutable_tables() = document.tables();
  *part.mutable_pictures() = document.pictures();
  *part.mutable_groups() = document.groups();
  *part.mutable_body()->mutable_children() = document.body().children();
  *part.mutable_furniture()->mutable_children() = document.furniture().children();
  *part.mutable_pages() = document.pages();
  return part;
}

}  // namespace

// Pages that streamed before the repair pass ran are not the repaired
// Document: the repair event says what changed (the header demoted on
// every page, the split paragraph rejoined and the texts after it
// renumbered), so a client folding the pages and applying it holds exactly
// the collector document. With slim_collector_documents the collector
// document drops what the pages rebuild and keeps the rest.
void verify_streamed_pages_plus_repair_rebuild_the_document() {
  RepairablePdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  docv1::Document whole;
  for (const bool slim : {false, true}) {
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, slim);
    require(run.status.ok(), "repairable stream failed: " + run.status.error_message());
    require(run.events.size() == 6,
            "three pages, the repair event, the collector document, then complete; got " +
                std::to_string(run.events.size()));
    grparse::PageFold fold;
    for (int index = 0; index < 3; ++index) {
      require(run.events.at(index).has_page(), "the pages stream first");
      fold.fold(run.events.at(index).page());
    }
    const auto& repair = run.events.at(3);
    require(repair.has_repair() &&
                repair.repair().collector() == pipestream::parse::v1::COLLECTOR_PDF,
            "the repair event follows the pages, naming the pdf collector");
    require(!repair.repair().renamed_refs().empty(),
            "the rejoined paragraph's renumbering travels as renames");
    require(repair.repair().text_count() == 6, "one of seven texts was merged away");
    require(repair.repair().texts_size() < 6, "renumbered-only texts are not resent");
    const auto& collector = run.events.at(4);
    require(collector.has_collector_document(), "the collector document follows the repair");
    require(run.events.at(5).has_complete(), "the stream closes with the complete event");
    docv1::Document rebuilt = fold.document();
    require(grparse::apply_repair_delta(repair.repair(), &rebuilt), "the repair event applies");
    if (!slim) {
      whole = collector.collector_document().document();
      require(whole.furniture().children_size() == 3, "the header is furniture on every page");
    } else {
      require(collector.collector_document().document().texts_size() == 0 &&
                  collector.collector_document().document().pages().empty() &&
                  collector.collector_document().document().body().children_size() == 0,
              "a slim collector document drops what the pages rebuild");
    }
    google::protobuf::util::MessageDifferencer differencer;
    std::string report;
    differencer.ReportDifferencesToString(&report);
    require(differencer.Compare(rebuilt_part(rebuilt), rebuilt_part(whole)),
            "pages plus the repair event rebuild the collector document: " + report);
  }
}

namespace {

// ---------------------------------------------------------------------------
// Worker-count invariance. One synthetic 24-page scan whose whole-document
// passes all have work to do: section headers at three heights (levels
// cluster over every page's heights at stream end), a running header in
// the top band of every page (demoted by the repair pass), a paragraph a
// page break splits between pages three and four (rejoined, renumbering
// every text after it), a table spanning pages seven and eight and a list
// running from page twelve onto thirteen. Pixel (0, 0) of each raster is
// its page number, so the recognizer and the detector agree on the page.

constexpr int kInvariancePages = 24;

struct SyntheticPage {
  std::vector<grparse::OcrLine> lines;
  std::vector<grparse::LayoutRegion> regions;
};

SyntheticPage synthetic_page(int page) {
  static const std::vector<std::string> names{
      "",        "alpha",  "bravo",  "charlie", "delta",   "echo",    "foxtrot",
      "golf",    "hotel",  "india",  "juliett", "kilo",    "lima",    "mike",
      "november", "oscar", "papa",   "quebec",  "romeo",   "sierra",  "tango",
      "uniform", "victor", "whiskey", "xray"};
  const std::string& name = names.at(page);
  SyntheticPage out;
  const auto line = [&out](std::string text, int left, int top, int right, int bottom) {
    out.lines.push_back(
        {std::move(text), {{left, top}, {right, top}, {right, bottom}, {left, bottom}}, 0.9F});
  };
  const auto region = [&out](std::string label, int left, int top, int right, int bottom) {
    out.regions.push_back({std::move(label), 0.9F, left, top, right, bottom});
  };
  line("SYNTHETIC REPORT", 40, 20, 260, 40);
  // Pages that open on a continuation carry no heading above it, and page
  // one none at all (a first-page heading is a title candidate).
  const bool continues_from_before = page == 4 || page == 8 || page == 13;
  if (page != 1 && !continues_from_before) {
    const int height = page % 6 == 2 ? 40 : (page % 2 == 0 ? 28 : 20);
    const std::string kind = height == 40 ? "Survey " : (height == 28 ? "Method " : "Detail ");
    region("section_header", 36, 316, 400, 320 + height + 4);
    line(kind + name, 40, 320, 360, 320 + height);
  }
  region("text", 36, 396, 564, 450);
  line("Findings for " + name + " open the page body and", 40, 400, 540, 420);
  line("close it again on a second line.", 40, 425, 500, 445);
  if (page == 3) {
    region("text", 36, 646, 564, 674);
    line("The committee decided that the", 40, 650, 400, 670);
  }
  if (page == 4) {
    region("text", 36, 116, 564, 144);
    line("budget would be approved by the board.", 40, 120, 520, 140);
  }
  // The table: three rows at the foot of page seven, two more at the head
  // of page eight, the same two columns.
  if (page == 7 || page == 8) {
    const int top = page == 7 ? 500 : 120;
    const int rows = page == 7 ? 3 : 2;
    region("table", 36, top - 4, 564, top + rows * 60);
    for (int row = 0; row < rows; ++row) {
      const std::string id = std::to_string(page * 10 + row);
      const int y = top + row * 60;
      line("Metric " + id, 40, y, 240, y + 20);
      line("Value " + id, 320, y, 520, y + 20);
    }
  }
  // The list: three items at the foot of page twelve, two at the head of
  // page thirteen.
  if (page == 12 || page == 13) {
    const int top = page == 12 ? 520 : 120;
    const int items = page == 12 ? 3 : 2;
    for (int item = 0; item < items; ++item) {
      const int y = top + item * 50;
      region("list_item", 36, y - 4, 564, y + 24);
      line("• point " + names.at(page + item) + " of the running list", 40, y, 500, y + 20);
    }
  }
  return out;
}

class SyntheticSource final : public grparse::PageSource {
 public:
  int page_count() const override { return kInvariancePages; }
  cv::Mat render_page(int page_number) const override {
    return cv::Mat(kSyntheticHeight, kSyntheticWidth, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

// page_scheduler_test's jitter: within each run of eight pages the later
// ones finish first, so completion order is never document order.
class JitteredRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    const int page = image.at<unsigned char>(0, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds((8 - page % 8) * 2));
    return {kSyntheticWidth, kSyntheticHeight, synthetic_page(page).lines};
  }
};

class SyntheticDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat& image) override {
    return synthetic_page(image.at<unsigned char>(0, 0)).regions;
  }
};

// TestServer's shape with the scheduler's three worker pools chosen by the
// caller (GRPARSE_RENDER_WORKERS, GRPARSE_PAGE_WORKERS and
// GRPARSE_ASSEMBLY_WORKERS in a deployment).
class WorkerCountServer final {
 public:
  WorkerCountServer(size_t render_workers, size_t inference_workers, size_t assembly_workers)
      : scheduler_(recognizer_,
                   grparse::PageScheduler::Options{
                       .render_workers = render_workers,
                       .inference_workers = inference_workers,
                       .assembly_workers = assembly_workers,
                       .page_window = 8,
                   },
                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                     return std::make_shared<SyntheticSource>();
                   },
                   &detector_),
        parser_service_(scheduler_,
                        std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{})),
        streaming_service_(scheduler_,
                           std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{})) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(&parser_service_);
    builder.RegisterService(&streaming_service_);
    server_ = builder.BuildAndStart();
    if (!server_ || port_ == 0) throw std::runtime_error("worker-count server failed to start");
  }

  ~WorkerCountServer() {
    server_->Shutdown(std::chrono::system_clock::now() + 2s);
    server_->Wait();
  }

  std::unique_ptr<pipestream::parse::v1::ParseStreamingService::Stub> stub() const {
    return pipestream::parse::v1::ParseStreamingService::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(port_), grpc::InsecureChannelCredentials()));
  }

  std::unique_ptr<pipestream::parse::v1::ParseService::Stub> unary_stub() const {
    return pipestream::parse::v1::ParseService::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(port_), grpc::InsecureChannelCredentials()));
  }

  uint64_t folded_page_events() const { return streaming_service_.folded_page_events(); }

 private:
  JitteredRecognizer recognizer_;
  SyntheticDetector detector_;
  grparse::PageScheduler scheduler_;
  grparse::DocumentParserService parser_service_;
  grparse::DocumentStreamingService streaming_service_;
  std::unique_ptr<grpc::Server> server_;
  int port_ = 0;
};

// What a client holds once the stream ends: the page events folded, the
// complete event's heading levels applied, then the repair event.
docv1::Document fold_events(const StreamRun& run, const std::string& label) {
  require(run.status.ok(), label + ": stream failed: " + run.status.error_message());
  require(!run.events.empty() && run.events.back().has_complete(),
          label + ": the stream closes with the complete event");
  grparse::PageFold fold;
  int pages = 0;
  int repairs = 0;
  for (const auto& event : run.events) {
    if (event.has_page()) {
      require(event.page().page_number() == ++pages, label + ": pages stream in document order");
      fold.fold(event.page());
    } else if (event.has_repair()) {
      ++repairs;
    }
  }
  require(pages == kInvariancePages, label + ": every page streams once");
  require(repairs == 1, label + ": one repair event; got " + std::to_string(repairs));
  const auto& complete = run.events.back().complete();
  const std::map<std::string, int32_t> levels(complete.section_header_levels().begin(),
                                              complete.section_header_levels().end());
  docv1::Document rebuilt = fold.document();
  grparse::apply_section_header_levels(levels, &rebuilt);
  for (const auto& event : run.events) {
    if (event.has_repair()) {
      require(grparse::apply_repair_delta(event.repair(), &rebuilt),
              label + ": the repair event applies to the fold");
    }
  }
  return rebuilt;
}

docv1::Document fold_stream(const WorkerCountServer& server, const std::string& label) {
  auto client = server.stub();
  return fold_events(run_chunks(client.get(), {chunk(true)}), label);
}

docv1::Document convert_unary(const WorkerCountServer& server, const std::string& label) {
  auto client = server.unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, unary_request(), &response);
  require(status.ok(), label + ": unary conversion failed: " + status.error_message());
  return response.response().document().doc();
}

// The final_document StreamDocument sends for the unary request, after
// checking the envelopes around it arrive in sequence.
docv1::Document stream_document(const WorkerCountServer& server, const std::string& label) {
  auto client = server.stub();
  const EnvelopeRun run = run_stream_document(client.get(), stream_document_request(unary_request()));
  require(run.status.ok(), label + ": stream failed: " + run.status.error_message());
  require_envelope_order(run, std::nullopt, label);
  require(run.envelopes.size() == 8 && run.envelopes[4].has_final_document(),
          label + ": QUEUED, STARTED, PROCESSING, EXPORTING, final_document, source_outputs, "
                  "source_result, COMPLETED");
  return run.envelopes[4].final_document();
}

// Where two renderings first part, with a little of each side.
std::string first_difference(const std::string& expected, const std::string& actual) {
  const auto mismatch = std::ranges::mismatch(expected, actual);
  const auto at = static_cast<size_t>(mismatch.in1 - expected.begin());
  const size_t from = at > 160 ? at - 160 : 0;
  return std::format("first difference at byte {} of {} vs {}:\n  expected ...{}\n  actual   ...{}",
                     at, expected.size(), actual.size(), expected.substr(from, 320),
                     actual.substr(from, 320));
}

// Proves the synthetic document reaches every whole-document pass the
// comparison is meant to cover, so the identity below is not vacuous.
void require_synthetic_structure(const docv1::Document& document) {
  std::set<int32_t> levels;
  int headers = 0;
  bool rejoined = false;
  for (const auto& text : document.texts()) {
    if (text.has_section_header()) {
      ++headers;
      levels.insert(text.section_header().level());
    }
    if (text.has_text() &&
        text.text().base().text() == "The committee decided that the budget would be approved by the board.") {
      rejoined = true;
    }
  }
  require(headers == kInvariancePages - 4, "one heading on every page that opens fresh");
  require(levels.size() == 3 && !levels.contains(0),
          "three heading heights cluster into three levels; got " + std::to_string(levels.size()));
  require(rejoined, "the paragraph split across pages three and four is rejoined");
  require(document.furniture().children_size() == kInvariancePages,
          "the running header is furniture on every page; got " +
              std::to_string(document.furniture().children_size()));
  std::set<int> table_pages;
  for (const auto& table : document.tables()) {
    for (const auto& prov : table.prov()) table_pages.insert(prov.page_no());
  }
  require(table_pages == std::set<int>{7, 8}, "the table spans pages seven and eight");
  std::set<int> list_pages;
  bool grouped = false;
  for (const auto& group : document.groups()) {
    if (group.label() == docv1::GROUP_LABEL_LIST) grouped = true;
  }
  for (const auto& text : document.texts()) {
    if (!text.has_list_item()) continue;
    for (const auto& prov : text.list_item().base().prov()) list_pages.insert(prov.page_no());
  }
  require(grouped && list_pages == std::set<int>{12, 13},
          "the list runs from page twelve onto thirteen, grouped");
}

}  // namespace

// The scheduler's output must not depend on its worker counts or on the
// order pages finish: three worker configurations, each streamed twice
// against the jittered recognizer, fold to byte-identical canonical JSON,
// and to the unary ConvertSource of the same input. Heading levels
// clustered over every page, the ref cursor that spans the stream and the
// reorder buffer are where an interleaving would show.
void verify_stream_is_invariant_under_worker_counts() {
  struct Workers {
    size_t render;
    size_t inference;
    size_t assembly;
  };
  std::optional<std::string> expected;
  std::string expected_label;
  for (const Workers workers : {Workers{1, 1, 1}, Workers{4, 2, 2}, Workers{2, 4, 1}}) {
    WorkerCountServer server(workers.render, workers.inference, workers.assembly);
    const std::string config = std::format("workers ({},{},{})", workers.render, workers.inference,
                                           workers.assembly);
    for (int attempt = 1; attempt <= 2; ++attempt) {
      const std::string label = std::format("{} run {}", config, attempt);
      const docv1::Document streamed = fold_stream(server, label + " stream");
      if (!expected.has_value()) require_synthetic_structure(streamed);
      const std::string stream_json = grparse::render_canonical_json(rebuilt_part(streamed));
      if (!expected.has_value()) {
        expected = stream_json;
        expected_label = label + " stream";
      }
      require(stream_json == *expected, label + " stream differs from " + expected_label + ": " +
                                            first_difference(*expected, stream_json));
      const std::string unary_json =
          grparse::render_canonical_json(rebuilt_part(convert_unary(server, label + " unary")));
      require(unary_json == *expected, label + " unary differs from " + expected_label + ": " +
                                           first_difference(*expected, unary_json));
      const std::string source_stream_json = grparse::render_canonical_json(
          rebuilt_part(stream_document(server, label + " StreamDocument")));
      require(source_stream_json == *expected,
              label + " StreamDocument differs from " + expected_label + ": " +
                  first_difference(*expected, source_stream_json));
    }
  }
}

// DocumentChunk.repair_delta = false: the client folds no page events, so
// the server keeps no fold of them (the service's fold counter does not
// move), computes and sends no repair event, and says so on the complete
// event. Everything else is the stream the default sends: the same page
// events, the repaired collector document, and the complete event's
// heading levels. Unset or true keeps the repair event and the fold.
void verify_repair_delta_opt_out_keeps_no_fold() {
  using Events = std::vector<pipestream::parse::v1::DocumentStreamEvent>;
  const auto count_repairs = [](const Events& events) {
    return std::ranges::count_if(events, [](const auto& event) { return event.has_repair(); });
  };
  const auto pages_of = [](const Events& events) {
    std::vector<pipestream::parse::v1::PageData> pages;
    for (const auto& event : events) {
      if (event.has_page()) pages.push_back(event.page());
    }
    return pages;
  };
  const auto same_pages = [](const std::vector<pipestream::parse::v1::PageData>& left,
                             const std::vector<pipestream::parse::v1::PageData>& right) {
    if (left.size() != right.size()) return false;
    for (size_t index = 0; index < left.size(); ++index) {
      if (!google::protobuf::util::MessageDifferencer::Equals(left[index], right[index])) {
        return false;
      }
    }
    return true;
  };
  const auto levels_of = [](const pipestream::parse::v1::DocumentComplete& complete) {
    return std::map<std::string, int32_t>(complete.section_header_levels().begin(),
                                          complete.section_header_levels().end());
  };
  {
    // The inspector's streamed fast path, whose pages go out before the
    // repair pass rejoins a paragraph and demotes the running header.
    RepairablePdfInspector inspector;
    PdfInspectorServer inspector_server(&inspector);
    for (const std::optional<bool> wanted : {std::optional<bool>{}, std::optional<bool>{true}}) {
      const std::string label = wanted.has_value() ? "repair_delta = true" : "repair_delta unset";
      const StreamPdfRun run =
          run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false, wanted);
      require(run.status.ok(), label + ": stream failed: " + run.status.error_message());
      require(count_repairs(run.events) == 1, label + ": the repair event is sent");
      require(run.folded_page_events == 3, label + ": the server folds the three streamed pages");
      require(run.events.back().has_complete() &&
                  !run.events.back().complete().repair_delta_omitted(),
              label + ": the complete event reports no omission");
    }
    const StreamPdfRun kept = run_stream_pdf(inspector_server.target());
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false, false);
    require(run.status.ok(), "opted-out stream failed: " + run.status.error_message());
    require(run.events.size() == 5,
            "three pages, the collector document, then complete; got " +
                std::to_string(run.events.size()));
    require(count_repairs(run.events) == 0, "an opted-out stream sends no repair event");
    require(run.folded_page_events == 0, "an opted-out stream keeps no fold of its pages");
    require(same_pages(pages_of(run.events), pages_of(kept.events)),
            "the page events are the ones the default stream sends");
    const auto& collector = run.events.at(3);
    require(collector.has_collector_document() &&
                collector.collector_document().document().furniture().children_size() == 3 &&
                collector.collector_document().document().texts_size() == 6,
            "the collector document is still the repaired one");
    require(run.events.at(4).has_complete() && run.events.at(4).complete().repair_delta_omitted(),
            "the complete event records the requested omission");
  }
  {
    // Pages projected from a finished collector Document build no fold
    // either.
    FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
    PdfInspectorServer inspector_server(&inspector);
    const StreamPdfRun kept = run_stream_pdf(inspector_server.target());
    require(kept.status.ok() && kept.folded_page_events == 2,
            "the default projected stream folds its two pages for the delta");
    const StreamPdfRun run =
        run_stream_pdf(inspector_server.target(), false, "%PDF-in-memory", {}, false, false);
    require(run.status.ok(), "opted-out projected stream failed: " + run.status.error_message());
    require(run.folded_page_events == 0, "an opted-out projected stream folds nothing");
    require(count_repairs(run.events) == 0 && run.events.size() == 4 &&
                run.events.back().has_complete() &&
                run.events.back().complete().repair_delta_omitted(),
            "two pages, the collector document, then the complete event marking the omission");
  }
  {
    // CV pages: the default folds every page and sends what the list
    // grouping and the repair pass changed; the opt-out (resolved from the
    // first chunk that sets it, so a later true does not undo it) keeps
    // neither, while the heading levels still ship.
    WorkerCountServer server(2, 2, 2);
    auto client = server.stub();
    const StreamRun kept = run_chunks(client.get(), {chunk(true)});
    require(kept.status.ok(), "default CV stream failed: " + kept.status.error_message());
    require(count_repairs(kept.events) == 1, "the default CV stream sends its repair event");
    require(server.folded_page_events() == kInvariancePages,
            "the default CV stream folds every page; got " +
                std::to_string(server.folded_page_events()));
    require(!kept.events.empty() && kept.events.back().has_complete() &&
                !kept.events.back().complete().repair_delta_omitted(),
            "the default reports no omission");
    auto first = chunk(false);
    first.set_repair_delta(false);
    auto last = chunk(true);
    last.set_repair_delta(true);
    const StreamRun run = run_chunks(client.get(), {first, last});
    require(run.status.ok(), "opted-out CV stream failed: " + run.status.error_message());
    require(count_repairs(run.events) == 0, "the opted-out CV stream sends no repair event");
    require(server.folded_page_events() == kInvariancePages,
            "the opted-out CV stream folds no page; the counter moved to " +
                std::to_string(server.folded_page_events()));
    require(pages_of(run.events).size() == static_cast<size_t>(kInvariancePages),
            "every CV page still streams");
    require(!run.events.empty() && run.events.back().has_complete(),
            "the opted-out CV stream closes with the complete event");
    const auto& complete = run.events.back().complete();
    require(complete.repair_delta_omitted(), "the complete event records the omission");
    std::set<int32_t> levels;
    for (const auto& [_, level] : complete.section_header_levels()) levels.insert(level);
    require(complete.section_header_levels_size() == kInvariancePages - 4 && levels.size() == 3,
            "the heading levels still ship with the complete event; got " +
                std::to_string(complete.section_header_levels_size()));
    require(levels_of(complete) == levels_of(kept.events.back().complete()),
            "the levels match the default stream's");
  }
}

// The structural rules reach the CV path, whose pages stream with no
// collector Document behind them. The synthetic scan's running header is
// demoted into the furniture tree, which docling-core's rules call
// deprecated, so the same bytes break a rule on both surfaces: REPORT puts
// on the complete event exactly the findings ConvertSource returns (and the
// library computes on the document a client folds from the stream), ENFORCE
// ends the stream with ConvertSource's status, and a rule filter the
// document passes lets it through. repair_delta = false changes none of
// that: the check needs the folded pages, so only the repair event goes.
void verify_structure_validation_reaches_cv_pages() {
  namespace parsev1 = pipestream::parse::v1;
  WorkerCountServer server(2, 2, 2);
  const auto convert = [&server](parsev1::StructureValidation validation,
                                 parsev1::ConvertSourceResponse* response) {
    auto client = server.unary_stub();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 20s);
    parsev1::ConvertSourceRequest request;
    const std::string bytes = chunk(true).data();
    auto* source = request.mutable_request()->add_sources()->mutable_file();
    source->set_filename(chunk(true).filename());
    source->set_base64_string(grparse::encode_base64(bytes.data(), bytes.size()));
    request.mutable_request()->mutable_options()->set_structure_validation(validation);
    return client->ConvertSource(&context, request, response);
  };
  // What ENFORCE says after the surface's own name.
  const auto verdict = [](const grpc::Status& status) {
    const size_t at = status.error_message().find(": the document breaks");
    return at == std::string::npos ? std::string() : status.error_message().substr(at);
  };
  using Findings = google::protobuf::RepeatedPtrField<parsev1::StructureFinding>;
  const auto same_findings = [](const Findings& left, const Findings& right) {
    if (left.size() != right.size()) return false;
    for (int index = 0; index < left.size(); ++index) {
      if (!same_message(left.Get(index), right.Get(index))) return false;
    }
    return true;
  };

  parsev1::ConvertSourceResponse unary_report;
  const grpc::Status reported = convert(parsev1::STRUCTURE_VALIDATION_REPORT, &unary_report);
  require(reported.ok(), "unary REPORT failed: " + reported.error_message());
  const Findings& expected = unary_report.response().structure_findings();
  require(std::ranges::any_of(expected,
                              [](const auto& finding) {
                                return finding.rule() ==
                                       parsev1::STRUCTURE_RULE_DEPRECATED_FURNITURE_TREE;
                              }),
          "the scan's demoted running header breaks the furniture rule on the unary surface");
  parsev1::ConvertSourceResponse unary_enforce;
  const grpc::Status unary_enforced =
      convert(parsev1::STRUCTURE_VALIDATION_ENFORCE, &unary_enforce);
  require(unary_enforced.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
              !verdict(unary_enforced).empty(),
          "unary ENFORCE fails on the same bytes: " + unary_enforced.error_message());

  auto client = server.stub();
  for (const bool repair_delta : {true, false}) {
    const std::string label = repair_delta ? "repair_delta on" : "repair_delta off";
    auto report = chunk(true);
    report.set_structure_validation(parsev1::STRUCTURE_VALIDATION_REPORT);
    if (!repair_delta) report.set_repair_delta(false);
    const StreamRun run = run_chunks(client.get(), {report});
    require(run.status.ok(), label + ": REPORT stream failed: " + run.status.error_message());
    require(!run.events.empty() && run.events.back().has_complete(),
            label + ": the REPORT stream closes with the complete event");
    const Findings& streamed = run.events.back().complete().structure_findings();
    require(same_findings(streamed, expected),
            label + ": the complete event carries the findings ConvertSource returns; got " +
                std::to_string(streamed.size()) + " of " + std::to_string(expected.size()));
    const auto repairs = std::ranges::count_if(
        run.events, [](const auto& event) { return event.has_repair(); });
    require(repairs == (repair_delta ? 1 : 0), label + ": the repair event follows repair_delta");
    if (repair_delta) {
      require(wire_findings(streamed) == local_findings(fold_events(run, label)),
              "the findings are those of the document the stream folds to");
    }

    auto enforce = chunk(true);
    enforce.set_structure_validation(parsev1::STRUCTURE_VALIDATION_ENFORCE);
    if (!repair_delta) enforce.set_repair_delta(false);
    const StreamRun enforced = run_chunks(client.get(), {enforce});
    require(enforced.status.error_code() == grpc::StatusCode::FAILED_PRECONDITION,
            label + ": ENFORCE fails the stream FAILED_PRECONDITION; got code " +
                std::to_string(enforced.status.error_code()) + " " +
                enforced.status.error_message());
    require(enforced.status.error_message().starts_with("StreamProcessDocument: ") &&
                verdict(enforced.status) == verdict(unary_enforced),
            label + ": the stream's status lists what ConvertSource's does: " +
                enforced.status.error_message());
    require(std::ranges::none_of(enforced.events,
                                 [](const auto& event) { return event.has_complete(); }),
            label + ": a failed check sends no complete event");

    // A rule the document does not break: ENFORCE has nothing to refuse.
    auto filtered = chunk(true);
    filtered.set_structure_validation(parsev1::STRUCTURE_VALIDATION_ENFORCE);
    filtered.add_structure_validation_rules(parsev1::STRUCTURE_RULE_PARENT_MISSING);
    if (!repair_delta) filtered.set_repair_delta(false);
    const StreamRun passed = run_chunks(client.get(), {filtered});
    require(passed.status.ok() && !passed.events.empty() && passed.events.back().has_complete() &&
                passed.events.back().complete().structure_findings().empty(),
            label + ": ENFORCE on a rule the document keeps passes: " +
                passed.status.error_message());
  }
}

}  // namespace streaming_service_test
