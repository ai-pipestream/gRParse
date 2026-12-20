// Proves how the figure search over an office document's page renders uses
// memory (src/office_cv_enrichment.cpp, src/office_collector.cpp): the same
// document whatever the page window, a window waiting until memory is back,
// and a shortage that lasts, a cancelled call or a shutdown failing the
// collector with a status instead of answering with figures missing.

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <google/protobuf/util/message_differencer.h>
#include <grpcpp/grpcpp.h>
#include <opencv2/imgcodecs.hpp>

#include "ai/pipestream/office/v1/office_service.grpc.pb.h"
#include "grparse/office_collector.h"
#include "grparse/office_cv_enrichment.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace officev1 = ai::pipestream::office::v1;

namespace {

using grparse::HostMemoryGate;
using grparse::HostMemoryOptions;
using grparse_test::require;
using grparse_test::require_equal;
using namespace std::chrono_literals;

constexpr uint64_t kMib = 1024 * 1024;
constexpr int kPages = 11;

// One figure per page, its width telling the pages apart.
class OneFigureDetector final : public grparse::RegionDetector {
 public:
  std::vector<grparse::LayoutRegion> detect_regions(const cv::Mat& image) override {
    ++calls;
    grparse::LayoutRegion region;
    region.label = "picture";
    region.confidence = 0.9F;
    region.left = 1;
    region.top = 1;
    region.right = image.cols - 1;
    region.bottom = image.rows - 1;
    return {region};
  }
  std::atomic<int> calls{0};
};

std::string page_png(int page) {
  std::vector<unsigned char> png;
  require(cv::imencode(".png", cv::Mat(60, 40 + page, CV_8UC3, cv::Scalar(255, 255, 255)), png),
          "the page encodes as PNG");
  return {png.begin(), png.end()};
}

docv1::Document document_with_pages() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  for (int number = 1; number <= kPages; ++number) {
    docv1::PageItem& page = (*document.mutable_pages())[number];
    page.set_page_no(number);
    page.mutable_size()->set_width((40 + number) * 10);
    page.mutable_size()->set_height(600);
    page.mutable_image()->set_mimetype("image/png");
    page.mutable_image()->set_data(page_png(number));
  }
  return document;
}

HostMemoryOptions options(std::chrono::milliseconds wait) {
  return {.page_bytes = 100 * kMib, .startup_bytes = 0, .wait = wait, .poll = 5ms};
}

grparse::OfficeCvEnrichment enrichment(OneFigureDetector& detector, HostMemoryGate* gate,
                                       size_t window) {
  grparse::OfficeCvEnrichment result;
  result.detector = &detector;
  result.page_window = window;
  result.host_memory = gate;
  return result;
}

void verify_the_window_does_not_change_the_document() {
  OneFigureDetector detector;
  docv1::Document whole = document_with_pages();
  grparse::enrich_office_document(enrichment(detector, nullptr, 64), &whole);
  require_equal(whole.pictures_size(), kPages, "one figure per page");
  for (const size_t window : {size_t{1}, size_t{3}, size_t{8}, size_t{11}}) {
    HostMemoryGate gate(options(1s), [] { return std::optional<uint64_t>(150 * kMib); });
    docv1::Document document = document_with_pages();
    const auto report = grparse::enrich_office_document(enrichment(detector, &gate, window), &document);
    require(!report.stopped && report.pictures_added == kPages && report.pictures_anchored == kPages,
            "each page was searched at window " + std::to_string(window));
    require(google::protobuf::util::MessageDifferencer::Equals(whole, document),
            "the same document at window " + std::to_string(window));
  }
}

void verify_a_window_waits_until_memory_is_back() {
  // Enough for the first window, then a shortage that ends.
  std::atomic<uint64_t> available{150 * kMib};
  OneFigureDetector detector;
  HostMemoryGate gate(options(60s), [&] {
    return std::optional<uint64_t>(detector.calls >= 4 && available == 150 * kMib ? 50 * kMib
                                                                                : available.load());
  });
  std::jthread other([&] {
    while (detector.calls < 4) std::this_thread::sleep_for(1ms);
    std::this_thread::sleep_for(30ms);
    available = 160 * kMib;
  });
  docv1::Document document = document_with_pages();
  const auto report = grparse::enrich_office_document(enrichment(detector, &gate, 4), &document);
  require_equal(report.pictures_added, kPages, "no page was left out");
  require_equal(gate.counts().waits, uint64_t{1}, "the wait is counted");
}

void verify_large_renders_ask_for_their_pixels() {
  // Four renders of some 60x45 pixels at 20 KiB a pixel need over 200 MiB.
  OneFigureDetector detector;
  HostMemoryOptions sized = options(20ms);
  sized.image_bytes_per_pixel = 20 * 1024;
  HostMemoryGate gate(sized, [] { return std::optional<uint64_t>(150 * kMib); },
                      [] { return std::optional<uint64_t>(1000 * kMib); });
  docv1::Document document = document_with_pages();
  bool failed = false;
  try {
    grparse::enrich_office_document(enrichment(detector, &gate, 4), &document);
  } catch (const grparse::HostMemoryExhausted&) {
    failed = true;
  }
  require(failed && detector.calls == 0, "four renders at once do not fit");
  const auto report = grparse::enrich_office_document(enrichment(detector, &gate, 1), &document);
  require_equal(report.pictures_added, kPages, "one at a time does");
}

class DeckService final : public officev1::OfficeRenderService::Service {
 public:
  grpc::Status StreamPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<officev1::StreamPagesResponse,
                               officev1::StreamPagesRequest>* stream) override {
    officev1::StreamPagesRequest request;
    while (stream->Read(&request)) {
    }
    officev1::StreamPagesResponse event;
    officev1::DocumentInfo* info = event.mutable_document_info();
    info->set_document_type("presentation");
    info->set_page_count(kPages);
    for (int page = 0; page < kPages; ++page) {
      officev1::PageRect* rect = info->add_page_rects();
      rect->set_width_twips(12240);
      rect->set_height_twips(15840);
    }
    stream->Write(event);
    for (int page = 0; page < kPages; ++page) {
      event.Clear();
      officev1::PageImage* image = event.mutable_page_image();
      image->set_index(page);
      image->set_width_px(40 + page);
      image->set_height_px(60);
      image->set_dpi(96);
      image->set_png(page_png(page));
      stream->Write(event);
    }
    event.Clear();
    event.mutable_status()->set_state(officev1::RenderStatus::STATE_OK);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// The collector over the wire, with memory for the first window only.
grparse::CollectorOutcome collect_short_of_memory(
    HostMemoryGate& gate, OneFigureDetector& detector,
    grparse::CollectorDeadline deadline = grparse::kNoCollectorDeadline,
    grparse::CollectorCancelled cancelled = {}) {
  DeckService service;
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&service);
  const std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  require(server != nullptr, "the fake office server starts");
  auto outcome = grparse::collect_office_document(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()),
      "doc-1", "deck.odp", "", "bytes", enrichment(detector, &gate, 4), deadline, cancelled);
  server->Shutdown();
  return outcome;
}

HostMemoryGate::Probe memory_for_one_window(const OneFigureDetector& detector) {
  return [&detector] {
    return std::optional<uint64_t>((detector.calls >= 4 ? 50 : 150) * kMib);
  };
}

void require_failed(const grparse::CollectorOutcome& outcome, grpc::StatusCode code,
                    const std::string& text) {
  require(!outcome.success && outcome.code == code && outcome.error.contains(text),
          "the failure says why: " + outcome.error);
  require(outcome.document.pages().empty() && outcome.document.pictures().empty(),
          "no document short of its figures is handed on");
}

void verify_a_lasting_shortage_fails_the_document() {
  OneFigureDetector detector;
  HostMemoryGate gate(options(20ms), memory_for_one_window(detector));
  require_failed(collect_short_of_memory(gate, detector), grpc::StatusCode::RESOURCE_EXHAUSTED,
                 "no host memory for a page");
  require_equal(gate.counts().exhausted, uint64_t{1}, "the failure is counted");
}

void verify_a_gone_call_ends_the_wait() {
  OneFigureDetector detector;
  HostMemoryGate gate(options(60s), memory_for_one_window(detector));
  require_failed(collect_short_of_memory(gate, detector, grparse::kNoCollectorDeadline,
                                         [&detector] { return detector.calls >= 4; }),
                 grpc::StatusCode::CANCELLED, "cancelled");
  OneFigureDetector late;
  HostMemoryGate second(options(60s), memory_for_one_window(late));
  require_failed(collect_short_of_memory(second, late, std::chrono::system_clock::now() + 3s),
                 grpc::StatusCode::DEADLINE_EXCEEDED, "deadline");
}

void verify_a_shutdown_ends_the_wait() {
  OneFigureDetector detector;
  HostMemoryGate gate(options(60s), memory_for_one_window(detector));
  std::jthread stop([&] {
    while (detector.calls < 4) std::this_thread::sleep_for(1ms);
    gate.close();
  });
  require_failed(collect_short_of_memory(gate, detector), grpc::StatusCode::UNAVAILABLE,
                 "shutting down");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("office-page-memory-test", {
      verify_the_window_does_not_change_the_document,
      verify_a_window_waits_until_memory_is_back,
      verify_large_renders_ask_for_their_pixels,
      verify_a_lasting_shortage_fails_the_document,
      verify_a_gone_call_ends_the_wait,
      verify_a_shutdown_ends_the_wait,
  });
}
