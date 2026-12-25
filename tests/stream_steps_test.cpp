// A stream whose threads meet at an inconvenient moment. Each test stops one
// thread between two steps that belong together (StreamLockProbe::on_step),
// lets the others go on, and looks at what the client gets.

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "grparse/prometheus_metrics.h"
#include "support/check.h"
#include "support/document_builder.h"
#include "support/fake_pdf_backend.h"
#include "support/slow_services.h"

namespace inspectorv1 = ai::pipestream::pdf::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using namespace std::chrono_literals;
using namespace grparse_test;
using grparse::CollectorCallStatus;
using grparse::StreamStep;
using grparse_test::slow::in;
using grparse_test::slow::Served;

namespace {

const std::string kPdf = "%PDF-of-pictures";
constexpr int kPages = 3;

// Pages without a text layer.
class Pictures final : public grparse::PageSource {
 public:
  int page_count() const override { return kPages; }
  std::optional<grparse::OcrPage> extract_digital_page(int) const override { return std::nullopt; }
  cv::Mat render_page(int page_no) const override {
    return cv::Mat(200, 100, CV_8UC1, cv::Scalar(page_no)).clone();
  }
};

class Reader final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override {
    if (on_page) on_page();
    return {100, 200, {{"a line", {{1, 2}, {90, 2}, {90, 12}, {1, 12}}, 0.95F}}};
  }

  std::function<void()> on_page;  // Runs while a page is being read.
};

// What the inspector finds in every file: a line of text, or a group with
// nothing in it, which breaks a rule.
enum class Finds { kText, kEmptyGroup };

class Inspector final : public inspectorv1::PdfParseService::Service {
 public:
  explicit Inspector(Finds finds) : finds_(finds) {}

  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<inspectorv1::ParsePdfResponse, inspectorv1::ParsePdfRequest>*
          stream) override {
    for (inspectorv1::ParsePdfRequest request; stream->Read(&request);) {
    }
    inspectorv1::ParsePdfResponse event;
    event.mutable_info()->set_pdf_type(inspectorv1::PDF_TYPE_TEXT_BASED);
    event.mutable_info()->set_page_count(kPages);
    stream->Write(event);
    *event.mutable_document() = base_document("pictures.pdf");
    if (finds_ == Finds::kText) {
      add_text(event.mutable_document(), "#/body", docv1::BaseTextItem::kText,
               docv1::DOC_ITEM_LABEL_TEXT, "a line");
    } else {
      add_group(event.mutable_document(), "#/body", docv1::GROUP_LABEL_SECTION);
    }
    stream->Write(event);
    event.mutable_status()->set_pages_extracted(kPages);
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  const Finds finds_;
};

// Whether it came about within `patience`.
bool comes_about(const std::function<bool()>& condition, std::chrono::milliseconds patience) {
  const auto end = std::chrono::steady_clock::now() + patience;
  while (!condition()) {
    if (std::chrono::steady_clock::now() >= end) return false;
    std::this_thread::sleep_for(2ms);
  }
  return true;
}

// How many recognitions ended this way since the counters were last reset.
int counted(CollectorCallStatus status) {
  return static_cast<int>(
      grparse::pipeline_telemetry().collector("grparse-cv").status(status));
}

// Asks for the first page only.
parsev1::DocumentChunk first_page() {
  parsev1::DocumentChunk chunk;
  chunk.mutable_options()->mutable_page_range()->set_start(1);
  chunk.mutable_options()->mutable_page_range()->set_end(1);
  return chunk;
}

struct Stream {
  grpc::Status status;
  int pages = 0;
  parsev1::DocumentComplete complete;
};

// gRParse, without a collector unless `targets` names one. A document holds one
// page at a time, so the next page needs the place of the one before.
struct Bench {
  // `on_step` runs on the thread that reaches the step.
  explicit Bench(std::function<void(StreamStep)> on_step, grparse::CollectorTargets targets = {})
      : scheduler(reader, {.page_window = 1},
                  [](std::shared_ptr<const std::string> file, bool, double, const std::string&) {
                    if (*file != kPdf) throw std::runtime_error("there are no pictures in it");
                    return std::make_shared<Pictures>();
                  }),
        streaming(scheduler, std::make_shared<grparse::CollectorEndpoints>(std::move(targets))),
        server(&streaming) {
    auto probe = std::make_shared<grparse::StreamLockProbe>();
    probe->on_step = std::move(on_step);
    streaming.set_stream_lock_probe(std::move(probe));
  }

  using Call = grpc::ClientReaderWriter<parsev1::DocumentChunk, parsev1::DocumentStreamEvent>;

  // Sends the whole file with the options `chunk` holds: the pictures, or the
  // file in `chunk`.
  std::unique_ptr<Call> send(grpc::ClientContext* context, parsev1::DocumentChunk chunk) {
    context->set_deadline(in(20s));
    auto call = parsev1::ParseStreamingService::NewStub(server.channel())
                    ->StreamProcessDocument(context);
    chunk.set_document_id("pictures");
    chunk.set_filename("pictures.pdf");
    chunk.set_content_type("application/pdf");
    if (chunk.data().empty()) chunk.set_data(kPdf);
    chunk.set_complete(true);
    require(call->Write(chunk), "the source could not be written");
    call->WritesDone();
    return call;
  }

  Stream stream(const parsev1::DocumentChunk& chunk = {}) {
    grpc::ClientContext context;
    const auto call = send(&context, chunk);
    Stream stream;
    for (parsev1::DocumentStreamEvent event; call->Read(&event);) {
      if (event.has_page()) pages_read = ++stream.pages;
      if (event.has_complete()) stream.complete = event.complete();
    }
    stream.status = call->Finish();
    return stream;
  }

  std::atomic<int> pages_read = 0;  // By the client of the running stream.
  Reader reader;
  grparse::PageScheduler scheduler;
  grparse::DocumentStreamingService streaming;
  Served server;
};

// A client that goes away as a worker takes its stream up: gRPC destroys the
// call's context, and the worker must not read it any more. That it does not
// shows in the Sanitizer battery only.
void verify_a_call_that_is_over_is_not_read() {
  std::atomic<bool> planning = false;
  std::atomic<bool> over = false;
  Bench bench([&](StreamStep step) {
    if (step != StreamStep::kPlanning) return;
    planning = true;
    comes_about([&over] { return over.load(); }, 10s);
  });
  grpc::ClientContext context;
  const auto call = bench.send(&context, {});
  require(comes_about([&planning] { return planning.load(); }, 5s), "no worker took the stream");
  context.TryCancel();
  require_equal(static_cast<int>(call->Finish().error_code()),
                static_cast<int>(grpc::StatusCode::CANCELLED), "the call is cancelled");
  require(comes_about([&bench] { return bench.streaming.active_streams() == 0; }, 5s),
          "the server did not hear of it");
  std::this_thread::sleep_for(100ms);  // gRPC is done with the call.
  over = true;  // The end of the bench waits for the worker.
}

// The server may end a call itself while pages are being recognized: the
// inspector's Document breaks a rule the request enforces. gRPC destroys the
// call's context then too, and the end of the recognition must not read it.
void verify_recognition_may_end_after_the_call() {
  Inspector inspector(Finds::kEmptyGroup);
  const Served served(&inspector);
  grparse::CollectorTargets targets;
  targets.pdf = served.address();
  std::atomic<bool> over = false;
  {
    Bench bench([&over](StreamStep step) {
      if (step == StreamStep::kRecognized) comes_about([&over] { return over.load(); }, 10s);
    }, targets);
    grparse::reset_pipeline_telemetry();
    parsev1::DocumentChunk both;
    both.add_collectors(parsev1::COLLECTOR_GRPARSE_CV);
    both.add_collectors(parsev1::COLLECTOR_PDF);
    both.set_structure_validation(parsev1::STRUCTURE_VALIDATION_ENFORCE);
    require_equal(static_cast<int>(bench.stream(both).status.error_code()),
                  static_cast<int>(grpc::StatusCode::FAILED_PRECONDITION),
                  "the rule ends the stream");
    std::this_thread::sleep_for(100ms);  // gRPC is done with the call.
    over = true;
  }
  require_equal(counted(CollectorCallStatus::kError), 1, "a recognition cut short is counted");
}

// The client leaves while a thread works on the end of the recognition. The
// call lets go of the stream then, that thread deletes it, and the end of the
// call must not touch it after that. That it does not shows in the Sanitizer
// battery only.
void verify_a_call_lets_go_of_a_stream_in_use() {
  std::atomic<bool> recognized = false;
  std::atomic<bool> let_go = false;
  {
    Bench bench([&](StreamStep step) {
      if (step == StreamStep::kRecognized) {
        recognized = true;
        comes_about([&let_go] { return let_go.load(); }, 10s);
      }
      if (step == StreamStep::kLetGo) {
        let_go = true;
        std::this_thread::sleep_for(200ms);  // The other thread deletes the stream.
      }
    });
    grpc::ClientContext context;
    const auto call = bench.send(&context, first_page());
    require(comes_about([&recognized] { return recognized.load(); }, 5s), "nothing was read");
    context.TryCancel();
    require_equal(static_cast<int>(call->Finish().error_code()),
                  static_cast<int>(grpc::StatusCode::CANCELLED), "the call is cancelled");
    require(comes_about([&let_go] { return let_go.load(); }, 5s),
            "the call did not end before the recognition");
  }
}

// A page can be recognized, sent and read before the thread that submitted the
// document goes on. Its place is free for the next page all the same.
void verify_a_page_quicker_than_its_submission_frees_its_place() {
  std::function<bool()> page_read;
  Bench bench([&page_read](StreamStep step) {
    if (step == StreamStep::kSubmitted) comes_about(page_read, 300ms);
  });
  page_read = [&bench] { return bench.pages_read > 0; };
  const Stream stream = bench.stream();
  require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
  require_equal(stream.pages, kPages, "every page goes out");
}

// The first page waits for what the PDF backend says of the file. The answer
// comes at the moment recognition ends, and the end of the recognition is
// looked at when the page is out, or as it is about to go.
void verify_the_catalog_may_come_as_recognition_ends() {
  for (const bool page_is_out : {true, false}) {
    ScopedPdfBackend pdfs;
    pdfs.backend().add_document(kPdf, std::vector<FakePdfPage>(kPages));
    FakePdfCatalog catalog;
    catalog.meta.emplace().set_title("what the file calls itself");
    pdfs.backend().add_catalog(kPdf, catalog);
    pdfs.backend().hold_parses();
    std::atomic<bool> answered = false;
    std::function<bool()> page_read;
    Bench bench([&](StreamStep step) {
      if (step == StreamStep::kAnswered) {
        answered = true;
        if (!page_is_out) std::this_thread::sleep_for(200ms);
      }
      if (step != StreamStep::kRecognized) return;
      pdfs.backend().release_parses();
      comes_about([&] { return page_is_out ? page_read() : answered.load(); }, 5s);
    });
    page_read = [&bench] { return bench.pages_read > 0; };
    const Stream stream = bench.stream(first_page());
    require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
    require_equal(stream.pages, 1, "the page goes out");
    require_equal(stream.complete.source_meta().title(),
                  std::string("what the file calls itself"), "and the end carries the answer");
  }
}

// A document that cannot be opened is counted as a failed recognition at once.
// The backend may never answer, and the client may not wait for it.
void verify_a_failed_recognition_is_counted_at_once() {
  ScopedPdfBackend pdfs;
  pdfs.backend().hold_parses();
  grparse::reset_pipeline_telemetry();
  {
    Bench bench({});
    parsev1::DocumentChunk empty;
    empty.set_data("%PDF-of-nothing");
    grpc::ClientContext context;
    const auto call = bench.send(&context, empty);
    require(comes_about([] { return counted(CollectorCallStatus::kError) == 1; }, 5s),
            "the failure is not counted");
    context.TryCancel();
    require_equal(static_cast<int>(call->Finish().error_code()),
                  static_cast<int>(grpc::StatusCode::CANCELLED), "the call is cancelled");
  }
  require_equal(counted(CollectorCallStatus::kError), 1, "the failure is counted once");
}

// So is a recognition the client no longer waits for: as it ended, or as cut
// short when the client left while a page was being read, or as the last was.
void verify_a_recognition_nobody_waits_for_is_counted() {
  enum class Leaves { kDuringAPage, kAfterThePages, kDuringTheWait };
  for (const Leaves leaves :
       {Leaves::kDuringAPage, Leaves::kAfterThePages, Leaves::kDuringTheWait}) {
    ScopedPdfBackend pdfs;
    pdfs.backend().hold_parses();
    grparse::reset_pipeline_telemetry();
    std::atomic<bool> may_leave = false;
    std::atomic<bool> left = false;
    const auto wait_for_that = [&] {
      may_leave = true;
      comes_about([&left] { return left.load(); }, 10s);
    };
    {
      Bench bench([&](StreamStep step) {
        if (leaves == Leaves::kDuringTheWait && step == StreamStep::kWaiting) may_leave = true;
        if (leaves == Leaves::kAfterThePages && step == StreamStep::kRecognized) wait_for_that();
      });
      if (leaves == Leaves::kDuringAPage) bench.reader.on_page = wait_for_that;
      grpc::ClientContext context;
      const auto call = bench.send(&context, first_page());
      require(comes_about([&may_leave] { return may_leave.load(); }, 5s), "nothing was read");
      context.TryCancel();
      require_equal(static_cast<int>(call->Finish().error_code()),
                    static_cast<int>(grpc::StatusCode::CANCELLED), "the call is cancelled");
      require(comes_about([&bench] { return bench.streaming.active_streams() == 0; }, 5s),
              "the server did not hear of it");
      std::this_thread::sleep_for(100ms);  // gRPC is done with the call.
      left = true;
    }
    const bool all_read = leaves == Leaves::kDuringTheWait;
    require_equal(counted(CollectorCallStatus::kOk), all_read ? 1 : 0, "a page was read");
    require_equal(counted(CollectorCallStatus::kError), all_read ? 0 : 1,
                  "and nobody was there for it");
  }
}

// A stream whose pages the inspector read has no recognition to count.
void verify_a_stream_without_recognition_counts_none() {
  Inspector inspector(Finds::kText);
  const Served served(&inspector);
  grparse::CollectorTargets targets;
  targets.pdf = served.address();
  grparse::reset_pipeline_telemetry();
  {
    Bench bench({}, targets);
    parsev1::DocumentChunk inspected;
    inspected.add_collectors(parsev1::COLLECTOR_PDF);
    const Stream stream = bench.stream(inspected);
    require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
  }
  require_equal(counted(CollectorCallStatus::kOk), 0, "nothing was recognized");
  require_equal(counted(CollectorCallStatus::kError), 0, "and nothing failed to be");
}

// A backend that never answers takes the time the request gives the document
// and no more. The page was recognized in that time, so the stream succeeds.
void verify_the_documents_time_ends_the_wait_for_the_catalog() {
  ScopedPdfBackend pdfs;
  pdfs.backend().hold_parses();
  Bench bench({});
  parsev1::DocumentChunk three_seconds = first_page();
  three_seconds.mutable_options()->set_document_timeout(3.0);
  const Stream stream = bench.stream(three_seconds);
  require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
  require_equal(stream.pages, 1, "the page goes out");
  int said = 0;
  for (const std::string& warning : stream.complete.warnings()) {
    if (warning.starts_with("PDF catalog not read:")) ++said;
  }
  require_equal(said, 1, "and the end says what nobody read");
}

}  // namespace

int main() {
  return run_test_main("stream-steps-test",
                       {
                           verify_a_call_that_is_over_is_not_read,
                           verify_recognition_may_end_after_the_call,
                           verify_a_call_lets_go_of_a_stream_in_use,
                           verify_a_page_quicker_than_its_submission_frees_its_place,
                           verify_the_catalog_may_come_as_recognition_ends,
                           verify_a_failed_recognition_is_counted_at_once,
                           verify_a_recognition_nobody_waits_for_is_counted,
                           verify_a_stream_without_recognition_counts_none,
                           verify_the_documents_time_ends_the_wait_for_the_catalog,
                       });
}
