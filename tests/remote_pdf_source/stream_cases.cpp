#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <opencv2/core.hpp>

#include "remote_pdf_source/cases.h"
#include "remote_pdf_source/common.h"
#include "support/fake_pdf_backend.h"

namespace remote_pdf_source_test {

// A backend that serves ParseStream gets one stream per document: the
// bytes go up once, in chunks, and every page's text and raster is asked
// for on that stream; no Probe, Parse or Render call is made.
void verify_one_stream_carries_the_document() {
  grparse_test::FakePdfBackend streaming;
  const std::string big(600 * 1024, ' ');  // spans three upload chunks
  const std::string streamed_bytes = "%PDF-streamed" + big;
  streaming.add_document(streamed_bytes, {grparse_test::text_page({"first page line"}),
                                          grparse_test::text_page({"second page line"})});
  std::unique_ptr<grpc::Server> streaming_server;
  const std::string streaming_target = serve(streaming, streaming_server);
  const auto streamed = std::make_shared<const std::string>(streamed_bytes);

  const auto source = grparse::open_remote_pdf_document(streamed, streaming_target, kDpi);
  require(source->page_count() == 2, "the stream's header counts the pages");
  const grparse_test::FakePdfPage sized;
  require(source->page_pixels(2) == static_cast<uint64_t>(sized.width_pts * kDpi / 72.0 *
                                                          sized.height_pts * kDpi / 72.0),
          "and gives each page's raster size before any render");
  require(source->page_pixels(3) == 0, "a page past the end has none");
  require(source->backend_name() == "fake-pdf-backend", "backend name from the stream header");
  require(streaming.opens() == 1, "no Probe beside the stream");
  require(streaming.stream_opens() == 1 && streaming.stream_bytes() == streamed_bytes.size(),
          "one stream carries every byte, once");

  const auto first = source->extract_digital_page(1);
  const auto second = source->extract_digital_page(2);
  require(first.has_value() && first->lines.size() == 1 &&
              first->lines.front().text == "first page line",
          "page one's text arrives over the stream");
  require(second.has_value() && second->lines.size() == 1 &&
              second->lines.front().text == "second page line",
          "page two's text arrives over the stream");
  require(streaming.stream_parse_requests() == 2, "each page is one ParsePages");

  // Renders from two threads at once share the stream.
  cv::Mat page1;
  cv::Mat page2;
  std::thread other([&] { page2 = source->render_page(2); });
  page1 = source->render_page(1);
  other.join();
  require(page1.cols == 1224 && page1.rows == 1584 && page2.cols == 1224,
          "rasters arrive over the stream at the requested DPI");
  require(streaming.render_calls() == 2 && streaming.stream_opens() == 1,
          "both renders rode the one stream; nothing was uploaded again");

  // cancel() aborts a render in flight on the stream.
  streaming.stall_renders(std::chrono::seconds(20));
  const auto cancelled = grparse::open_remote_pdf_document(streamed, streaming_target, kDpi);
  const int renders_before = streaming.render_calls();
  std::thread canceller([&] {
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (streaming.render_calls() == renders_before &&
           std::chrono::steady_clock::now() < give_up) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    cancelled->cancel();
  });
  const auto started = std::chrono::steady_clock::now();
  bool aborted = false;
  try {
    static_cast<void>(cancelled->render_page(1));
  } catch (const grparse::PdfBackendUnavailable& error) {
    aborted = error.reason() == grparse::PdfBackendFailure::kCancelled;
  }
  canceller.join();
  require(aborted && std::chrono::steady_clock::now() - started < std::chrono::seconds(10),
          "cancel aborts a render on the stream");
  streaming.stall_renders(std::chrono::milliseconds(0));

  // The sources above still hold their streams open; a bounded shutdown
  // cancels them instead of waiting for their half-close.
  streaming_server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
}

// A backend built before ParseStream answers it UNIMPLEMENTED. gRParse
// refuses it, naming the backend, instead of reading the document page by
// page over Probe, Parse and Render.
void verify_a_backend_without_the_stream_is_refused() {
  const auto doc = small_document();
  grparse_test::FakePdfBackend unary_only;
  unary_only.disable_parse_stream();
  unary_only.add_document(*doc, {grparse_test::text_page({"unary line"})});
  std::unique_ptr<grpc::Server> unary_server;
  const std::string unary_target = serve(unary_only, unary_server);
  bool refused = false;
  std::string message;
  try {
    static_cast<void>(grparse::open_remote_pdf_document(doc, unary_target, kDpi));
  } catch (const grparse::PdfBackendUnavailable& error) {
    refused = error.reason() == grparse::PdfBackendFailure::kUnavailable;
    message = error.what();
  }
  require(refused && message.contains("does not serve ParseStream") &&
              message.contains(unary_target),
          "a backend without ParseStream is refused, by name: " + message);
  require(unary_only.opens() == 0 && unary_only.render_calls() == 0,
          "no Probe, Parse or Render goes to it instead");
  unary_server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
}

// A raster the engine drew around something it could not read says so on
// the render answer. The source keeps that for page_warnings(), typed and
// on the page, beside what the page's parse said.
void verify_render_warnings_stay_on_their_page() {
  const std::string wire = "ParseStream";
  grparse_test::FakePdfBackend drawing;
  grparse_test::FakePdfPage damaged = grparse_test::text_page({"a line above the picture"});
  damaged.warnings = {{"content stream 7 0 R is damaged; 2 text objects skipped",
                       pdfv1::PDF_FAMILY_TEXT_CELLS}};
  damaged.render_warnings = {{"image 9 0 R: samples did not decode; drawn blank"}};
  const auto drawn = std::make_shared<const std::string>("%PDF-render-warnings-" + wire);
  drawing.add_document(*drawn, {damaged, grparse_test::text_page({"a clean page"})});
  std::unique_ptr<grpc::Server> drawing_server;
  const std::string drawing_target = serve(drawing, drawing_server);
  const auto source = grparse::open_remote_pdf_document(drawn, drawing_target, kDpi);

  static_cast<void>(source->extract_digital_page(1));
  require(source->page_warnings(1).size() == 1,
          wire + ": before the render only the page's Parse answer has spoken");
  require(!source->render_page(1).empty(), wire + ": the damaged page still renders");
  std::vector<grparse::Warning> said = source->page_warnings(1);
  require(said.size() == 2, wire + ": the render's warning joins the Parse answer's, got " +
                                std::to_string(said.size()));
  require(said.front().message.contains("2 text objects skipped"),
          wire + ": the Parse answer's warning is still there, first");
  const grparse::Warning& render = said.back();
  require(render.code == ai::pipestream::document::v1::WARNING_CODE_BACKEND_CONTENT_SKIPPED,
          wire + ": the render warning is typed BACKEND_CONTENT_SKIPPED");
  require(render.page_no == 1, wire + ": the render warning is on the page drawn");
  require(render.message.contains("image 9 0 R: samples did not decode; drawn blank") &&
              render.message.contains("rendering page 1"),
          wire + ": it says what the engine said, and that it was said of the raster: " +
              render.message);

  // A second render of the page replaces what the first left; it is not
  // said twice.
  require(!source->render_page(1).empty() && source->page_warnings(1).size() == 2,
          wire + ": a page rendered again reports its raster once");
  static_cast<void>(source->extract_digital_page(2));
  require(!source->render_page(2).empty() && source->page_warnings(2).empty(),
          wire + ": a raster drawn whole says nothing");
  drawing_server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
}

}  // namespace remote_pdf_source_test
