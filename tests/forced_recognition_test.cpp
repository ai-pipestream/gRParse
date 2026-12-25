// force_ocr: every page of a PDF is read off its pixels, also when the pdf
// inspector finds its text layer good. On a unary call and on a stream, with
// the inspector asked for no more than what the file says of itself.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_geometry.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"
#include "support/document_builder.h"
#include "support/fake_pdf_backend.h"
#include "support/slow_services.h"

namespace docv1 = ai::pipestream::document::v1;
namespace inspectorv1 = ai::pipestream::pdf::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using namespace std::chrono_literals;
using namespace grparse_test;
using grparse_test::slow::in;
using grparse_test::slow::Served;

namespace {

const std::string kPdf = "%PDF-good-text-layer";
constexpr int kPages = 2;
const std::string kLearnedLink = "https://example.invalid/two";

// Calls a two-page document text-based, reads "text layer of page N" on each
// page and gives page N the label "p.N". `fails` ends the call with an error,
// before it says anything or after describe_first().
class TextLayerInspector final : public inspectorv1::PdfParseService::Service {
 public:
  explicit TextLayerInspector(bool fails = false) : fails_(fails) {}

  // Keeps every call waiting for an answer until release().
  void hold() { held_ = true; }
  void release() { held_ = false; }
  // Has nothing to say of a page but its size and its text.
  void leave_labels_out() { labels_ = false; }
  // Has a metadata event before the pages, with their labels.
  void describe_first() { describes_ = true; }
  // Has a link there too, all over page 2.
  void link_to(const std::string& uri) { uri_ = uri; }
  // Keeps every call waiting until release() like hold(), but for that event.
  void hold_after_the_metadata() { describes_ = held_after_metadata_ = held_ = true; }
  // Whether a call has come in, whether the metadata has gone out, whether a
  // call was answered, whether one failed.
  bool asked() const { return asked_; }
  bool described() const { return described_; }
  bool answered() const { return answered_; }
  bool failed() const { return failed_; }

  grpc::Status ParsePdf(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<inspectorv1::ParsePdfResponse, inspectorv1::ParsePdfRequest>*
          stream) override {
    bool page_documents = false;
    for (inspectorv1::ParsePdfRequest request; stream->Read(&request);) {
      if (request.has_options()) page_documents = request.options().emit_page_documents();
    }
    asked_ = true;
    const auto wait = [&] {
      while (held_ && !context->IsCancelled()) std::this_thread::sleep_for(2ms);
    };
    const auto fail = [this] {
      failed_ = true;
      return grpc::Status(grpc::StatusCode::INTERNAL, "the inspector broke");
    };
    if (!held_after_metadata_) wait();
    if (fails_ && !describes_) return fail();
    inspectorv1::ParsePdfResponse event;
    event.mutable_info()->set_pdf_type(inspectorv1::PDF_TYPE_TEXT_BASED);
    event.mutable_info()->set_page_count(kPages);
    stream->Write(event);
    if (describes_) {
      for (int page_no = 1; page_no <= kPages; ++page_no) {
        inspectorv1::PageGeometry* page = event.mutable_metadata()->add_pages();
        page->set_page_no(static_cast<uint32_t>(page_no));
        page->set_label("p." + std::to_string(page_no));
      }
      if (!uri_.empty()) {
        inspectorv1::LinkTarget* link = event.mutable_metadata()->add_links();
        link->set_page_no(kPages);
        link->set_uri(uri_);
        link->mutable_rect()->set_width(612);
        link->mutable_rect()->set_height(792);
      }
      stream->Write(event);
      described_ = true;
      if (held_after_metadata_) wait();
      if (fails_) return fail();
    }
    docv1::Document whole = base_document("good.pdf");
    whole.mutable_source_meta()->set_title("what the file calls itself");
    for (int page_no = 1; page_no <= kPages; ++page_no) {
      const std::string text = "text layer of page " + std::to_string(page_no);
      event.mutable_page()->set_page_no(page_no);
      event.mutable_page()->set_markdown(text);
      stream->Write(event);
      const auto add_to = [&](docv1::Document* document) {
        add_page(document, page_no, 612, 792);
        if (labels_) {
          document->mutable_pages()->at(page_no).set_page_label("p." + std::to_string(page_no));
        }
        add_paragraph(document, "#/body", text);
        auto* base = grparse::mutable_text_base_of(
            document->mutable_texts(document->texts_size() - 1));
        add_prov(base->mutable_prov(), page_no, 72, 72, 540, 92);
      };
      add_to(&whole);
      if (!page_documents) continue;
      event.mutable_page_document()->set_page_no(page_no);
      *event.mutable_page_document()->mutable_document() = base_document("good.pdf");
      add_to(event.mutable_page_document()->mutable_document());
      stream->Write(event);
    }
    *event.mutable_document() = std::move(whole);
    stream->Write(event);
    event.mutable_status()->set_pages_extracted(kPages);
    stream->Write(event);
    answered_ = true;
    return grpc::Status::OK;
  }

 private:
  const bool fails_;
  std::string uri_;
  std::atomic<bool> held_ = false;
  std::atomic<bool> describes_ = false;
  std::atomic<bool> held_after_metadata_ = false;
  std::atomic<bool> labels_ = true;
  std::atomic<bool> asked_ = false;
  std::atomic<bool> described_ = false;
  std::atomic<bool> answered_ = false;
  std::atomic<bool> failed_ = false;
};

// Pages with a text layer of their own; the shade of each picture is its
// page number.
class LayeredSource final : public grparse::PageSource {
 public:
  int page_count() const override { return kPages; }
  std::optional<grparse::OcrPage> extract_digital_page(int page_no) const override {
    return grparse::OcrPage{
        100,
        200,
        {{"text layer of page " + std::to_string(page_no),
          {{1, 2}, {90, 2}, {90, 12}, {1, 12}}}}};
  }
  cv::Mat render_page(int page_no) const override {
    return cv::Mat(200, 100, CV_8UC1, cv::Scalar(page_no)).clone();
  }
};

class PixelRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& image) override {
    return {100,
            200,
            {{"pixels of page " + std::to_string(image.at<unsigned char>(0, 0)),
              {{1, 2}, {90, 2}, {90, 12}, {1, 12}},
              0.95F}}};
  }
};

std::shared_ptr<grparse::CollectorEndpoints> with_inspector(const Served& inspector) {
  grparse::CollectorTargets targets;
  targets.pdf = inspector.address();
  return std::make_shared<grparse::CollectorEndpoints>(targets);
}

struct Stream {
  grpc::Status status;
  std::vector<parsev1::PageData> pages;
  std::vector<docv1::Document> documents;
  parsev1::DocumentRepairDelta repair;
  parsev1::DocumentComplete complete;
};

// gRParse with that inspector, those pages and that recognizer. `before_open`
// runs when the pages are about to be opened for recognition.
struct Bench {
  explicit Bench(bool inspector_fails = false, std::function<void()> before_open = {},
                 const grparse::StreamingLimits& limits = {})
      : inspector(inspector_fails),
        inspector_server(&inspector),
        scheduler(recognizer, {},
                  [before_open = std::move(before_open)](
                      std::shared_ptr<const std::string>, bool, double, const std::string&) {
                    if (before_open) before_open();
                    return std::make_shared<LayeredSource>();
                  }),
        endpoints(with_inspector(inspector_server)),
        parser(scheduler, endpoints),
        streaming(scheduler, endpoints, grparse::RepairOptions{}, {}, {}, limits),
        parser_server(&parser),
        streaming_server(&streaming) {}

  grpc::Status convert(const parsev1::ConvertDocumentOptions& options,
                       parsev1::ConvertDocumentResponse* response) {
    parsev1::ConvertSourceRequest request;
    auto* file = request.mutable_request()->add_sources()->mutable_file();
    file->set_filename("good.pdf");
    file->set_base64_string(grparse::encode_base64(kPdf.data(), kPdf.size()));
    *request.mutable_request()->mutable_options() = options;
    grpc::ClientContext context;
    context.set_deadline(in(20s));
    parsev1::ConvertSourceResponse answer;
    const grpc::Status status = parsev1::ParseService::NewStub(parser_server.channel())
                                    ->ConvertSource(&context, request, &answer);
    *response = std::move(*answer.mutable_response());
    return status;
  }

  // Sends the file with the options `chunk` holds. `on_page` hears of each page as it comes.
  Stream stream(parsev1::DocumentChunk chunk, const std::function<void(size_t)>& on_page = {}) {
    grpc::ClientContext context;
    context.set_deadline(in(20s));
    auto call = parsev1::ParseStreamingService::NewStub(streaming_server.channel())
                    ->StreamProcessDocument(&context);
    chunk.set_document_id("good");
    chunk.set_filename("good.pdf");
    chunk.set_content_type("application/pdf");
    chunk.set_data(kPdf);
    chunk.set_complete(true);
    require(call->Write(chunk), "the source could not be written");
    call->WritesDone();
    Stream stream;
    for (parsev1::DocumentStreamEvent event; call->Read(&event);) {
      if (event.has_page()) {
        stream.pages.push_back(event.page());
        if (on_page) on_page(stream.pages.size());
      }
      if (event.has_collector_document()) {
        stream.documents.push_back(event.collector_document().document());
      }
      if (event.has_repair()) stream.repair = event.repair();
      if (event.has_complete()) stream.complete = event.complete();
    }
    stream.status = call->Finish();
    return stream;
  }

  TextLayerInspector inspector;
  Served inspector_server;
  PixelRecognizer recognizer;
  grparse::PageScheduler scheduler;
  std::shared_ptr<grparse::CollectorEndpoints> endpoints;
  grparse::DocumentParserService parser;
  grparse::DocumentStreamingService streaming;
  Served parser_server;
  Served streaming_server;
};

// Gives the condition five seconds to come about.
void wait_until(const std::function<bool()>& condition, const std::string& otherwise) {
  const auto end = std::chrono::steady_clock::now() + 5s;
  while (!condition()) {
    require(std::chrono::steady_clock::now() < end, otherwise);
    std::this_thread::sleep_for(2ms);
  }
}

// The texts of a Document or of a page event, one after the other.
template <typename Items>
std::string words(const Items& items) {
  std::string all;
  for (const docv1::BaseTextItem& item : items.texts()) {
    all += (all.empty() ? "" : " | ") + grparse::text_base_of(item)->text();
  }
  return all;
}

// The one warning with this code.
template <typename Warnings>
std::string said(const Warnings& warnings, docv1::WarningCode code) {
  std::vector<std::string> messages;
  for (const auto& warning : warnings) {
    if (warning.code() == code) messages.push_back(warning.message());
  }
  require_equal(messages.size(), size_t{1}, "one warning with " + docv1::WarningCode_Name(code));
  return messages.front();
}

// Whether each page went out with its label.
bool are_labelled(const Stream& stream) {
  return std::ranges::all_of(stream.pages, [](const parsev1::PageData& page) {
    return page.page_meta().has_page_label();
  });
}

// Whether the stream says that a page lacks what the catalog has for it.
bool leaves_the_catalog_out(const Stream& stream) {
  return std::ranges::contains(stream.complete.omitted_steps(),
                               static_cast<int>(parsev1::STREAM_OMITTED_STEP_PDF_CATALOG));
}

const std::string kAsked =
    "pdf inspector classified the document as text-based; the request asked for recognition on "
    "every page in place of the embedded layer";

parsev1::ConvertDocumentOptions forced() {
  parsev1::ConvertDocumentOptions options;
  options.set_force_ocr(true);
  return options;
}

parsev1::DocumentChunk forced_chunk() {
  parsev1::DocumentChunk chunk;
  chunk.set_force_ocr(true);
  return chunk;
}

void verify_a_forced_conversion_reads_the_pixels() {
  Bench bench;
  parsev1::ConvertDocumentResponse response;
  const grpc::Status status = bench.convert(forced(), &response);
  require(status.ok(), "the parse failed: " + status.error_message());
  const docv1::Document& document = response.document().doc();
  require_equal(words(document), std::string("pixels of page 1 | pixels of page 2"),
                "both pages are recognized");
  require_equal(said(document.warnings(), docv1::WARNING_CODE_ROUTED_TO_CV), kAsked,
                "and the document says why its text layer was not taken");
  require_equal(document.source_meta().title(), std::string("what the file calls itself"),
                "what the file says of itself is kept");
}

// The request settles where the document goes, so its pages wait for nothing
// the inspector has to say.
void verify_a_forced_stream_reads_the_pixels_at_once() {
  Bench bench;
  bench.inspector.hold();
  const Stream stream = bench.stream(forced_chunk(), [&bench](size_t pages) {
    if (pages == kPages) bench.inspector.release();
  });
  require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
  require_equal(stream.pages.size(), size_t{kPages}, "each page goes out once");
  require_equal(words(stream.pages[0]), std::string("pixels of page 1"), "page 1 is recognized");
  require_equal(words(stream.pages[1]), std::string("pixels of page 2"), "page 2 is recognized");
  require(stream.documents.empty(), "the inspector's own document is not sent");
  require_equal(said(stream.complete.typed_warnings(), docv1::WARNING_CODE_ROUTED_TO_CV), kAsked,
                "and the end says why");
  require_equal(stream.complete.source_meta().title(), std::string("what the file calls itself"),
                "what the file says of itself is kept");
}

void verify_a_forced_stream_outlives_the_inspector() {
  Bench bench(/*inspector_fails=*/true);
  const Stream stream = bench.stream(forced_chunk());
  require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
  require_equal(stream.pages.size(), size_t{kPages}, "both pages are recognized all the same");
  require_equal(said(stream.complete.typed_warnings(), docv1::WARNING_CODE_COLLECTOR_FALLBACK),
                std::string("pdf collector failed (pdf collector: the inspector broke); the CV "
                            "path was already reading the document on the request's demand that "
                            "every page be recognized"),
                "and the end says what failed beside them");
}

// Where a text leads that is a link as a whole.
std::string link_of(const docv1::BaseTextItem& item) {
  return grparse::text_base_of(item)->hyperlink();
}

// Has the backend know the file: its title and a link all over page 2, but no
// printed numbers.
void teach(ScopedPdfBackend* pdfs) {
  std::vector<FakePdfPage> pages = {text_page({"one"}), text_page({"two"})};
  auto& link = pages[1].hyperlinks.emplace_back();
  link.set_uri(kLearnedLink);
  link.mutable_bbox()->set_x1(612);
  link.mutable_bbox()->set_y1(792);
  pdfs->backend().add_document(kPdf, pages);
  FakePdfCatalog catalog;
  catalog.meta.emplace().set_title("what the backend reads");
  pdfs->backend().add_catalog(kPdf, catalog);
}

// The PDF backend says what the file says of itself when the inspector cannot.
// It is asked while the pages are read or after the last of them, and the
// stream ends either way.
void verify_a_backend_stands_in_for_the_inspector() {
  ScopedPdfBackend pdfs;
  teach(&pdfs);
  for (const bool late : {false, true}) {
    for (int round = 0; round < 10; ++round) {
      Bench bench(/*inspector_fails=*/true);
      if (late) bench.inspector.hold();
      parsev1::DocumentChunk chunk = forced_chunk();
      chunk.set_repair_delta(round % 2 == 0);
      const Stream stream = bench.stream(chunk, [&bench](size_t pages) {
        if (pages == kPages) bench.inspector.release();
      });
      require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
      require_equal(stream.pages.size(), size_t{kPages}, "each page goes out once");
      require_equal(stream.complete.source_meta().title(), std::string("what the backend reads"),
                    "and the end carries the backend's answer");
      const bool linked = grparse::text_base_of(stream.pages[1].texts(0))->spans_size() == 1;
      require(!(late && linked), "a page that has gone out gets no link");
      require_equal(leaves_the_catalog_out(stream), !linked && !chunk.repair_delta(),
                    "the end names a link that nothing carries");
    }
  }
}

// One worker, and room for one task to wait: the worker is with the inspector
// and the passes over the finished pages wait for it, so there is no place
// left to ask the backend. The stream ends all the same and says so.
void verify_a_full_queue_leaves_the_backend_unasked() {
  ScopedPdfBackend pdfs;
  pdfs.backend().add_document(kPdf, {text_page({"one"}), text_page({"two"})});
  FakePdfCatalog catalog;
  catalog.meta.emplace().set_title("what the backend reads");
  pdfs.backend().add_catalog(kPdf, catalog);
  Bench bench(/*inspector_fails=*/true, {},
              {.executor = {.workers = 1, .queue_capacity = 1}});
  bench.inspector.hold();
  const Stream stream = bench.stream(forced_chunk(), [&bench](size_t pages) {
    if (pages != kPages) return;
    wait_until([&bench] { return bench.inspector.asked(); }, "the inspector was not asked");
    wait_until([&bench] { return bench.streaming.queued_stream_tasks() == 1; },
               "nothing waits for the worker");
    bench.inspector.release();
  });
  require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
  require_equal(stream.pages.size(), size_t{kPages}, "each page goes out once");
  require(!stream.complete.source_meta().has_title(), "nobody could say what the file is called");
  require(std::ranges::contains(stream.complete.warnings(),
                                "PDF catalog not read: the stream worker queue is full "
                                "(GRPARSE_STREAM_QUEUE)"),
          "and the end says why");
}

// Recognition owns what a forced stream delivers. When it fails too, the
// stream ends with its reason, also when the inspector failed first.
void verify_a_forced_stream_ends_with_the_reason_of_recognition() {
  std::function<bool()> inspector_failed;
  Bench bench(/*inspector_fails=*/true, [&inspector_failed] {
    wait_until(inspector_failed, "the inspector did not fail");
    std::this_thread::sleep_for(100ms);  // The stream hears of it.
    throw std::invalid_argument("the pages cannot be opened");
  });
  inspector_failed = [&bench] { return bench.inspector.failed(); };
  const Stream stream = bench.stream(forced_chunk());
  require(stream.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              stream.status.error_message().contains("the pages cannot be opened"),
          "the stream ends with: " + stream.status.error_message());
}

// Pages that go out before the inspector has answered get their labels on
// the repair event. A client that turned that event off is told what it does
// not get.
void verify_what_the_inspector_says_too_late_is_repaired_or_named() {
  const auto on_pages = [](const Stream& stream) {
    std::string labels;
    for (const auto& page : stream.pages) labels += "[" + page.page_meta().page_label() + "]";
    return labels;
  };
  const auto on_repair = [](const Stream& stream) {
    std::string labels;
    for (int page_no = 1; page_no <= kPages; ++page_no) {
      const auto page = stream.repair.pages().find(page_no);
      if (page != stream.repair.pages().end()) labels += "[" + page->second.page_label() + "]";
    }
    return labels;
  };
  const auto ask = [](Bench& bench, parsev1::DocumentChunk chunk) {
    bench.inspector.hold();
    Stream stream = bench.stream(std::move(chunk), [&bench](size_t pages) {
      if (pages == kPages) bench.inspector.release();
    });
    require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
    return stream;
  };
  Bench bench;
  const Stream repaired = ask(bench, forced_chunk());
  require_equal(on_pages(repaired), std::string("[][]"), "no page waits for its label");
  require_equal(on_repair(repaired), std::string("[p.1][p.2]"), "the repair event has them");
  require(!leaves_the_catalog_out(repaired), "nothing is left out");

  parsev1::DocumentChunk no_repair = forced_chunk();
  no_repair.set_repair_delta(false);
  const Stream unrepaired = ask(bench, no_repair);
  require_equal(on_pages(unrepaired), std::string("[][]"), "no page waits for its label");
  require(leaves_the_catalog_out(unrepaired), "and the end says that nothing carries them");

  Bench unlabelled;
  unlabelled.inspector.leave_labels_out();
  const Stream nothing_said = ask(unlabelled, no_repair);
  require_equal(nothing_said.complete.source_meta().title(),
                std::string("what the file calls itself"), "the late answer was read");
  require(!leaves_the_catalog_out(nothing_said),
          "a file that says nothing of its pages leaves nothing out");

  Bench unread(/*inspector_fails=*/true);
  require(!leaves_the_catalog_out(ask(unread, no_repair)), "nor does one whose inspector fails");

  // What the inspector said before it failed is still true, also when a backend
  // is asked in its place, whether that knows the file or not.
  struct Backend {
    bool is_there = false;
    std::string title;
  };
  for (const Backend& backend :
       {Backend{}, Backend{true, ""}, Backend{true, "what the backend reads"}}) {
    std::optional<ScopedPdfBackend> pdfs;
    if (backend.is_there) pdfs.emplace();
    if (!backend.title.empty()) teach(&*pdfs);
    Bench broken_off(/*inspector_fails=*/true);
    broken_off.inspector.describe_first();
    const Stream half_read = ask(broken_off, forced_chunk());
    require_equal(on_pages(half_read), std::string("[][]"), "no page waits for its label");
    require_equal(on_repair(half_read), std::string("[p.1][p.2]"),
                  "the repair event has what was said");
    require_equal(half_read.complete.source_meta().title(), backend.title,
                  "the backend answers if it can");
    require(leaves_the_catalog_out(ask(broken_off, no_repair)),
            "and without it the end says that nothing carries it");
  }

  parsev1::DocumentChunk plain;
  plain.set_repair_delta(false);
  const Stream text_layer = bench.stream(plain);
  require(text_layer.status.ok(), "the stream failed: " + text_layer.status.error_message());
  require(!leaves_the_catalog_out(text_layer), "the inspector's own pages leave nothing out");
}

// When the pages of a stream go out.
enum class Labels {
  kOfTheDocument,  // After the inspector has answered.
  kOfTheMetadata,  // While it reads, after it has said what the file says of them.
  kOfTheMetadataAlone,  // Then, and it fails when they are out.
};

// A stream whose pages have their labels. How soon the stream hears of them is
// up to the machine, so the pages are held back longer each time until it has.
// `check` looks at every stream on the way there. The request asks for the pages
// from `first` to `last`, and the file says something of all it has.
Stream labelled_stream(Labels labels, bool repair,
                       const std::function<void(const Stream&)>& check, int first = 1,
                       int last = kPages) {
  const auto asked_for = static_cast<size_t>(last - first + 1);
  for (auto patience = 50ms;; patience *= 2) {
    std::function<bool()> said_so;
    Bench bench(/*inspector_fails=*/labels == Labels::kOfTheMetadataAlone, [&said_so, patience] {
      wait_until(said_so, "the inspector did not say so");
      std::this_thread::sleep_for(patience);
    });
    if (labels != Labels::kOfTheDocument) bench.inspector.hold_after_the_metadata();
    said_so = [&bench, labels] {
      return labels == Labels::kOfTheDocument ? bench.inspector.answered()
                                              : bench.inspector.described();
    };
    parsev1::DocumentChunk chunk = forced_chunk();
    chunk.set_repair_delta(repair);
    chunk.mutable_options()->mutable_page_range()->set_start(first);
    chunk.mutable_options()->mutable_page_range()->set_end(last);
    Stream stream = bench.stream(chunk, [&bench, asked_for](size_t pages) {
      if (pages == asked_for) bench.inspector.release();
    });
    require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
    require_equal(stream.pages.size(), asked_for, "each page goes out once");
    require_equal(stream.pages.front().page_number(), first, "from the first on");
    check(stream);
    if (are_labelled(stream)) return stream;
    require(patience < 3s, "no page ever had its label");
  }
}

// Nor do the pages nobody asked for, which never go out.
void verify_pages_that_have_their_labels_lack_nothing() {
  const auto check = [](const Stream& stream) {
    require_equal(leaves_the_catalog_out(stream), !are_labelled(stream),
                  "the end names what a page lacks, and only that");
  };
  for (const Labels labels :
       {Labels::kOfTheDocument, Labels::kOfTheMetadata, Labels::kOfTheMetadataAlone}) {
    labelled_stream(labels, /*repair=*/false, check);
    labelled_stream(labels, /*repair=*/false, check, kPages, kPages);
    labelled_stream(labels, /*repair=*/false, check, 1, 1);
  }
}

// The backend that is asked in place of an inspector that broke off knows more
// than the labels the pages went out with: a link on page 2.
void verify_a_link_later_than_the_labels_is_repaired_or_named() {
  ScopedPdfBackend pdfs;
  teach(&pdfs);
  const auto check = [](const Stream& stream) {
    require(leaves_the_catalog_out(stream), "the end names the link that nothing carries");
  };
  labelled_stream(Labels::kOfTheMetadataAlone, /*repair=*/false, check);
  const Stream repaired =
      labelled_stream(Labels::kOfTheMetadataAlone, /*repair=*/true, [](const Stream& stream) {
        require(!leaves_the_catalog_out(stream), "with a repair event nothing is left out");
      });
  int linked = 0;
  for (const docv1::BaseTextItem& item : repaired.repair.texts()) {
    linked += grparse::text_base_of(item)->spans_size();
  }
  require_equal(linked, 1, "the repair event has the link");
}

// Pages that are ready when the inspector has broken off wait for the backend.
// They have what either said of them, and where both did it is the backend's
// word that counts, as in ConvertSource.
void verify_a_page_has_what_backend_and_inspector_said() {
  ScopedPdfBackend pdfs;
  teach(&pdfs);
  for (auto patience = 50ms;; patience *= 2) {
    std::function<bool()> broken_off;
    Bench bench(/*inspector_fails=*/true, [&broken_off, patience] {
      wait_until(broken_off, "the inspector did not fail");
      std::this_thread::sleep_for(patience);
    });
    broken_off = [&bench] { return bench.inspector.failed(); };
    bench.inspector.describe_first();
    bench.inspector.link_to("https://example.invalid/before-it-failed");
    const Stream stream = bench.stream(forced_chunk());
    require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
    require_equal(stream.pages.size(), size_t{kPages}, "each page goes out once");
    // How soon the stream hears that the inspector failed is up to the machine.
    if (link_of(stream.pages[1].texts(0)) == kLearnedLink) {
      require(are_labelled(stream), "the pages have the inspector's labels too");
      parsev1::ConvertDocumentResponse response;
      const grpc::Status status = bench.convert(forced(), &response);
      require(status.ok(), "the parse failed: " + status.error_message());
      require_equal(link_of(response.document().doc().texts(1)), kLearnedLink,
                    "ConvertSource takes the same link");
      return;
    }
    require(patience < 3s, "no page ever had the backend's link");
  }
}

// The same bench without the option: the text layer is what comes back.
void verify_a_plain_request_takes_the_text_layer() {
  Bench bench;
  parsev1::ConvertDocumentResponse response;
  const grpc::Status status = bench.convert({}, &response);
  require(status.ok(), "the parse failed: " + status.error_message());
  require_equal(words(response.document().doc()),
                std::string("text layer of page 1 | text layer of page 2"), "a unary call");
  const Stream stream = bench.stream({});
  require(stream.status.ok(), "the stream failed: " + stream.status.error_message());
  require_equal(stream.documents.size(), size_t{1}, "the stream sends the inspector's document");
  require_equal(words(stream.documents.front()),
                std::string("text layer of page 1 | text layer of page 2"), "a stream");
}

// A pipeline that runs no model and the demand to recognize every page
// contradict each other, also when a stream makes the one in its options and
// the other beside them.
void verify_the_model_free_pipeline_refuses_it() {
  const auto require_refused = [](const grpc::Status& status, const std::string& call) {
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("'force_ocr'") &&
                status.error_message().contains("NATIVE"),
            call + " names the two options: " + status.error_message());
  };
  Bench bench;
  parsev1::ConvertDocumentOptions options = forced();
  options.set_pipeline(parsev1::PROCESSING_PIPELINE_NATIVE);
  parsev1::ConvertDocumentResponse response;
  require_refused(bench.convert(options, &response), "a unary call");
  parsev1::DocumentChunk chunk;
  *chunk.mutable_options() = options;
  require_refused(bench.stream(chunk).status, "a stream");
  chunk.mutable_options()->clear_force_ocr();
  chunk.set_force_ocr(true);
  require_refused(bench.stream(chunk).status, "a stream that has them in two places");
}

// The options of a stream are judged with what its chunk sets beside them, as
// one request: the collector asked for here reads no range of pages, and used
// to read them all.
void verify_a_stream_is_judged_as_one_request() {
  Bench bench;
  parsev1::DocumentChunk chunk;
  chunk.add_collectors(parsev1::COLLECTOR_UNLIMITED_OCR);
  chunk.mutable_options()->mutable_page_range()->set_start(1);
  chunk.mutable_options()->mutable_page_range()->set_end(2);
  const grpc::Status status = bench.stream(chunk).status;
  require(status.error_code() == grpc::StatusCode::UNIMPLEMENTED &&
              status.error_message().contains("page_range"),
          "the stream names the option it cannot follow: " + status.error_message());
}

}  // namespace

int main() {
  return run_test_main("forced-recognition-test",
                       {
                           verify_a_forced_conversion_reads_the_pixels,
                           verify_a_forced_stream_reads_the_pixels_at_once,
                           verify_a_forced_stream_outlives_the_inspector,
                           verify_a_backend_stands_in_for_the_inspector,
                           verify_a_full_queue_leaves_the_backend_unasked,
                           verify_a_forced_stream_ends_with_the_reason_of_recognition,
                           verify_what_the_inspector_says_too_late_is_repaired_or_named,
                           verify_pages_that_have_their_labels_lack_nothing,
                           verify_a_link_later_than_the_labels_is_repaired_or_named,
                           verify_a_page_has_what_backend_and_inspector_said,
                           verify_a_plain_request_takes_the_text_layer,
                           verify_the_model_free_pipeline_refuses_it,
                           verify_a_stream_is_judged_as_one_request,
                       });
}
