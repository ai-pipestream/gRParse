// StreamProcessDocument's pages: their order, the terminal event, and the
// recognition options and limits a stream is given.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "grparse/document_parser_service.h"
#include "grparse/layout_engine.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"

namespace streaming_service_test {

// The reactor's stream buffer bound must track the configured page window:
// with a wide window, a slow head-of-line page piling up the pages behind it
// is well-behaved backpressure the stream absorbs, never a
// RESOURCE_EXHAUSTED offense.
void verify_wide_page_window_streams_completely() {
  constexpr int kPages = 8;
  grparse::PageScheduler::Options options{
      .document_queue_capacity = 4,
      .render_queue_capacity = 16,
      .inference_queue_capacity = 16,
      .assembly_queue_capacity = 16,
      .render_workers = 4,
      .inference_workers = 4,
      .assembly_workers = 2,
      .page_window = kPages,
  };

  HeadOfLineRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, options,
                                   [pages = kPages](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<WideSource>(pages);
                                   });
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "wide-window test server failed to start");

  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("wide-window");
  source.set_filename("image.png");
  source.set_content_type("image/png");
  source.set_data("in-memory-source");
  source.set_complete(true);
  require(stream->Write(source), "wide-window client could not write source chunk");
  stream->WritesDone();

  std::vector<int> page_numbers;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_page()) page_numbers.push_back(event.page().page_number());
  }
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();

  require(status.ok(), "wide page window stream failed: " + status.error_message());
  require(page_numbers.size() == static_cast<size_t>(kPages), "wide window page count");
  for (int index = 0; index < kPages; ++index) {
    require(page_numbers.at(index) == index + 1, "wide window pages must stay in document order");
  }
}

void verify_ordered_page_stream(TestServer* server) {
  auto client = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  require(stream->Write(chunk(true)), "client could not write source chunk");
  stream->WritesDone();

  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) events.push_back(event);
  const grpc::Status status = stream->Finish();
  require(status.ok(), "stream failed: " + status.error_message());
  require(events.size() == 4, "expected three page events and one final event");

  for (int index = 0; index < 3; ++index) {
    const auto& page = events.at(index).page();
    require(events.at(index).total_pages() == 3, "total page count");
    require(page.page_number() == index + 1, "pages must emit in document order");
    require(page.texts_size() == 1 && page.text_offsets_size() == 1, "page text payload");
    require(page.texts(0).text().base().self_ref() == "#/texts/" + std::to_string(index),
            "stable stream reference");
  }
  require(events.at(0).page().text_offsets(0).utf_start() == 0 &&
              events.at(0).page().text_offsets(0).utf_end() == 3,
          "page one offsets");
  require(events.at(1).page().text_offsets(0).utf_start() == 4 &&
              events.at(1).page().text_offsets(0).utf_end() == 7,
          "page two offsets");
  require(events.at(2).page().text_offsets(0).utf_start() == 8 &&
              events.at(2).page().text_offsets(0).utf_end() == 13,
          "page three offsets");
  require(events.back().has_complete(), "terminal metadata event");
  const auto& complete = events.back().complete();
  require(complete.has_confidence(), "the stream reports the CV pages' confidence");
  require(complete.confidence().pages_size() == 3, "the stream's report has one entry per page");
  for (int page_no = 1; page_no <= 3; ++page_no) {
    require(complete.confidence().pages().contains(page_no) &&
                std::abs(complete.confidence().pages().at(page_no).ocr_score() - 0.95) < 1e-6,
            "streamed page entries are keyed by the emitted page number");
  }
}

void verify_data_after_complete_is_rejected(TestServer* server) {
  auto client = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  require(stream->Write(chunk(true)), "client could not write complete chunk");
  stream->Write(chunk(false));
  stream->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent ignored;
  while (stream->Read(&ignored)) {
  }
  const grpc::Status status = stream->Finish();
  require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "data after complete should be INVALID_ARGUMENT");
}

void verify_deadline_cancels_scheduler_work() {
  TestServer server(200ms);
  auto client = server.stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 100ms);
  auto stream = client->StreamProcessDocument(&context);
  require(stream->Write(chunk(true)), "deadline client could not write source chunk");
  stream->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent ignored;
  while (stream->Read(&ignored)) {
  }
  const grpc::Status status = stream->Finish();
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED ||
              status.error_code() == grpc::StatusCode::CANCELLED,
          "deadline should cancel the stream");
  for (int attempt = 0; attempt < 100 && server.metrics().pages_cancelled == 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(server.metrics().pages_cancelled > 0, "deadline did not cancel queued page work");
}

namespace {

// A weak embedded layer over a renderable page: selective recognition would
// merge, recognition off keeps the native line alone, and forced recognition
// replaces it with the recognizer's text.
class WeakDigitalSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 3; }

  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    static const std::vector<std::string> text{"", "native-one", "native-two", "native-three"};
    grparse::OcrPage page{100, 200,
                          {{text.at(page_number), {{1, 30}, {20, 30}, {20, 40}, {1, 40}},
                            std::nullopt, grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = false;
    return page;
  }

  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

pipestream::parse::v1::DocumentChunk recognition_chunk(const std::string& data, bool complete) {
  pipestream::parse::v1::DocumentChunk value;
  value.set_document_id("recognition-stream");
  value.set_filename("image.png");
  value.set_content_type("image/png");
  value.set_data(data);
  value.set_complete(complete);
  return value;
}

// A weak embedded layer whose source, like a PDF backend that skipped part
// of the page, has a typed warning about its read of every page.
class WarnedDigitalSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 2; }

  std::optional<grparse::OcrPage> extract_digital_page(int page_number) const override {
    grparse::OcrPage page{100, 200,
                          {{"native-" + std::to_string(page_number),
                            {{1, 30}, {20, 30}, {20, 40}, {1, 40}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    return page;
  }

  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }

  std::vector<grparse::Warning> page_warnings(int page_number) const override {
    return {grparse::Warning(docv1::WARNING_CODE_BACKEND_CONTENT_SKIPPED,
                             "PDF backend skipped content on page " + std::to_string(page_number))
                .on_page(page_number)};
  }
};

}  // namespace

// What a page's source says about its read of the page reaches the stream's
// caller on the complete event, typed and with its page: the streamed pages
// have no warning slot of their own.
void verify_stream_carries_source_warnings_typed() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<WarnedDigitalSource>();
      });
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "source-warning test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  const StreamRun run = run_chunks(client.get(), {recognition_chunk("in-memory-source", true)});
  require(run.status.ok(), "warned stream failed: " + run.status.error_message());
  require(!run.events.empty() && run.events.back().has_complete(),
          "the warned stream closes with the complete event");
  const auto& complete = run.events.back().complete();
  for (int page_number = 1; page_number <= 2; ++page_number) {
    const bool carried =
        std::ranges::any_of(complete.typed_warnings(), [&](const docv1::CollectorWarning& warning) {
          return warning.code() == docv1::WARNING_CODE_BACKEND_CONTENT_SKIPPED &&
                 warning.has_page_no() && warning.page_no() == page_number;
        });
    require(carried, "the complete event carries page " + std::to_string(page_number) +
                         "'s source warning, typed and on its page");
  }
  server->Shutdown();
}

namespace {

// One raster page holding a four-row table: a header row, a body row, and
// two more body rows the structure model below never reaches.
class LongTableSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  cv::Mat render_page(int page_number) const override {
    return cv::Mat(500, 700, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

class LongTableRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override {
    const auto word = [](std::string text, int left, int top, int width) {
      return grparse::OcrLine{std::move(text),
                              {{left, top}, {left + width, top}, {left + width, top + 20},
                               {left, top + 20}},
                              0.95F};
    };
    return {700, 500,
            {word("Model", 100, 100, 60), word("MSE", 300, 100, 40), word("MAE", 440, 100, 40),
             word("ETT", 100, 140, 40), word("0.429", 290, 140, 50), word("0.421", 430, 140, 50),
             word("ECL", 100, 180, 40), word("0.154", 300, 180, 50), word("0.153", 440, 180, 50),
             word("Avg", 100, 220, 40), word("0.240", 300, 220, 50), word("0.241", 445, 220, 50)}};
  }
};

class LongTableDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    return {grparse::LayoutRegion{"table", 0.9F, 80, 80, 600, 400}};
  }
};

// The structure model's answer for that table, in crop coordinates: the
// header row and the first body row. `truncated` is what the engine sets
// when its decode used every step without reaching eos.
class TwoRowStructurer final : public grparse::TableStructurer {
 public:
  explicit TwoRowStructurer(bool truncated) : truncated_(truncated) {}
  grparse::TableStructure recognize(const cv::Mat&) override {
    grparse::TableStructure structure;
    structure.rows = 2;
    structure.cols = 3;
    structure.score = 0.9F;
    structure.cells = {{0, 0, 1, 1, true, 10, 15, 120, 45},   {0, 1, 1, 1, true, 200, 15, 300, 45},
                       {0, 2, 1, 1, true, 340, 15, 440, 45},  {1, 0, 1, 1, false, 10, 55, 120, 85},
                       {1, 1, 1, 1, false, 160, 55, 220, 85}, {1, 2, 1, 1, false, 300, 55, 360, 85}};
    structure.truncated = truncated_;
    return structure;
  }

 private:
  bool truncated_;
};

struct LongTableRun {
  docv1::TableItem table;
  pipestream::parse::v1::DocumentComplete complete;
};

LongTableRun stream_long_table(bool truncated) {
  LongTableRecognizer recognizer;
  LongTableDetector detector;
  TwoRowStructurer structurer(truncated);
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<LongTableSource>();
      },
      &detector, &structurer);
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "long-table test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  const StreamRun run = run_chunks(client.get(), {recognition_chunk("in-memory-source", true)});
  server->Shutdown();
  require(run.status.ok(), "long-table stream failed: " + run.status.error_message());
  require(!run.events.empty() && run.events.back().has_complete(),
          "the long-table stream closes with the complete event");
  LongTableRun out;
  out.complete = run.events.back().complete();
  for (const auto& event : run.events) {
    if (event.has_page() && event.page().tables_size() == 1) out.table = event.page().tables(0);
  }
  return out;
}

}  // namespace

// A table longer than the structure model's decode: the model's cells stop
// part way down and the rows under them are placed from line geometry. The
// caller must be told so, typed, by page and by table: the item alone reads
// like a complete decode. A decode that reached its end says nothing.
void verify_a_cut_off_table_structure_decode_reaches_the_caller_typed() {
  const LongTableRun cut = stream_long_table(/*truncated=*/true);
  require(cut.table.self_ref() == "#/tables/0" && cut.table.data().num_rows() == 4,
          "the cut-off table is extended from its lines to four rows: " +
              std::to_string(cut.table.data().num_rows()));
  std::vector<docv1::CollectorWarning> found;
  for (const docv1::CollectorWarning& warning : cut.complete.typed_warnings()) {
    if (warning.code() == docv1::WARNING_CODE_TABLE_STRUCTURE_TRUNCATED) found.push_back(warning);
  }
  require(found.size() == 1,
          "the cut-off decode is one typed warning on the complete event: " +
              std::to_string(found.size()) + " of " +
              std::to_string(cut.complete.typed_warnings_size()) + " typed warnings");
  require(found[0].has_page_no() && found[0].page_no() == 1 && found[0].has_item_ref() &&
              found[0].item_ref() == "#/tables/0" && found[0].source().collector() == "grparse-cv",
          "the warning names its page and the table item: " + found[0].ShortDebugString());
  require(std::ranges::find(cut.complete.warnings(), found[0].message()) !=
              cut.complete.warnings().end(),
          "the same words ride the string list");
  require(cut.table.source_size() == 2 &&
              cut.table.source(0).collector().model() == "slanet-plus" &&
              cut.table.source(1).collector().model() == "geometry",
          "the table names both producers of its cells: " +
              std::to_string(cut.table.source_size()) + " sources");

  const LongTableRun whole = stream_long_table(/*truncated=*/false);
  require(whole.table.data().num_rows() == 2 && whole.table.source_size() == 1 &&
              whole.table.source(0).collector().model() == "slanet-plus",
          "a decode that reached its end stands as the model gave it");
  for (const docv1::CollectorWarning& warning : whole.complete.typed_warnings()) {
    require(warning.code() != docv1::WARNING_CODE_TABLE_STRUCTURE_TRUNCATED,
            "a decode that reached its end raises no cut-off warning");
  }
}

// The streaming chunk fields do_ocr, force_ocr, and render_scale resolve from
// the first chunk that sets each one, steer the CV leg exactly like the unary
// options, and fail the stream by name when invalid.
void verify_stream_resolves_recognition_options() {
  FakeRecognizer recognizer;
  std::atomic<double> factory_dpi{0.0};
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [&factory_dpi](std::shared_ptr<const std::string>, bool, double render_dpi, const std::string&) {
        factory_dpi.store(render_dpi);
        return std::make_shared<WeakDigitalSource>();
      });
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "recognition test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  // force_ocr on the first chunk: every page is recognized and the native
  // lines are gone from the delivered text.
  {
    auto first = recognition_chunk("in-memory", false);
    first.set_force_ocr(true);
    const StreamRun run =
        run_chunks(client.get(), {first, recognition_chunk("-source", true)});
    require(run.status.ok(), "forced stream failed: " + run.status.error_message());
    require(run.events.size() == 4 && run.events.back().has_complete(),
            "forced stream event count");
    require(recognizer.calls.load() == 3, "forced stream must recognize every page");
    for (int index = 0; index < 3; ++index) {
      const auto& page = run.events.at(index).page();
      require(page.texts_size() == 1 &&
                  !page.texts(0).text().base().text().starts_with("native-"),
              "forced stream text must come from recognition, not the embedded layer");
    }
  }

  // do_ocr false, set on a later chunk: the first chunk that sets a field
  // wins wherever it sits, and only the embedded layer is delivered.
  {
    const int calls_before = recognizer.calls.load();
    auto last = recognition_chunk("-source", true);
    last.set_do_ocr(false);
    const StreamRun run =
        run_chunks(client.get(), {recognition_chunk("in-memory", false), last});
    require(run.status.ok(), "recognition-off stream failed: " + run.status.error_message());
    require(recognizer.calls.load() == calls_before,
            "recognition-off stream must not invoke the recognizer");
    static const std::vector<std::string> native{"native-one", "native-two", "native-three"};
    for (int index = 0; index < 3; ++index) {
      const auto& page = run.events.at(index).page();
      require(page.texts_size() == 1 &&
                  page.texts(0).text().base().text() == native.at(index),
              "recognition-off stream must deliver the embedded layer alone");
    }
  }

  // render_scale resolves to multiples of 72 DPI at the source factory.
  {
    auto first = recognition_chunk("in-memory-source", true);
    first.set_render_scale(3.0);
    const StreamRun run = run_chunks(client.get(), {first});
    require(run.status.ok(), "scaled stream failed: " + run.status.error_message());
    require(factory_dpi.load() == 216.0,
            "the streamed render_scale must reach the source factory as DPI");
  }

  // Invalid values fail the stream by name, the contradiction even when its
  // halves arrive on different chunks.
  {
    auto first = recognition_chunk("in-memory-source", true);
    first.set_render_scale(9.0);
    const StreamRun run = run_chunks(client.get(), {first});
    require(run.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                run.status.error_message().contains("render_scale"),
            "an out-of-range streamed render_scale must be rejected by name: " +
                run.status.error_message());
  }
  {
    auto first = recognition_chunk("in-memory", false);
    first.set_do_ocr(false);
    auto last = recognition_chunk("-source", true);
    last.set_force_ocr(true);
    const StreamRun run = run_chunks(client.get(), {first, last});
    require(run.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                run.status.error_message().contains("do_ocr") &&
                run.status.error_message().contains("force_ocr"),
            "a cross-chunk mode contradiction must be rejected by name: " +
                run.status.error_message());
  }

  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

namespace {

// One text-layer PDF page with a chart on it. The embedded layer settles
// the page, so recognition reads only the chart, which the detector below
// finds as a picture.
class ChartPdfSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    grparse::OcrPage page{200, 200,
                          {{"Quarterly results", {{4, 4}, {120, 4}, {120, 16}, {4, 16}}, std::nullopt,
                            grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    return page;
  }
  cv::Mat render_page(int) const override { return cv::Mat(200, 200, CV_8UC3, cv::Scalar(255)); }
};

// The same PDF opened a second time at the OCR image DPI: the render the
// chart was to be read from, which the backend either gives or refuses.
class SharperChartPdfSource final : public grparse::PageSource {
 public:
  explicit SharperChartPdfSource(bool fails) : fails_(fails) {}
  int page_count() const override { return 1; }
  cv::Mat render_page(int) const override {
    if (fails_) throw std::runtime_error("render refused at 300 DPI");
    return cv::Mat(300, 300, CV_8UC3, cv::Scalar(255));
  }

 private:
  bool fails_;
};

class ChartDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat&) override {
    return {grparse::LayoutRegion{"picture", 0.9F, 20, 40, 120, 140}};
  }
};

class ChartLabelRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    return {image.cols, image.rows, {{"Revenue", {{6, 6}, {40, 6}, {40, 16}, {6, 16}}, 0.9F}}};
  }
};

pipestream::parse::v1::DocumentComplete stream_chart_pdf(bool sharper_render_fails) {
  ChartLabelRecognizer recognizer;
  ChartDetector detector;
  grparse::PageScheduler::Options options{2, 3, 2, 3, 2, 2, 2};
  options.ocr_image_dpi = 300.0;
  grparse::PageScheduler scheduler(
      recognizer, options,
      [sharper_render_fails](std::shared_ptr<const std::string>, bool, double render_dpi,
                             const std::string&) -> std::shared_ptr<grparse::PageSource> {
        if (render_dpi > grparse::kDefaultRenderDpi) {
          return std::make_shared<SharperChartPdfSource>(sharper_render_fails);
        }
        return std::make_shared<ChartPdfSource>();
      },
      &detector);
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "chart test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("chart-stream");
  source.set_filename("chart.pdf");
  source.set_content_type("application/pdf");
  source.set_data("%PDF-chart-fixture");
  source.set_complete(true);
  const StreamRun run = run_chunks(client.get(), {source});
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(run.status.ok(), "chart stream failed: " + run.status.error_message());
  require(run.events.size() == 2 && run.events.front().has_page() &&
              run.events.front().page().pictures_size() == 1 &&
              run.events.front().page().pictures(0).self_ref() == "#/pictures/0" &&
              run.events.back().has_complete(),
          "the chart stream is one page with its picture, then the complete event");
  return run.events.back().complete();
}

}  // namespace

// The chart on a text-layer PDF page is read from a sharper render of the
// page. When the backend refuses that render the chart is still read, from
// the page raster, and nothing about the picture item shows it. The caller
// must be told, typed, by page and by picture; a render that worked says
// nothing.
void verify_a_failed_sharper_picture_render_reaches_the_caller_typed() {
  const pipestream::parse::v1::DocumentComplete failed =
      stream_chart_pdf(/*sharper_render_fails=*/true);
  std::vector<docv1::CollectorWarning> found;
  for (const docv1::CollectorWarning& warning : failed.typed_warnings()) {
    if (warning.code() == docv1::WARNING_CODE_PICTURE_OCR_AT_PAGE_RESOLUTION) found.push_back(warning);
  }
  require(found.size() == 1,
          "the failed sharper render is one typed warning on the complete event: " +
              std::to_string(found.size()) + " of " + std::to_string(failed.typed_warnings_size()) +
              " typed warnings");
  require(found[0].has_page_no() && found[0].page_no() == 1 && found[0].has_item_ref() &&
              found[0].item_ref() == "#/pictures/0" &&
              found[0].source().collector() == "grparse-cv",
          "the warning names its page and the picture item: " + found[0].ShortDebugString());
  require(found[0].message().contains("render refused at 300 DPI"),
          "its words carry the backend's reason: " + found[0].message());
  require(std::ranges::find(failed.warnings(), found[0].message()) != failed.warnings().end(),
          "the same words ride the string list");

  const pipestream::parse::v1::DocumentComplete sharp =
      stream_chart_pdf(/*sharper_render_fails=*/false);
  for (const docv1::CollectorWarning& warning : sharp.typed_warnings()) {
    require(warning.code() != docv1::WARNING_CODE_PICTURE_OCR_AT_PAGE_RESOLUTION,
            "a sharper render that worked raises no warning: " + warning.message());
  }
}

// Collector values validate like the unary options do.
void verify_stream_rejects_invalid_collectors(TestServer* server) {
  auto client = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  auto source = chunk(true);
  source.add_collectors(static_cast<pipestream::parse::v1::Collector>(999));
  require(stream->Write(source), "client could not write source chunk");
  stream->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent ignored;
  while (stream->Read(&ignored)) {
  }
  const grpc::Status status = stream->Finish();
  require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              status.error_message().contains("999"),
          "an unknown collector value is INVALID_ARGUMENT naming it: " + status.error_message());
}

// StreamProcessDocument honours options.document_timeout the same way.
void verify_stream_document_timeout_bounds_the_cv_leg() {
  TestServer server(2500ms);
  auto client = server.stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = client->StreamProcessDocument(&context);
  auto source = chunk(true);
  source.mutable_options()->set_document_timeout(1);
  require(stream->Write(source), "timeout stream client could not write the source chunk");
  stream->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent ignored;
  while (stream->Read(&ignored)) {
  }
  const grpc::Status status = stream->Finish();
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
          "stream document_timeout must stop the CV leg: " + status.error_message());
}

namespace {

class FivePageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 5; }
  std::optional<grparse::OcrPage> extract_digital_page(int) const override { return std::nullopt; }
  cv::Mat render_page(int page_number) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(page_number)).clone();
  }
};

class FivePageRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    const int page = image.at<unsigned char>(0, 0);
    return {100, 200, {{"page-" + std::to_string(page), {{1, 2}, {20, 2}, {20, 12}, {1, 12}}, 0.95F}}};
  }
};

}  // namespace

void verify_stream_page_range_emits_original_numbers() {
  FivePageRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<FivePageSource>();
      });
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "page_range stream server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  auto source = chunk(true);
  source.mutable_options()->mutable_page_range()->set_start(2);
  source.mutable_options()->mutable_page_range()->set_end(3);
  require(stream->Write(source), "page_range stream client could not write the source chunk");
  stream->WritesDone();
  std::vector<int> pages;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_page()) pages.push_back(event.page().page_number());
  }
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(status.ok(), "page_range stream failed: " + status.error_message());
  require(pages.size() == 2 && pages[0] == 2 && pages[1] == 3,
          "page_range {2,3} emits exactly pages 2 and 3 with their original numbers");
}

void verify_stream_rejects_scalar_and_options_conflicts(TestServer* server) {
  auto client = server->stub();
  const auto rejected = [&](pipestream::parse::v1::DocumentChunk source, const char* first,
                            const char* second) {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    require(stream->Write(source), "conflict stream client could not write the source chunk");
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains(first) && status.error_message().contains(second),
            std::string("conflict must name both ") + first + " and " + second + ": " +
                status.error_message());
  };

  auto dual_ocr = chunk(true);
  dual_ocr.set_do_ocr(false);
  dual_ocr.mutable_options()->set_do_ocr(false);
  rejected(dual_ocr, "do_ocr", "options.do_ocr");

  auto dual_force = chunk(true);
  dual_force.set_force_ocr(true);
  dual_force.mutable_options()->set_force_ocr(true);
  rejected(dual_force, "force_ocr", "options.force_ocr");

  auto dual_scale = chunk(true);
  dual_scale.set_render_scale(2.0);
  dual_scale.mutable_options()->set_render_scale(2.0);
  rejected(dual_scale, "render_scale", "options.render_scale");

  auto dual_collectors = chunk(true);
  dual_collectors.add_collectors(pipestream::parse::v1::COLLECTOR_GRPARSE_CV);
  dual_collectors.mutable_options()->add_collectors(pipestream::parse::v1::COLLECTOR_GRPARSE_CV);
  rejected(dual_collectors, "collectors", "options.collectors");

  auto dual_structure = chunk(true);
  dual_structure.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
  dual_structure.mutable_options()->set_structure_validation(
      pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
  rejected(dual_structure, "structure_validation", "options.structure_validation");

  auto formats = chunk(true);
  formats.mutable_options()->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_MARKDOWN);
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    require(stream->Write(formats), "to_formats stream client could not write the source chunk");
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("to_formats"),
            "non-empty options.to_formats is rejected naming the field: " + status.error_message());
  }

  auto chunking = chunk(true);
  chunking.mutable_options()->set_chunking_preset("hierarchical");
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    require(stream->Write(chunking), "chunking stream client could not write the source chunk");
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("chunking_preset"),
            "options.chunking_preset is rejected naming the field: " + status.error_message());
  }

  auto hierarchical = chunk(true);
  hierarchical.mutable_options()->mutable_hierarchical_chunking();
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    require(stream->Write(hierarchical),
            "hierarchical_chunking stream client could not write the source chunk");
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("hierarchical_chunking"),
            "options.hierarchical_chunking is rejected naming the field: " +
                status.error_message());
  }
}

}  // namespace streaming_service_test
