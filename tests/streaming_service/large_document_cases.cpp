// Large collector Documents: how they move into their events, and what they
// may not hold up.

#include "cases.h"
#include "pdf.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <malloc.h>

#if defined(__SANITIZE_ADDRESS__)
// From the sanitizer runtime's allocator interface; declared here because
// the image toolchain ships the runtime without its headers.
extern "C" std::size_t __sanitizer_get_current_allocated_bytes();
#endif

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/email/v1/email_service.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"

namespace streaming_service_test {
namespace {

// One "<field>: <n> kB" line of /proc/self/status, in bytes.
[[maybe_unused]] uint64_t proc_status_bytes(std::string_view field) {
  std::ifstream status("/proc/self/status");
  std::string line;
  while (std::getline(status, line)) {
    if (line.size() > field.size() && line.starts_with(field) && line[field.size()] == ':') {
      return std::stoull(line.substr(field.size() + 1)) * 1024U;
    }
  }
  throw std::runtime_error("no " + std::string(field) + " line in /proc/self/status");
}

// Resets VmHWM to the current resident set (clear_refs value 5, proc(5)),
// so the peak read later belongs to what ran after this call and not to an
// earlier case in the same process.
[[maybe_unused]] void reset_peak_rss() {
  std::ofstream clear_refs("/proc/self/clear_refs");
  clear_refs << "5";
  clear_refs.flush();
  require(clear_refs.good(), "could not reset the peak RSS through /proc/self/clear_refs");
}

constexpr std::size_t kLargePictureImageBytes = 4U << 20U;

constexpr int kLargePictureTexts = 2000;

// A collector Document dominated by one picture: 4 MiB of image bytes on its
// PictureItem.image beside 2,000 short texts. Nothing is placed on a page,
// so the stream carries it as the collector-document event alone.
docv1::Document large_picture_document() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  for (int i = 0; i < kLargePictureTexts; ++i) {
    const std::string ref = std::format("#/texts/{}", i);
    auto* base = document.add_texts()->mutable_text()->mutable_base();
    base->set_self_ref(ref);
    base->mutable_parent()->set_ref("#/body");
    base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    base->set_text(std::format("caption line {}", i));
    base->add_source()->mutable_collector()->set_collector("pdf");
    document.mutable_body()->add_children()->set_ref(ref);
  }
  auto* picture = document.add_pictures();
  picture->set_self_ref("#/pictures/0");
  picture->mutable_parent()->set_ref("#/body");
  picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  picture->mutable_image()->set_mimetype("image/png");
  picture->mutable_image()->set_data(std::string(kLargePictureImageBytes, 'A'));
  document.mutable_body()->add_children()->set_ref("#/pictures/0");
  return document;
}

// The inspector's fast path with large_picture_document(), held open at the
// end so the test can mark where the coordinator's emission of it begins:
// the handler writes the classification, the Document and the trailer,
// says so, and returns only once the test releases it. The collector call
// ends on that return, and the outcome goes straight on to the stream.
class LargeDocumentInspector final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    {
      pdfv1::ParsePdfResponse event;
      event.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_TEXT_BASED);
      event.mutable_info()->set_page_count(1);
      stream->Write(event);
    }
    {
      // Scoped, so this side's copy is gone before the test resets the peak.
      pdfv1::ParsePdfResponse event;
      *event.mutable_document() = large_picture_document();
      stream->Write(event);
    }
    {
      pdfv1::ParsePdfResponse event;
      event.mutable_status();
      stream->Write(event);
    }
    std::unique_lock<std::mutex> lock(mutex_);
    written_ = true;
    changed_.notify_all();
    changed_.wait_for(lock, 20s, [this] { return released_; });
    return grpc::Status::OK;
  }

  bool wait_until_written(std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, limit, [this] { return written_; });
  }

  void release() {
    std::lock_guard<std::mutex> lock(mutex_);
    released_ = true;
    changed_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool written_ = false;
  bool released_ = false;
};

// A collector that still spells a picture's bytes as a base64 data: URI.
class DataUriPictureInspector final : public pdfv1::PdfParseService::Service {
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
    // Body text, or the inspector's reading is not taken at all.
    auto* text = document.add_texts()->mutable_text()->mutable_base();
    text->set_self_ref("#/texts/0");
    text->mutable_parent()->set_ref("#/body");
    text->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    text->set_text("A figure follows.");
    document.mutable_body()->add_children()->set_ref("#/texts/0");
    auto* picture = document.add_pictures();
    picture->set_self_ref("#/pictures/0");
    picture->mutable_parent()->set_ref("#/body");
    picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
    // "\x89PNG\x00\xff" in base64.
    picture->mutable_image()->set_uri("data:image/png;base64,iVBORwD/");
    document.mutable_body()->add_children()->set_ref("#/pictures/0");
    event.Clear();
    *event.mutable_document() = std::move(document);
    stream->Write(event);
    event.Clear();
    event.mutable_status();
    stream->Write(event);
    return grpc::Status::OK;
  }
};

}  // namespace

// The stream answers with held image bytes spelled one way, as the unary
// surface does: a collector Document whose picture still carries a base64
// data: URI goes out with the bytes in ImageRef.data and no URI.
void verify_stream_holds_a_collectors_data_uri_image_as_bytes() {
  DataUriPictureInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(inspector_server.target());
  require(run.status.ok(), "data URI picture stream failed: " + run.status.error_message());
  int pictures = 0;
  for (const auto& event : run.events) {
    if (!event.has_collector_document()) continue;
    for (const auto& picture : event.collector_document().document().pictures()) {
      ++pictures;
      require(picture.image().data() == std::string("\x89PNG\x00\xff", 6),
              "the streamed picture holds the data URI's bytes in ImageRef.data, got " +
                  std::to_string(picture.image().data().size()) + " bytes");
      require(picture.image().uri().empty() && picture.image().mimetype() == "image/png",
              "the data URI is gone and its media type rides beside the bytes, got uri '" +
                  picture.image().uri() + "'");
    }
  }
  require(pictures == 1, "the collector's picture reached the stream, got " +
                             std::to_string(pictures));
}

// A collector Document moves into its collector-document event; it is not
// copied. The peak resident set is reset once the coordinator holds the
// collector's Document and read again after the emission (the event built
// and its write serialized), while the client reads nothing: with BDP
// probing off its stream window stays at the 64 KiB default, so the event
// waits on the server side rather than in the client's transport. The
// write's serialized bytes are one Document's worth of growth; a deep copy
// into the event adds a second Document. Measured (CPU image, 8 runs each):
// 1.04-1.05x the serialized size with the move, 2.30-2.32x with the copy.
// An emission can also touch about 2 MB that the process needs only once: as
// the first one in a fresh process it measured up to 1.54x with the move, and
// a CI run reached 1.55x. The 1.9x line sits at least 1.5 MB clear of either.
// Measuring again and taking the least would not do: a later emission can
// reuse memory that an earlier one left, which hid a copy in 1 of 12 runs.
void verify_collector_document_moves_into_its_event() {
  const uint64_t serialized = large_picture_document().ByteSizeLong();
  LargeDocumentInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<RoutableDigitalSource>();
      });
  grparse::CollectorTargets targets;
  targets.pdf = inspector_server.target();
  auto transfer_observer = std::make_shared<grparse::CollectorDocumentTransferObserver>();
  std::atomic<int> transfer_observations{0};
#if defined(__SANITIZE_ADDRESS__)
  uint64_t transfer_baseline = 0;
  std::atomic<uint64_t> transfer_growth{0};
  transfer_observer->before_transfer = [&] {
    transfer_baseline = __sanitizer_get_current_allocated_bytes();
  };
#endif
  transfer_observer->after_transfer = [&] {
#if defined(__SANITIZE_ADDRESS__)
    const uint64_t live = __sanitizer_get_current_allocated_bytes();
    transfer_growth.store(live > transfer_baseline ? live - transfer_baseline : 0);
#endif
    ++transfer_observations;
  };
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets),
      grparse::RepairOptions{}, nullptr, transfer_observer);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "large document stream server failed to start");
  grpc::ChannelArguments arguments;
  arguments.SetInt(GRPC_ARG_HTTP2_BDP_PROBE, 0);
  arguments.SetMaxReceiveMessageSize(64 << 20);
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(grpc::CreateCustomChannel(
      "127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials(), arguments));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk chunk;
  chunk.set_document_id("large-picture");
  chunk.set_filename("large-picture.pdf");
  chunk.set_content_type("application/pdf");
  chunk.set_data("%PDF-in-memory");
  chunk.set_complete(true);
  require(stream->Write(chunk), "large document client could not write the source chunk");
  stream->WritesDone();
  require(inspector.wait_until_written(10s), "the inspector never wrote the large document");
#if !defined(__SANITIZE_ADDRESS__)
  // RSS includes serialization, so measure while the unread client's small
  // HTTP/2 window retains the event. The synchronous ASan transfer probe
  // needs neither these timing assumptions nor malloc_trim.
  std::this_thread::sleep_for(300ms);
  malloc_trim(0);
  reset_peak_rss();
  const uint64_t baseline = proc_status_bytes("VmHWM");
#endif
  inspector.release();
#if !defined(__SANITIZE_ADDRESS__)
  std::this_thread::sleep_for(500ms);
  const uint64_t peak = proc_status_bytes("VmHWM");
  const uint64_t growth = peak > baseline ? peak - baseline : 0;
#endif
  int collector_documents = 0;
  int pages = 0;
  int texts = 0;
  std::size_t image_bytes = 0;
  bool complete = false;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_page()) ++pages;
    if (event.has_complete()) complete = true;
    if (event.has_collector_document()) {
      ++collector_documents;
      const auto& document = event.collector_document().document();
      texts = document.texts_size();
      if (document.pictures_size() == 1) image_bytes = document.pictures(0).image().data().size();
    }
  }
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(status.ok(), "large document stream failed: " + status.error_message());
  require(collector_documents == 1 && pages == 0 && complete,
          "a Document placed on no page streams as one collector-document event, then complete");
  require(texts == kLargePictureTexts && image_bytes == kLargePictureImageBytes,
          "the collector-document event carries the whole Document");
  require(transfer_observations.load() == 1, "the collector transfer was observed exactly once");
#if defined(__SANITIZE_ADDRESS__)
  // Sample synchronously at the assignment, before outcome.document can be
  // destroyed. A copy must coexist with its source here; HTTP/2 backpressure
  // and thread scheduling cannot hide it. Serialization has not started yet,
  // so allow only half a Document of incidental allocations, not the 1.9x
  // RSS allowance (which includes serialized transport bytes).
  const uint64_t growth = transfer_growth.load();
  std::println("collector-document transfer: live heap growth {} bytes, Document serialized {} bytes",
               growth, serialized);
  require(growth < serialized / 2,
          std::format("collector transfer allocated {} live bytes, at least half the Document's "
                      "{} serialized bytes: expected a move, not a copy", growth, serialized));
#elif defined(__SANITIZE_THREAD__)
  // TSan's shadow memory inflates RSS, so peak growth is not a move check.
  // The event still has to carry the whole Document; ASan and the
  // unsanitized run keep the allocation and RSS proofs.
  std::println("collector-document emission: peak RSS growth {} bytes, Document serialized {} bytes",
               growth, serialized);
#else
  std::println("collector-document emission: peak RSS growth {} bytes, Document serialized {} bytes",
               growth, serialized);
  require(growth < serialized * 19 / 10,
          std::format("emitting the collector document grew the peak RSS by {} bytes, at least "
                      "1.9x the Document's {} serialized bytes: the Document was copied into its "
                      "event instead of moved", growth, serialized));
#endif
}

namespace {

constexpr int kHugeCollectorItems = 50000;

docv1::Document huge_collector_document() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  auto& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(612);
  page.mutable_size()->set_height(792);
  for (int i = 0; i < kHugeCollectorItems; ++i) {
    const std::string ref = std::format("#/texts/{}", i);
    auto* base = document.add_texts()->mutable_text()->mutable_base();
    base->set_self_ref(ref);
    base->mutable_parent()->set_ref("#/body");
    base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    base->set_text(std::format("item {}", i));
    auto* prov = base->add_prov();
    prov->set_page_no(1);
    document.mutable_body()->add_children()->set_ref(ref);
  }
  return document;
}

class HugeEmailCollector final : public ai::pipestream::email::v1::EmailParseService::Service {
 public:
  grpc::Status ParseEmail(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::email::v1::ParseEmailResponse,
                               ai::pipestream::email::v1::ParseEmailRequest>* stream) override {
    ai::pipestream::email::v1::ParseEmailRequest request;
    while (stream->Read(&request)) {
    }
    // Let the CV leg start streaming pages before this 50,000-item Document
    // arrives, so a page credit can return while the collector delta computes.
    std::this_thread::sleep_for(500ms);
    ai::pipestream::email::v1::ParseEmailResponse info;
    info.mutable_email_info()->set_format(ai::pipestream::email::v1::EMAIL_FORMAT_EML);
    stream->Write(info);
    ai::pipestream::email::v1::ParseEmailResponse doc_event;
    *doc_event.mutable_document() = huge_collector_document();
    stream->Write(doc_event);
    ai::pipestream::email::v1::ParseEmailResponse trailer;
    trailer.mutable_status()->set_state(ai::pipestream::email::v1::ParseStatus::STATE_OK);
    stream->Write(trailer);
    return grpc::Status::OK;
  }
};

}  // namespace

// A 50,000-item collector Document must not pin mutex_ while its repair
// delta computes: OnWriteDone stays under 5 ms, and a CV page credit
// returns during that computation so the scheduler can keep delivering.
void verify_collector_delta_does_not_block_write_done() {
  HugeEmailCollector email;
  grpc::ServerBuilder email_builder;
  int email_port = 0;
  email_builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &email_port);
  email_builder.RegisterService(&email);
  auto email_server = email_builder.BuildAndStart();
  require(email_server && email_port != 0, "huge email collector failed to start");

  constexpr int kPages = 6;
  grparse::PageScheduler::Options options{
      .document_queue_capacity = 4,
      .render_queue_capacity = 16,
      .inference_queue_capacity = 16,
      .assembly_queue_capacity = 16,
      .render_workers = 2,
      .inference_workers = 2,
      .assembly_workers = 1,
      .page_window = 1,
  };
  auto probe = std::make_shared<grparse::StreamLockProbe>();
  class SlowPages final : public grparse::PageRecognizer {
   public:
    explicit SlowPages(grparse::StreamLockProbe& probe) : probe_(probe) {}
    grparse::OcrPage extract_page(const cv::Mat& image) override {
      const int page = image.at<unsigned char>(0, 0);
      // The first page is not recognized until the collector delta is
      // computing, so a page is always in flight when it starts and its
      // credit can return during the computation. Fixed delays could not
      // promise that: how long the huge Document takes to build, send and
      // parse against six 400 ms pages depends on the build (the Sanitizer
      // battery's slow-unwinding ASan runs take far longer than a release
      // build). The wait has its own deadline so a collector that never
      // delivers fails the checks below instead of hanging the test.
      if (!held_.exchange(true)) {
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (!probe_.collector_delta_computing.load() &&
               std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(1ms);
        }
      }
      std::this_thread::sleep_for(400ms);
      return {100, 200, {{"page-" + std::to_string(page), {{1, 2}, {20, 2}, {20, 12}, {1, 12}}}}};
    }

   private:
    grparse::StreamLockProbe& probe_;
    std::atomic<bool> held_{false};
  } recognizer(*probe);
  grparse::PageScheduler scheduler(recognizer, options,
                                   [pages = kPages](std::shared_ptr<const std::string>, bool, double,
                                                    const std::string&) {
                                     return std::make_shared<WideSource>(pages);
                                   });
  // A raw pointer: the hook lives in the probe and is only called on it, and
  // a shared_ptr capture would make the probe own itself, which LeakSanitizer
  // reports as a leak when the test returns.
  probe->on_collector_delta_compute = [self = probe.get()] {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!self->cv_credit_during_collector_delta.load() &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
  };
  grparse::CollectorTargets targets;
  targets.email = "127.0.0.1:" + std::to_string(email_port);
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  streaming_service.set_stream_lock_probe(probe);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "delta lock test server failed to start");
  grpc::ChannelArguments arguments;
  arguments.SetMaxReceiveMessageSize(64 << 20);
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateCustomChannel("127.0.0.1:" + std::to_string(port),
                                grpc::InsecureChannelCredentials(), arguments));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 60s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("huge-delta");
  source.set_filename("image.png");
  source.set_content_type("image/png");
  source.set_data("in-memory-source");
  source.add_collectors(pipestream::parse::v1::COLLECTOR_GRPARSE_CV);
  source.add_collectors(pipestream::parse::v1::COLLECTOR_EMAIL);
  source.set_complete(true);
  require(stream->Write(source), "delta lock client could not write the source chunk");
  stream->WritesDone();
  int cv_pages = 0;
  bool email_document = false;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_page() && event.page().texts_size() > 0 &&
        event.page().texts(0).text().base().text().starts_with("page-")) {
      ++cv_pages;
    }
    if (event.has_collector_document() &&
        event.collector_document().collector() == pipestream::parse::v1::COLLECTOR_EMAIL) {
      email_document = true;
    }
  }
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  email_server->Shutdown(std::chrono::system_clock::now() + 2s);
  email_server->Wait();
  require(status.ok(), "huge collector stream failed: " + status.error_message());
  require(email_document, "the huge email collector Document reached the stream");
  require(cv_pages == kPages, "every CV page streamed beside the huge collector document");
  const uint64_t waited_ns = probe->max_write_done_wait_ns.load();
  require(waited_ns < 5'000'000,
          "OnWriteDone waited " + std::to_string(waited_ns) +
              " ns for mutex_ while the collector delta computed");
  require(probe->cv_credit_during_collector_delta.load(),
          "a CV page credit returned while the collector delta was computing");
}

// Cancelling while the fold delta is computing finishes CANCELLED and
// never emits the repair event the computation would have queued.
void verify_cancel_during_fold_delta_skips_repair() {
  auto probe = std::make_shared<grparse::StreamLockProbe>();
  std::mutex gate;
  std::condition_variable changed;
  bool computing = false;
  bool release = false;
  probe->on_fold_delta_compute = [&] {
    std::unique_lock<std::mutex> lock(gate);
    computing = true;
    changed.notify_all();
    changed.wait(lock, [&] { return release; });
  };

  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<FakeSource>();
      });
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}));
  streaming_service.set_stream_lock_probe(probe);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "cancel-during-delta server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto stream = client->StreamProcessDocument(&context);
  auto source = chunk(true);
  require(stream->Write(source), "cancel-during-delta client could not write");
  stream->WritesDone();

  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  std::thread reader([&] {
    pipestream::parse::v1::DocumentStreamEvent event;
    while (stream->Read(&event)) events.push_back(std::move(event));
  });
  {
    std::unique_lock<std::mutex> lock(gate);
    require(changed.wait_for(lock, 10s, [&] { return computing; }),
            "the fold delta never started computing");
  }
  context.TryCancel();
  {
    std::lock_guard<std::mutex> lock(gate);
    release = true;
    changed.notify_all();
  }
  reader.join();
  const grpc::Status status = stream->Finish();
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(status.error_code() == grpc::StatusCode::CANCELLED,
          "cancel during fold delta finishes CANCELLED: " + status.error_message());
  for (const auto& event : events) {
    require(!event.has_repair(), "cancel during fold delta emits no repair event");
  }
}

}  // namespace streaming_service_test
