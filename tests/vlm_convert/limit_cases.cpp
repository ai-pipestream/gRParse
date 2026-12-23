// What ends a conversion: a cancel, a deadline, the budget its pages give it.

#include "cases.h"
#include "common.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include "grparse/page_previews.h"
#include "grparse/vlm_convert.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"

namespace vlm_convert_test {

namespace docv1 = ai::pipestream::document::v1;

namespace {

// Answers the first page with page_raw, then keeps the stream open until the
// client cancels it (or ten seconds pass), standing in for a peer still busy
// with the rest of the document.
class StallingVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    vlmv1::ConvertPagesRequest request;
    while (stream->Read(&request)) {
    }
    vlmv1::ConvertPagesResponse event;
    event.mutable_page_raw()->set_page_no(1);
    event.mutable_page_raw()->set_error("model refused the page");
    stream->Write(event);
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!context->IsCancelled() && std::chrono::steady_clock::now() < give_up) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return grpc::Status::OK;
  }
};

std::shared_ptr<const std::string> one_page_png() {
  cv::Mat image(16, 12, CV_8UC3, cv::Scalar(1, 2, 3));
  std::vector<unsigned char> png;
  require(cv::imencode(".png", image, png, grparse::kPngEncodeParams), "encode fixture");
  return std::make_shared<const std::string>(reinterpret_cast<const char*>(png.data()),
                                             png.size());
}

}  // namespace

// abort_on_error on a page_raw event cancels the call before Finish, so the
// abort returns at once instead of waiting out a peer that is still working.
void verify_abort_cancels_the_stream() {
  StallingVlmConvertService stalling;
  ServerFixture server(&stalling);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(30000);
  options.abort_on_error = true;
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const auto started = std::chrono::steady_clock::now();
  const grparse::VlmConvertReport report = grparse::convert_vlm_pages(
      server.channel(), options, one_page_png(), /*pdf=*/false, &document);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(!report.success && report.code == grpc::StatusCode::INTERNAL &&
              report.error.contains("model refused the page"),
          "the page_raw event aborts the convert: " + report.error);
  require(elapsed < std::chrono::seconds(5), "the abort does not wait for the peer to finish");
}

// A cancelled request or a passed deadline stops before the next page: nothing
// is rasterized further and the peer is never dialed for it.
void verify_cancel_and_deadline_stop_before_rendering() {
  FakeVlmConvertService fake;
  ServerFixture server(&fake);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(5000);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");

  const grparse::VlmConvertReport cancelled = grparse::convert_vlm_pages(
      server.channel(), options, one_page_png(), /*pdf=*/false, &document,
      grparse::kNoCollectorDeadline, [] { return true; });
  require(!cancelled.success && cancelled.code == grpc::StatusCode::CANCELLED &&
              cancelled.pages_sent == 0,
          "a cancelled request sends nothing: " + cancelled.error);

  const grparse::VlmConvertReport expired = grparse::convert_vlm_pages(
      server.channel(), options, one_page_png(), /*pdf=*/false, &document,
      std::chrono::system_clock::now() - std::chrono::seconds(1));
  require(!expired.success && expired.code == grpc::StatusCode::DEADLINE_EXCEEDED &&
              expired.pages_sent == 0,
          "a passed deadline sends nothing: " + expired.error);
  require(fake.calls() == 0, "neither stopped request dialed the peer");
}

// A caller that goes away after the pages are sent cancels the stream while
// the client waits on the peer's events, instead of waiting out the peer.
void verify_cancel_after_upload_ends_the_read() {
  StallingVlmConvertService stalling;
  ServerFixture server(&stalling);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(30000);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const auto started = std::chrono::steady_clock::now();
  // Still present for the page loop's own check, gone once the read waits.
  const auto gone_at = started + std::chrono::milliseconds(300);
  const grparse::VlmConvertReport report = grparse::convert_vlm_pages(
      server.channel(), options, one_page_png(), /*pdf=*/false, &document,
      grparse::kNoCollectorDeadline,
      [gone_at] { return std::chrono::steady_clock::now() >= gone_at; });
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(report.pages_sent == 1, "the page goes out before the caller leaves");
  require(!report.success && report.code == grpc::StatusCode::CANCELLED,
          "the read ends cancelled: " + report.error);
  require(elapsed < std::chrono::seconds(5), "the read does not wait out the peer");
}

// A render stuck on the PDF backend ends with the request: the page source
// is cancelled once the caller goes, instead of waiting out the backend.
void verify_cancel_reaches_a_stalled_render() {
  grparse_test::ScopedPdfBackend pdf_backend;
  const std::string pdf = "%PDF-vlm-stalled-render";
  pdf_backend.backend().add_document(
      pdf, {grparse_test::text_page({"one"}), grparse_test::text_page({"two"})});
  pdf_backend.backend().stall_renders(std::chrono::seconds(20));
  FakeVlmConvertService fake;
  ServerFixture server(&fake);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(30000);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const auto started = std::chrono::steady_clock::now();
  const grparse::VlmConvertReport report = grparse::convert_vlm_pages(
      server.channel(), options, std::make_shared<const std::string>(pdf), /*pdf=*/true,
      &document, grparse::kNoCollectorDeadline, [started] {
        return std::chrono::steady_clock::now() - started > std::chrono::milliseconds(300);
      });
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(5),
          "the stalled render is cancelled, not waited out");
  require(!report.success && report.code == grpc::StatusCode::CANCELLED,
          "the convert ends cancelled: " + report.error);
}

// The open runs after the source is tied to the request: a PDF
// backend that hangs while loading the document ends with the caller.
void verify_cancel_reaches_a_hung_open() {
  grparse_test::ScopedPdfBackend pdf_backend;
  const std::string pdf = "%PDF-vlm-hung-open";
  pdf_backend.backend().add_document(pdf, {grparse_test::text_page({"one"})});
  pdf_backend.backend().block_open(pdf);
  FakeVlmConvertService fake;
  ServerFixture server(&fake);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(30000);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const auto started = std::chrono::steady_clock::now();
  const grparse::VlmConvertReport report = grparse::convert_vlm_pages(
      server.channel(), options, std::make_shared<const std::string>(pdf), /*pdf=*/true,
      &document, grparse::kNoCollectorDeadline, [started] {
        return std::chrono::steady_clock::now() - started > std::chrono::milliseconds(300);
      });
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(5),
          "the hung open is cancelled, not waited out");
  require(!report.success && report.code == grpc::StatusCode::CANCELLED,
          "the convert ends cancelled: " + report.error);
}

namespace {

// A serial VLM endpoint: it answers each page `delay` after reading it, one
// page at a time, the way Granite Docling V2 on one card does. With
// `own_deadline` it instead fails the stream DEADLINE_EXCEEDED at once, the
// way a peer whose own endpoint timed out does.
class PacedVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  explicit PacedVlmConvertService(std::chrono::milliseconds delay, bool own_deadline = false)
      : delay_(delay), own_deadline_(own_deadline) {}

  grpc::Status ConvertPages(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    if (own_deadline_) {
      return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "endpoint took over 1800 s");
    }
    vlmv1::ConvertPagesRequest request;
    uint32_t answered = 0;
    while (stream->Read(&request)) {
      if (!request.has_page_image()) continue;
      const auto until = std::chrono::steady_clock::now() + delay_;
      while (!context->IsCancelled() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      if (context->IsCancelled()) return grpc::Status::CANCELLED;
      const uint32_t page_no = request.page_image().page_no();
      vlmv1::ConvertPagesResponse event;
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* text = page->mutable_document()->add_texts()->mutable_text();
      text->mutable_base()->set_self_ref("#/texts/0");
      text->mutable_base()->set_text("page-" + std::to_string(page_no));
      (*page->mutable_document()->mutable_pages())[page_no].set_page_no(page_no);
      if (!stream->Write(event)) break;
      ++answered;
    }
    vlmv1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(answered);
    done.mutable_complete()->set_pages_ok(answered);
    stream->Write(done);
    return grpc::Status::OK;
  }

 private:
  const std::chrono::milliseconds delay_;
  const bool own_deadline_;
};

grparse::VlmConvertReport convert_paced(PacedVlmConvertService& peer, int pages,
                                        std::chrono::milliseconds page_timeout,
                                        std::chrono::milliseconds timeout,
                                        grparse::CollectorDeadline inbound =
                                            grparse::kNoCollectorDeadline) {
  ServerFixture server(&peer);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.page_timeout = page_timeout;
  options.timeout = timeout;
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  return grparse::convert_vlm_pages(server.channel(), options, pages_tiff(pages),
                                    /*pdf=*/false, &document, inbound);
}

}  // namespace

// The leg's time is the page budget times the span, never past the ceiling
// (issue #539): with the defaults a page gets 120 s and a document an hour.
void verify_leg_budget_scales_with_the_page_span() {
  using std::chrono::milliseconds;
  const grparse::VlmConvertOptions defaults;
  require(defaults.page_timeout == milliseconds{120000} && defaults.timeout == milliseconds{3600000},
          "a page gets 120 s and a document an hour by default");
  require(grparse::vlm_leg_budget(defaults, 1) == milliseconds{120000},
          "one page keeps the two minutes the whole leg had before");
  require(grparse::vlm_leg_budget(defaults, 4) == milliseconds{480000},
          "four pages get four page budgets");
  require(grparse::vlm_leg_budget(defaults, 30) == milliseconds{3600000},
          "thirty pages reach the ceiling exactly");
  require(grparse::vlm_leg_budget(defaults, 31) == milliseconds{3600000},
          "past the ceiling the ceiling holds");
  require(grparse::vlm_leg_budget(defaults, 2000000000) == milliseconds{3600000},
          "a huge span cannot overflow past the ceiling");
  grparse::VlmConvertOptions small_ceiling;
  small_ceiling.page_timeout = milliseconds{300000};
  small_ceiling.timeout = milliseconds{60000};
  require(grparse::vlm_leg_budget(small_ceiling, 1) == milliseconds{60000},
          "a ceiling below one page budget caps even one page");
}

// Four pages at 150 ms each take 600 ms. A per-page budget of 400 ms gives
// the leg 1.6 s and it finishes; the same 400 ms as the whole-leg limit (the
// rule before issue #539) runs out mid-document and fails, naming the
// ceiling that ended it and how far the leg got. Nothing converted before
// that is handed back as a document.
void verify_a_slow_serial_peer_fits_its_page_budget() {
  using std::chrono::milliseconds;
  PacedVlmConvertService peer(milliseconds{150});
  const grparse::VlmConvertReport fits =
      convert_paced(peer, 4, milliseconds{400}, milliseconds{60000});
  require(fits.success && fits.pages_sent == 4 && fits.pages_ok == 4,
          "four slow pages finish inside four page budgets: " + fits.error);

  const grparse::VlmConvertReport capped =
      convert_paced(peer, 4, milliseconds{400}, milliseconds{400});
  require(!capped.success && capped.code == grpc::StatusCode::DEADLINE_EXCEEDED,
          "a 400 ms leg cannot hold four 150 ms pages: " + capped.error);
  require(capped.error.contains("0.4 s budget for 4 pages") &&
              capped.error.contains("0.4 s for the leg (GRPARSE_VLM_CONVERT_TIMEOUT_MS), "
                                    "which caps 0.4 s a page "
                                    "(GRPARSE_VLM_CONVERT_PAGE_TIMEOUT_MS)") &&
              capped.error.contains("sent pages were answered"),
          "the error names the ceiling that ran out and how far the leg got: " + capped.error);
}

// A page budget shorter than a page fails the leg DEADLINE_EXCEEDED naming the
// page setting; a request deadline sooner than the budget is named as the
// request's; a DEADLINE_EXCEEDED the peer returns with time left is the
// peer's own and keeps its words.
void verify_a_timed_out_leg_names_the_limit_that_ended_it() {
  using std::chrono::milliseconds;
  PacedVlmConvertService slow(milliseconds{2000});
  const auto started = std::chrono::steady_clock::now();
  const grparse::VlmConvertReport per_page =
      convert_paced(slow, 3, milliseconds{100}, milliseconds{60000});
  require(!per_page.success && per_page.code == grpc::StatusCode::DEADLINE_EXCEEDED,
          "three 2 s pages cannot fit 100 ms each: " + per_page.error);
  require(per_page.error.contains("0.3 s budget for 3 pages (0.1 s a page "
                                  "(GRPARSE_VLM_CONVERT_PAGE_TIMEOUT_MS), capped at 60 s for "
                                  "the leg (GRPARSE_VLM_CONVERT_TIMEOUT_MS))"),
          "the error names the page budget: " + per_page.error);
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(2),
          "the leg ends at its budget, not when the peer finishes");

  const grparse::VlmConvertReport inbound =
      convert_paced(slow, 3, milliseconds{60000}, milliseconds{60000},
                    std::chrono::system_clock::now() + milliseconds{300});
  require(!inbound.success && inbound.code == grpc::StatusCode::DEADLINE_EXCEEDED &&
              inbound.error.contains("the request's deadline passed"),
          "a request deadline sooner than the budget is named as the request's: " +
              inbound.error);

  PacedVlmConvertService own(milliseconds{0}, /*own_deadline=*/true);
  const grparse::VlmConvertReport peer =
      convert_paced(own, 1, milliseconds{60000}, milliseconds{60000});
  require(!peer.success && peer.code == grpc::StatusCode::DEADLINE_EXCEEDED &&
              peer.error.contains("endpoint took over 1800 s") &&
              !peer.error.contains("GRPARSE_VLM_CONVERT"),
          "the peer's own timeout keeps the peer's words: " + peer.error);
}

}  // namespace vlm_convert_test

