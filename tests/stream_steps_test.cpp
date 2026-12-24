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
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"
#include "support/slow_services.h"

namespace parsev1 = ai::pipestream::parse::v1;

using namespace std::chrono_literals;
using namespace grparse_test;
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
    return {100, 200, {{"a line", {{1, 2}, {90, 2}, {90, 12}, {1, 12}}, 0.95F}}};
  }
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

struct Stream {
  grpc::Status status;
  int pages = 0;
  parsev1::DocumentComplete complete;
};

// gRParse alone, without a collector. A document holds one page at a time, so
// the next page needs the place of the one before.
struct Bench {
  // `on_step` runs on the thread that reaches the step.
  explicit Bench(std::function<void(StreamStep)> on_step)
      : scheduler(reader, {.page_window = 1},
                  [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                    return std::make_shared<Pictures>();
                  }),
        streaming(scheduler, std::make_shared<grparse::CollectorEndpoints>(
                                 grparse::CollectorTargets{})),
        server(&streaming) {
    auto probe = std::make_shared<grparse::StreamLockProbe>();
    probe->on_step = std::move(on_step);
    streaming.set_stream_lock_probe(std::move(probe));
  }

  using Call = grpc::ClientReaderWriter<parsev1::DocumentChunk, parsev1::DocumentStreamEvent>;

  // Sends the whole file with the options `chunk` holds.
  std::unique_ptr<Call> send(grpc::ClientContext* context, parsev1::DocumentChunk chunk) {
    context->set_deadline(in(20s));
    auto call = parsev1::ParseStreamingService::NewStub(server.channel())
                    ->StreamProcessDocument(context);
    chunk.set_document_id("pictures");
    chunk.set_filename("pictures.pdf");
    chunk.set_content_type("application/pdf");
    chunk.set_data(kPdf);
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
// comes at the moment recognition ends.
void verify_the_catalog_may_come_as_recognition_ends() {
  ScopedPdfBackend pdfs;
  pdfs.backend().add_document(kPdf, std::vector<FakePdfPage>(kPages));
  FakePdfCatalog catalog;
  catalog.meta.emplace().set_title("what the file calls itself");
  pdfs.backend().add_catalog(kPdf, catalog);
  pdfs.backend().hold_parses();
  std::function<bool()> page_read;
  Bench bench([&page_read, &pdfs](StreamStep step) {
    if (step != StreamStep::kRecognized) return;
    pdfs.backend().release_parses();
    comes_about(page_read, 5s);
  });
  page_read = [&bench] { return bench.pages_read > 0; };
  parsev1::DocumentChunk first_page;
  first_page.mutable_options()->mutable_page_range()->set_start(1);
  first_page.mutable_options()->mutable_page_range()->set_end(1);
  const Stream stream = bench.stream(first_page);
  require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
  require_equal(stream.pages, 1, "the page goes out");
  require_equal(stream.complete.source_meta().title(), std::string("what the file calls itself"),
                "and the end carries the answer");
}

// A backend that never answers takes the time the request gives the document
// and no more. The page was recognized in that time, so the stream succeeds.
void verify_the_documents_time_ends_the_wait_for_the_catalog() {
  ScopedPdfBackend pdfs;
  pdfs.backend().hold_parses();
  Bench bench({});
  parsev1::DocumentChunk three_seconds;
  three_seconds.mutable_options()->set_document_timeout(3.0);
  three_seconds.mutable_options()->mutable_page_range()->set_start(1);
  three_seconds.mutable_options()->mutable_page_range()->set_end(1);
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
                           verify_a_page_quicker_than_its_submission_frees_its_place,
                           verify_the_catalog_may_come_as_recognition_ends,
                           verify_the_documents_time_ends_the_wait_for_the_catalog,
                       });
}
