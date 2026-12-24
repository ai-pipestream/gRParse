// The streamed PDF fast path: the collector's Document, its pages one by one,
// and their previews.

#include "cases.h"
#include "pdf.h"

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "grparse/document_geometry.h"
#include "grparse/document_passwords.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"

namespace streaming_service_test {

void verify_streaming_pdf_fast_path_emits_the_collector_document() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {});
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(inspector_server.target());
  require(run.status.ok(), "fast-path stream failed: " + run.status.error_message());
  require(run.recognizer_calls == 0, "the streamed fast path must not touch the recognizer");
  require(run.events.size() == 2, "one collector document event, then the complete event");
  require(run.events.at(0).has_collector_document() &&
              run.events.at(0).collector_document().collector() ==
                  pipestream::parse::v1::COLLECTOR_PDF &&
              run.events.at(0).collector_document().document().texts(0).text().base().text() ==
                  "from pdf inspector",
          "the collector document event carries the inspector's fold");
  require(run.events.at(1).has_complete(), "the stream closes with the complete event");
}

// The routed text PDF must stream like a rasterized one: a page event per
// page carrying the collector's items in reading order, before the whole
// document and the terminal event. A stream consumer that only renders
// pages otherwise sees nothing for every text-based PDF.
void verify_streaming_pdf_fast_path_projects_pages() {
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(inspector_server.target());
  require(run.status.ok(), "paged fast-path stream failed: " + run.status.error_message());
  require(run.recognizer_calls == 0, "the projected fast path must not touch the recognizer");
  require(run.events.size() == 4,
          "two page events, the collector document, then complete; got " +
              std::to_string(run.events.size()));
  for (const auto& event : run.events) {
    require(event.total_pages() == 2, "every event names the projected page count");
  }
  const auto& first = run.events.at(0);
  require(first.has_page() && first.page().page_number() == 1, "page 1 streams first");
  require(first.page().page_meta().size().width() == 612 &&
              first.page().page_meta().page_no() == 1,
          "page metadata comes from the collector's page map");
  require(first.page().texts_size() == 1 &&
              first.page().texts(0).text().base().text() == "from pdf inspector" &&
              first.page().texts(0).text().base().prov(0).bbox().l() == 10,
          "page 1 carries its text with the collector's box");
  require(first.page().text_offsets_size() == 1 &&
              first.page().text_offsets(0).self_ref() == "#/texts/0" &&
              first.page().text_offsets(0).utf_end() == 18 &&
              first.page().text_offsets(0).source() ==
                  pipestream::parse::v1::TEXT_SOURCE_DIGITAL_PDF,
          "text offsets index the collector's digital text");
  require(first.page().body_order_size() == 1 &&
              first.page().body_order(0).ref() == "#/texts/0",
          "page 1 body order names its one item");
  const auto& second = run.events.at(1);
  require(second.has_page() && second.page().page_number() == 2, "page 2 streams second");
  require(second.page().texts_size() == 1 && second.page().pictures_size() == 1 &&
              second.page().tables_size() == 1,
          "page 2 carries its heading, its picture, and the page-less table that follows them");
  require(second.page().text_offsets(0).utf_start() == 18,
          "offsets continue across pages");
  require(second.page().body_order_size() == 3 &&
              second.page().body_order(0).ref() == "#/texts/1" &&
              second.page().body_order(1).ref() == "#/pictures/0" &&
              second.page().body_order(2).ref() == "#/tables/0",
          "page 2 body order follows the body tree");
  require(run.events.at(2).has_collector_document() &&
              run.events.at(2).collector_document().document().texts_size() == 2,
          "the whole document still follows the pages");
  require(run.events.at(3).has_complete(), "the stream closes with the complete event");
}

namespace {

void add_two_page_pdf(grparse_test::FakePdfBackend& backend) {
  backend.add_document(kTwoPagePdf, {grparse_test::text_page({"Hello"}),
                                     grparse_test::text_page({"Hello"})});
}

}  // namespace

// With previews on, the routed text PDF streams its pages with a rendered
// preview under the boxes, exactly as the CV path does; the whole document
// that follows carries the same previews on its page map.
void verify_streaming_pdf_fast_path_renders_previews() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_two_page_pdf(pdf_backend.backend());
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run =
      run_stream_pdf(inspector_server.target(), /*capture_page_images=*/true, kTwoPagePdf);
  require(run.status.ok(), "preview fast-path stream failed: " + run.status.error_message());
  require(run.recognizer_calls == 0, "previews never touch the recognizer");
  require(run.events.size() == 4, "two pages, the document, complete");
  for (const int index : {0, 1}) {
    const auto& meta = run.events.at(index).page().page_meta();
    require(meta.has_image() && meta.image().mimetype() == "image/png" &&
                meta.image().size().height() > 0,
            "page " + std::to_string(index + 1) + " streams with its preview");
    require(meta.size().width() == 612, "the collector's page size rides beside the preview");
  }
  const auto& document = run.events.at(2).collector_document().document();
  require(document.pages().at(2).has_image(), "the whole document carries the previews too");
  require(pdf_backend.backend().opens() == 1,
          "both streamed pages share one preview session open");
}

// With previews off nothing is rendered: the fast path stays the fast path.
void verify_streaming_pdf_fast_path_skips_previews_when_off() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_two_page_pdf(pdf_backend.backend());
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run =
      run_stream_pdf(inspector_server.target(), /*capture_page_images=*/false, kTwoPagePdf);
  require(run.status.ok(), "stream failed: " + run.status.error_message());
  require(!run.events.at(0).page().page_meta().has_image(), "no preview was asked for");
  require(pdf_backend.backend().render_calls() == 0, "nothing was rendered");
}

namespace {

// The typed preview failures among `warnings`: what a caller that asked for
// page images reads to learn which ones it did not get.
std::vector<docv1::CollectorWarning> preview_failures(
    const google::protobuf::RepeatedPtrField<docv1::CollectorWarning>& warnings) {
  std::vector<docv1::CollectorWarning> failures;
  for (const docv1::CollectorWarning& warning : warnings) {
    if (warning.code() == docv1::WARNING_CODE_PAGE_PREVIEW_FAILED) failures.push_back(warning);
  }
  return failures;
}

}  // namespace

// A unary parse that asked for page images and lost one says which: the
// response is still OK, the pages that rendered keep their images, and the
// document carries a typed warning naming the page that has none.
void verify_unary_pdf_fast_path_names_the_page_without_a_preview() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_two_page_pdf(pdf_backend.backend());
  pdf_backend.backend().fail_renders_of_page(1);
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run =
      run_unary_pdf(inspector_server.target(), /*page_images=*/true, kTwoPagePdf);
  require(run.status.ok(), "a lost preview must not fail the parse: " + run.status.error_message());
  const auto& document = run.response.response().document().doc();
  require(document.pages().at(1).has_image(), "the page that rendered carries its image");
  require(!document.pages().at(2).has_image(), "the page that failed carries none");
  const auto failures = preview_failures(document.warnings());
  require_equal(failures.size(), size_t{1}, "one typed warning for the one missing page image");
  require(failures.front().has_page_no() && failures.front().page_no() == 2,
          "the warning names the page without an image");
  require(failures.front().source().collector() == "pdf",
          "the warning rides the leg whose document lost the image");
  require(!failures.front().message().empty(), "the warning keeps words for a person");
}

// A unary parse whose document could not be opened for rendering at all is
// told once, about the document, instead of once for every page.
void verify_unary_pdf_fast_path_says_when_no_preview_could_be_rendered() {
  grparse_test::ScopedPdfBackend pdf_backend;
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run =
      run_unary_pdf(inspector_server.target(), /*page_images=*/true, kTwoPagePdf);
  require(run.status.ok(), "missing previews must not fail the parse: " +
                               run.status.error_message());
  const auto& document = run.response.response().document().doc();
  require(!document.pages().at(1).has_image() && !document.pages().at(2).has_image(),
          "no page carries an image");
  const auto failures = preview_failures(document.warnings());
  require_equal(failures.size(), size_t{1}, "one typed warning about the document");
  require(!failures.front().has_page_no(), "a document that never opened names no page");
}

// An encrypted PDF the inspector read with the request's password gets its
// page images rendered with the same password.
void verify_unary_pdf_fast_path_renders_previews_of_an_encrypted_pdf() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_two_page_pdf(pdf_backend.backend());
  pdf_backend.backend().require_password(kTwoPagePdf, "open-sesame");
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const UnaryPdfRun run = run_unary_pdf(inspector_server.target(), /*page_images=*/true,
                                        kTwoPagePdf, "open-sesame");
  require(run.status.ok(), "encrypted fast-path parse failed: " + run.status.error_message());
  const auto& document = run.response.response().document().doc();
  require(preview_failures(document.warnings()).empty(),
          "the request's password opens the document for previews");
  require(document.pages().at(1).has_image() && document.pages().at(2).has_image(),
          "both pages of the encrypted document carry their images");
}

// A stream's call carries the password as well. One that is too long is the
// caller's mistake and ends the stream.
void verify_streaming_pdf_fast_path_renders_previews_of_an_encrypted_pdf() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_two_page_pdf(pdf_backend.backend());
  pdf_backend.backend().require_password(kTwoPagePdf, "open-sesame");
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const auto run_with = [&inspector_server](const std::string& password) {
    return run_stream_pdf(inspector_server.target(), /*capture_page_images=*/true, kTwoPagePdf, {},
                          false, std::nullopt, {}, false, password);
  };
  const StreamPdfRun run = run_with("open-sesame");
  require(run.status.ok(), "encrypted fast-path stream failed: " + run.status.error_message());
  require(run.events.at(0).page().page_meta().has_image() &&
              run.events.at(1).page().page_meta().has_image(),
          "both pages of the encrypted document stream with their images");
  const grpc::Status refused =
      run_with(std::string(grparse::kMaxDocumentPasswordBytes + 1, 'x')).status;
  require(refused.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              refused.error_message().starts_with("StreamProcessDocument: a document-password "),
          "a password over the bound is refused by name: " + refused.error_message());
}

// The streamed fast path reports the same loss: the collector document that
// follows the pages carries the typed warning for the page with no preview.
void verify_streaming_pdf_fast_path_names_the_page_without_a_preview() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_two_page_pdf(pdf_backend.backend());
  pdf_backend.backend().fail_renders_of_page(1);
  FakePdfInspector inspector(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*paged_document=*/true);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run =
      run_stream_pdf(inspector_server.target(), /*capture_page_images=*/true, kTwoPagePdf);
  require(run.status.ok(), "a lost preview must not fail the stream: " +
                               run.status.error_message());
  require(run.events.size() == 4, "two pages, the document, complete");
  require(run.events.at(0).page().page_meta().has_image(), "page one streams with its preview");
  require(!run.events.at(1).page().page_meta().has_image(), "page two streams without one");
  const auto& collector_document = run.events.at(2).collector_document();
  const auto failures = preview_failures(collector_document.typed_warnings());
  require_equal(failures.size(), size_t{1}, "one typed warning for the one missing preview");
  require(failures.front().has_page_no() && failures.front().page_no() == 2,
          "the warning names the page without a preview");
  require(collector_document.warnings_size() == collector_document.typed_warnings_size(),
          "the typed warning has its words beside it");
}

namespace {

// Serves the inspector's page-document contract for a three-page text
// document: each page's markdown, then its slice of the fold, then the
// whole fold and the trailer. After page one's slice it waits until the
// test says the client has read page one, so a gRParse that buffered the
// fast path until the Document arrived would hold page one behind the wait
// and the gate would time out.
class SlicingPdfInspector final : public pdfv1::PdfParseService::Service {
 public:
  // needs_ocr_page: the one page whose own pass asks for recognition, 0
  // for none.
  explicit SlicingPdfInspector(uint32_t needs_ocr_page = 0) : needs_ocr_page_(needs_ocr_page) {}

  // The first two pages have a link to `uri` over their left upper corner. The
  // inspector has put that of page one on the last word there, which is on the
  // first of the three lines that its text has a box around.
  void link_pages(std::string uri) { linked_to_ = std::move(uri); }
  // Ends the call with an error in place of the Document and the trailer.
  void fail_after_the_pages() { fails_ = true; }

  void first_page_read() {
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      first_page_read_ = true;
    }
    condition_.notify_all();
  }

  bool opened() {
    const std::lock_guard<std::mutex> lock(mutex_);
    return opened_;
  }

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
    if (!linked_to_.empty()) {
      event.Clear();
      for (const uint32_t page_no : {1U, 2U}) {
        pdfv1::LinkTarget* link = event.mutable_metadata()->add_links();
        link->set_page_no(page_no);
        link->set_uri(linked_to_);
        link->mutable_rect()->set_y(700);
        link->mutable_rect()->set_width(200);
        link->mutable_rect()->set_height(92);
      }
      stream->Write(event);
    }
    docv1::Document whole;
    whole.mutable_body()->set_self_ref("#/body");
    whole.mutable_furniture()->set_self_ref("#/furniture");
    for (const uint32_t page_no : {1U, 2U, 3U}) {
      const std::string text = "inspector page " + std::to_string(page_no);
      event.Clear();
      event.mutable_page()->set_page_no(page_no);
      event.mutable_page()->set_markdown(text);
      event.mutable_page()->set_needs_ocr(page_no == needs_ocr_page_);
      stream->Write(event);
      docv1::Document slice;
      slice.mutable_body()->set_self_ref("#/body");
      slice.mutable_furniture()->set_self_ref("#/furniture");
      const std::string self_ref = "#/texts/" + std::to_string(page_no - 1);
      auto* base = slice.add_texts()->mutable_text()->mutable_base();
      base->set_self_ref(self_ref);
      base->mutable_parent()->set_ref("#/body");
      base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
      base->set_text(text);
      base->add_prov()->set_page_no(static_cast<int>(page_no));
      slice.mutable_body()->add_children()->set_ref(self_ref);
      auto& page = (*slice.mutable_pages())[static_cast<int>(page_no)];
      page.set_page_no(static_cast<int>(page_no));
      if (!linked_to_.empty()) {
        page.mutable_size()->set_width(612);
        page.mutable_size()->set_height(792);
        docv1::BoundingBox* box = base->mutable_prov(0)->mutable_bbox();
        box->set_t(10);
        box->set_r(600);
        box->set_b(50);
        box->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
        if (page_no == 1) {
          page.set_page_label("i");
          docv1::InlineSpan* span = base->add_spans();
          span->mutable_range()->set_start(15);
          span->mutable_range()->set_end(16);
          span->set_hyperlink(linked_to_);
        }
      }
      *whole.add_texts() = slice.texts(0);
      whole.mutable_body()->add_children()->set_ref(self_ref);
      (*whole.mutable_pages())[static_cast<int>(page_no)] = page;
      if (page_documents) {
        event.Clear();
        event.mutable_page_document()->set_page_no(page_no);
        *event.mutable_page_document()->mutable_document() = std::move(slice);
        stream->Write(event);
      }
      if (page_no == 1) {
        std::unique_lock<std::mutex> lock(mutex_);
        opened_ = condition_.wait_for(lock, 5s, [this] { return first_page_read_; });
      }
    }
    if (fails_) return grpc::Status(grpc::StatusCode::INTERNAL, "inspector down");
    event.Clear();
    *event.mutable_document() = std::move(whole);
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_pages_extracted(3);
    if (needs_ocr_page_ != 0) {
      event.mutable_status()->add_extraction_ocr_reasons()->set_page(needs_ocr_page_);
    }
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  const uint32_t needs_ocr_page_;
  std::string linked_to_;
  bool fails_ = false;
  std::mutex mutex_;
  std::condition_variable condition_;
  bool first_page_read_ = false;
  bool opened_ = false;
};

}  // namespace

// A text PDF's fast path streams page by page: page one reaches the client
// while the inspector is still reading page two, every page goes out once
// with continuous offsets, and the whole Document follows the pages
// without projecting them a second time.
void verify_streaming_pdf_fast_path_streams_page_by_page() {
  SlicingPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(
      inspector_server.target(), false, "%PDF-in-memory",
      [&inspector](const pipestream::parse::v1::DocumentStreamEvent& event) {
        if (event.has_page() && event.page().page_number() == 1) inspector.first_page_read();
      });
  require(run.status.ok(), "streamed fast path failed: " + run.status.error_message());
  require(inspector.opened(), "page one must reach the client while the inspector reads on");
  require(run.recognizer_calls == 0, "the fast path never recognizes");
  require(run.events.size() == 5,
          "three page events, the collector document, then complete; got " +
              std::to_string(run.events.size()));
  uint64_t offset = 0;
  for (int index = 0; index < 3; ++index) {
    const auto& event = run.events.at(index);
    require(event.has_page() && event.page().page_number() == index + 1,
            "the inspector's pages stream in order, once each");
    require(event.total_pages() == 3, "every page event names the document's page count");
    require(event.page().texts_size() == 1 &&
                event.page().texts(0).text().base().text() ==
                    "inspector page " + std::to_string(index + 1),
            "each page carries its own slice");
    require(event.page().text_offsets(0).utf_start() == offset, "offsets continue across pages");
    offset = event.page().text_offsets(0).utf_end();
  }
  require(run.events.at(3).has_collector_document() &&
              run.events.at(3).collector_document().document().texts_size() == 3,
          "the whole document follows the pages");
  require(run.events.at(4).has_complete(), "the stream closes with the complete event");
}

// A page whose own pass asks for recognition ends the run: the pages before
// it have already streamed from the text layer, and recognition takes over
// from it with the next page number, the next free refs and the offsets
// where the run left them. The complete event says which pages came from
// where.
void verify_streaming_pdf_hands_the_rest_to_the_cv_path() {
  SlicingPdfInspector inspector(/*needs_ocr_page=*/2);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(
      inspector_server.target(), false, "%PDF-in-memory",
      [&inspector](const pipestream::parse::v1::DocumentStreamEvent& event) {
        if (event.has_page() && event.page().page_number() == 1) inspector.first_page_read();
      });
  require(run.status.ok(), "the handed-over stream failed: " + run.status.error_message());
  require(inspector.opened(), "page one streamed before the inspector finished");
  require(run.events.size() == 4, "three page events then complete; got " +
                                      std::to_string(run.events.size()));
  const auto& first = run.events.at(0).page();
  require(first.page_number() == 1 && first.texts(0).text().base().text() == "inspector page 1",
          "page one is the inspector's");
  require(first.texts(0).text().base().self_ref() == "#/texts/0", "page one keeps its ref");
  const auto& second = run.events.at(1).page();
  require(second.page_number() == 2 && second.texts_size() >= 1, "page two is recognized");
  require(second.texts(0).text().base().self_ref() == "#/texts/1",
          "recognition takes the next free ref");
  require(second.text_offsets(0).utf_start() >= first.text_offsets(0).utf_end(),
          "recognition continues the offsets");
  const auto& third = run.events.at(2).page();
  require(third.page_number() == 3 && third.texts(0).text().base().text() == "native-three",
          "page three reads its embedded layer on the CV path");
  require(run.recognizer_calls == 1, "only the page that asked for it is recognized");
  for (const auto& event : run.events) {
    require(event.total_pages() == 3, "every event names three pages");
  }
  const auto& complete = run.events.back().complete();
  require(std::ranges::any_of(complete.warnings(),
                              [](const std::string& warning) {
                                return warning.find("pages 1-1 streamed") != std::string::npos;
                              }),
          "the complete event says which pages came from the text layer");
  require(complete.typed_warnings_size() == complete.warnings_size(),
          "every warning on the complete event has its typed twin");
  for (int index = 0; index < complete.warnings_size(); ++index) {
    require(complete.typed_warnings(index).message() == complete.warnings(index),
            "the typed twins keep the order and the words");
    require(complete.typed_warnings(index).source().collector() == "grparse-cv",
            "the CV path is the source of the complete event's warnings");
  }
}

// The inspector's pages have its links on their words already, and their
// labels. At the end the links of the file go only on the pages that
// recognition read, whether the inspector lists them or, when it fails, the PDF
// backend. Without a repair event nothing is missing that was on time.
void verify_streaming_pdf_leaves_the_links_of_the_inspector_s_pages_alone() {
  const std::string address = "https://example.invalid/notes";
  grparse_test::FakePdfPage linked = grparse_test::text_page({"Linked"});
  grparse_test::pdfv1::Hyperlink link;
  link.set_uri(address);
  link.mutable_bbox()->set_y0(700);
  link.mutable_bbox()->set_x1(200);
  link.mutable_bbox()->set_y1(792);
  linked.hyperlinks.push_back(link);
  grparse_test::ScopedPdfBackend pdf_backend;
  pdf_backend.backend().add_document("%PDF-in-memory",
                                     {linked, linked, grparse_test::text_page({"Three"})});
  for (const bool fails : {false, true}) {
    const std::string source = fails ? "from the backend" : "from the inspector";
    const auto stream = [&](std::optional<bool> repair_delta) {
      SlicingPdfInspector inspector(/*needs_ocr_page=*/2);
      inspector.link_pages(address);
      if (fails) inspector.fail_after_the_pages();
      PdfInspectorServer inspector_server(&inspector);
      StreamPdfRun run = run_stream_pdf(
          inspector_server.target(), false, "%PDF-in-memory",
          [&inspector](const pipestream::parse::v1::DocumentStreamEvent& event) {
            if (event.has_page() && event.page().page_number() == 1) inspector.first_page_read();
          },
          /*slim_collector_documents=*/false, repair_delta);
      require(run.status.ok(), "the handed-over stream failed: " + run.status.error_message());
      return run;
    };
    const StreamPdfRun unrepaired = stream(false);
    require(unrepaired.events.front().page().page_meta().page_label() == "i",
            source + ": page one came with its label");
    require(!std::ranges::contains(
                unrepaired.events.back().complete().omitted_steps(),
                static_cast<int>(pipestream::parse::v1::STREAM_OMITTED_STEP_PDF_CATALOG)),
            source + ": and nothing that the file says of a page was left out");
    const StreamPdfRun run = stream(std::nullopt);
    const docv1::Document rebuilt = rebuild_streamed_pdf(run, source);
    require_equal(rebuilt.texts_size(), 3, source + ": a text on each page");
    std::vector<std::string> links;
    for (const docv1::BaseTextItem& item : rebuilt.texts()) {
      const docv1::TextItemBase* base = grparse::text_base_of(item);
      std::string& linked_words = links.emplace_back();
      for (const docv1::InlineSpan& span : base->spans()) {
        require_equal(span.hyperlink(), address, "the one address");
        linked_words += "[" + base->text().substr(span.range().start(),
                                                  span.range().end() - span.range().start()) + "]";
      }
    }
    require_equal(links[0], std::string("[1]"), source + ": page one as the inspector linked it");
    require(links[1].size() > 2, source + ": page two, which recognition read, has the link");
    require_equal(links[2], std::string(), source + ": page three has none");
  }
}

namespace {

const std::string kThreePagePdf = "%PDF-three-page-preview-fixture";

void add_three_page_pdf(grparse_test::FakePdfBackend& backend) {
  backend.add_document(kThreePagePdf,
                       {grparse_test::text_page({"One"}), grparse_test::text_page({"Two"}),
                        grparse_test::text_page({"Three"})});
}

}  // namespace

// Pages that stream one by one as the inspector reads them each ask the
// preview session for their own image; a page that gets none is named on
// the collector document that follows the pages.
void verify_streaming_pdf_page_by_page_names_the_page_without_a_preview() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_three_page_pdf(pdf_backend.backend());
  pdf_backend.backend().fail_renders_of_page(1);
  SlicingPdfInspector inspector;
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(
      inspector_server.target(), /*capture_page_images=*/true, kThreePagePdf,
      [&inspector](const pipestream::parse::v1::DocumentStreamEvent& event) {
        if (event.has_page() && event.page().page_number() == 1) inspector.first_page_read();
      });
  require(run.status.ok(), "streamed fast path failed: " + run.status.error_message());
  require(run.events.size() == 5, "three page events, the collector document, then complete");
  require(run.events.at(0).page().page_meta().has_image() &&
              !run.events.at(1).page().page_meta().has_image() &&
              run.events.at(2).page().page_meta().has_image(),
          "pages one and three stream with their previews, page two without");
  const auto failures = preview_failures(run.events.at(3).collector_document().typed_warnings());
  require_equal(failures.size(), size_t{1}, "one typed warning for the one missing preview");
  require(failures.front().has_page_no() && failures.front().page_no() == 2,
          "the warning names the page without a preview");
}

// When recognition takes the document over after a streamed run, the run's
// pages are already on the wire and no collector document follows them: a
// preview one of them lost is said on the complete event instead.
void verify_streaming_pdf_handed_to_the_cv_path_keeps_the_preview_warning() {
  grparse_test::ScopedPdfBackend pdf_backend;
  add_three_page_pdf(pdf_backend.backend());
  pdf_backend.backend().fail_renders_of_page(0);
  SlicingPdfInspector inspector(/*needs_ocr_page=*/2);
  PdfInspectorServer inspector_server(&inspector);
  const StreamPdfRun run = run_stream_pdf(
      inspector_server.target(), /*capture_page_images=*/true, kThreePagePdf,
      [&inspector](const pipestream::parse::v1::DocumentStreamEvent& event) {
        if (event.has_page() && event.page().page_number() == 1) inspector.first_page_read();
      });
  require(run.status.ok(), "the handed-over stream failed: " + run.status.error_message());
  require(run.events.size() == 4, "three page events then complete; got " +
                                      std::to_string(run.events.size()));
  require(!run.events.at(0).page().page_meta().has_image(),
          "the streamed page whose render failed carries no preview");
  const auto& complete = run.events.back().complete();
  const auto failures = preview_failures(complete.typed_warnings());
  require_equal(failures.size(), size_t{1}, "one typed warning for the one missing preview");
  require(failures.front().has_page_no() && failures.front().page_no() == 1,
          "the warning names the streamed page without a preview");
  require(complete.typed_warnings_size() == complete.warnings_size(),
          "every warning on the complete event keeps its words beside it");
}

}  // namespace streaming_service_test
