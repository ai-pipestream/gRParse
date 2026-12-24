// Work a time limit cut short is never a plain success. The collectors keep
// what finished and say which limit ran out, and both surfaces turn that
// into a typed failure: PARTIAL_SUCCESS with a FAILURE_CATEGORY_TIMEOUT
// error. Each case runs against in-process services that stall or give up.

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "../src/collectors/collector_support.h"
#include "grparse/base64.h"
#include "grparse/code_formula_crops.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_collectors.h"
#include "grparse/document_parser_service.h"
#include "grparse/in_memory_document.h"
#include "grparse/page_previews.h"
#include "grparse/page_scheduler.h"
#include "grparse/pdf_form_widgets.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"
#include "support/slow_services.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using namespace std::chrono_literals;
using grparse_test::require;
using grparse_test::require_equal;
using namespace grparse_test::slow;

// The one warning of the run that is about a time limit; it names `limit`.
grparse::Warning require_cut(const std::vector<grparse::Warning>& warnings,
                             const std::string& limit, const std::string& what) {
  require_equal(std::ranges::count_if(warnings, &grparse::Warning::ran_out_of_time), 1,
                what + ": one warning is about the time limit");
  const grparse::Warning cut = *std::ranges::find_if(warnings, &grparse::Warning::ran_out_of_time);
  require(cut.message.contains(limit), what + ": it names the limit: " + cut.message);
  return cut;
}

bool has_text(const docv1::Document& document, const std::string& text) {
  return std::ranges::any_of(document.texts(), [&text](const auto& item) {
    return item.text().base().text() == text;
  });
}

using Clock = std::chrono::steady_clock;

// The request's limit ended the wait for `what` since `started`. Without it a
// call waits for its own limit, 300 s or for form fields 120 s, and by then the
// request's has run out as well.
void require_ended_by(std::chrono::milliseconds limit, Clock::time_point started,
                      const std::string& what) {
  require(Clock::now() - started < limit + 30s,
          "the request's own limit ended the wait for " + what);
}

// Collects `what` with `collect`; its slow part ends in the way `slow` says.
// Giving up comes first: that run shows how long the rest takes on this
// machine. The limit that ends a stall then leaves the rest four times that,
// and a second more. A pause in the first run must not stretch the second past
// the test's own time.
template <typename Collect>
grparse::CollectorOutcome collect_around(const std::string& what, Slow slow,
                                         Clock::duration& rest_took, const Collect& collect) {
  const auto started = Clock::now();
  if (slow == Slow::kGivesUp) {
    grparse::CollectorOutcome outcome = collect(in(60s));
    rest_took = Clock::now() - started;
    return outcome;
  }
  const auto limit = std::min<std::chrono::milliseconds>(
      1s + std::chrono::ceil<std::chrono::milliseconds>(4 * rest_took), 20s);
  grparse::CollectorOutcome outcome = collect(in(limit));
  require_ended_by(limit, started, what);
  return outcome;
}

void verify_limit_names() {
  using grparse::kNoCollectorDeadline;
  using grparse::time_limit_name;
  const auto passed = in(-1s);
  require_equal(time_limit_name(kNoCollectorDeadline, passed, 300s), "the collector's 300 s limit",
                "the leg's own cap ran out");
  require_equal(time_limit_name(passed, passed, 300s), "the request's deadline",
                "the request's deadline was the sooner one");
  require_equal(time_limit_name(kNoCollectorDeadline, in(60s), 300s), "the service's own limit",
                "time was left, so the peer gave up by itself");
}

void verify_email_body_timeout_keeps_the_rest() {
  Clock::duration rest_took{};
  for (const Slow slow : {Slow::kGivesUp, Slow::kStalls}) {
    TwoBodyEmail email;
    SlowPageMarkup markup(slow);
    Served email_server(&email);
    Served markup_server(&markup);
    const auto outcome = collect_around("the email", slow, rest_took, [&](auto deadline) {
      return grparse::collect_email_document(email_server.channel(), markup_server.channel(), "d",
                                             "m.eml", "message/rfc822", "x", deadline);
    });
    require(outcome.success, "the message is kept: " + outcome.error);
    require(has_text(outcome.document, "read: fast"), "the body that finished is kept");
    require(require_cut(outcome.warnings,
                        slow == Slow::kStalls ? "the request's deadline ran out"
                                              : "the service's own limit ran out",
                        "email")
                .message.contains("slow"),
            "the warning names the body part");
  }
}

// A cancelled call is over, not late.
void verify_a_cancelled_call_is_not_a_timeout() {
  TwoBodyEmail email;
  SlowPageMarkup markup(Slow::kStalls);
  Served email_server(&email);
  Served markup_server(&markup);
  const auto started = std::chrono::steady_clock::now();
  const auto outcome = grparse::collect_email_document(
      email_server.channel(), markup_server.channel(), "d", "m.eml", "message/rfc822", "x",
      in(60s), [started] { return std::chrono::steady_clock::now() - started > 700ms; });
  require(std::ranges::none_of(outcome.warnings, &grparse::Warning::ran_out_of_time),
          "no limit ran out on a call its client cancelled");
}

void verify_epub_chapter_timeout_keeps_the_rest() {
  Clock::duration rest_took{};
  for (const Slow slow : {Slow::kGivesUp, Slow::kStalls}) {
    TwoChapterEpub epub;
    SlowPageMarkup markup(slow);
    Served epub_server(&epub);
    Served markup_server(&markup);
    const auto outcome = collect_around("the book", slow, rest_took, [&](auto deadline) {
      return grparse::collect_epub_book(epub_server.channel(), markup_server.channel(), "PK",
                                        deadline);
    });
    require(outcome.success, "the book is kept: " + outcome.error);
    require(has_text(outcome.document, "read: fast"), "the chapter that finished is kept");
    require(require_cut(outcome.warnings,
                        slow == Slow::kStalls ? "the request's deadline ran out"
                                              : "the service's own limit ran out",
                        "epub")
                .message.contains("slow.xhtml"),
            "the warning names the chapter");
  }
}

void verify_sheet_timeout_keeps_the_rest() {
  for (const bool handles : {false, true}) {
    Clock::duration rest_took{};
    for (const Slow slow : {Slow::kGivesUp, Slow::kStalls}) {
      SlowSheetCalamine calamine(slow, handles);
      Served server(&calamine);
      const auto* what = handles ? "the workbook by its handle" : "the workbook";
      const auto outcome = collect_around(what, slow, rest_took, [&](auto deadline) {
        return grparse::collect_calamine_document(server.channel(), "bytes", deadline);
      });
      require(outcome.success, "the workbook is kept: " + outcome.error);
      require(outcome.document.tables_size() >= 1 &&
                  outcome.document.tables(0).data().table_cells_size() == 1,
              "the sheet that finished is kept");
      const auto cut = require_cut(outcome.warnings,
                                    slow == Slow::kStalls ? "the request's deadline ran out"
                                                          : "the service's own limit ran out",
                                    handles ? "calamine handles" : "calamine stream");
      require(cut.code == docv1::WARNING_CODE_COLLECTOR_STREAM_INCOMPLETE,
              "the warning keeps its code");
    }
  }
}

void verify_form_field_timeout_is_flagged() {
  for (const Slow slow : {Slow::kStalls, Slow::kGivesUp}) {
    SlowFormBackend backend(slow);
    Served server(&backend);
    ::setenv("GRPARSE_PDF_BACKEND", server.address().c_str(), 1);
    docv1::Document document = empty_document();
    const auto limit = slow == Slow::kStalls ? 500ms : 60000ms;
    const auto started = Clock::now();
    const auto warnings =
        grparse::fold_pdf_form_widgets_from_backend("%PDF-form", in(limit), &document);
    require_ended_by(limit, started, "the form fields");
    ::unsetenv("GRPARSE_PDF_BACKEND");
    const auto cut = require_cut(warnings,
                                  slow == Slow::kStalls ? "the request's deadline ran out"
                                                        : "the service's own limit ran out",
                                  "form fields");
    require(cut.code == docv1::WARNING_CODE_FORM_FIELDS_UNREADABLE, "the warning keeps its code");
  }
}

// Asks for the page images of `pdf` within `limit`, which is too short, and
// returns the one warning that says so.
grparse::Warning previews_cut(const std::string& pdf, std::chrono::milliseconds limit) {
  const auto deadline = in(limit);
  docv1::Document document = empty_document();
  const auto cut = require_cut(
      grparse::attach_page_previews(
          std::make_shared<const std::string>(pdf), &document, std::nullopt,
          [deadline] { return std::chrono::system_clock::now() >= deadline; }, deadline),
      "the request's deadline ran out", "page previews");
  require(cut.code == docv1::WARNING_CODE_PAGE_PREVIEW_FAILED, "the warning is typed");
  return cut;
}

void verify_preview_timeout_is_flagged() {
  const std::string pdf = "%PDF-slow-pages";
  const std::vector pages = {grparse_test::text_page({"One"}), grparse_test::text_page({"Two"})};

  // The limit has to run out on a page. A machine too slow to open the
  // document in half a second gets longer, up to 32 s.
  bool on_a_page = false;
  for (auto limit = 500ms; !on_a_page && limit <= 32s; limit *= 4) {
    grparse_test::ScopedPdfBackend pdf_backend;
    pdf_backend.backend().add_document(pdf, pages);
    pdf_backend.backend().stall_renders(limit + 5s);
    const auto cut = previews_cut(pdf, limit);
    on_a_page = pdf_backend.backend().render_calls() > 0;
    require(!on_a_page || cut.page_no == 1, "the warning says from which page on");
  }
  require(on_a_page, "the limit ran out on a page, not while the document opened");

  // A document that did not open in time has no page to name.
  grparse_test::ScopedPdfBackend pdf_backend;
  pdf_backend.backend().add_document(pdf, pages);
  pdf_backend.backend().block_open(pdf);
  const auto started = Clock::now();
  require(!previews_cut(pdf, 200ms).page_no.has_value(), "an unopened document names no page");
  require_ended_by(200ms, started, "the document to open");
  pdf_backend.backend().release_opens();

  // A request that ended another way has no limit to report.
  docv1::Document cancelled = empty_document();
  require(grparse::attach_page_previews(std::make_shared<const std::string>(pdf), &cancelled,
                                        std::nullopt, [] { return true; })
              .empty(),
          "a cancelled request reports no missing page");
}

void verify_crop_timeout_is_flagged() {
  docv1::Document document = empty_document();
  docv1::PageItem& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(100);
  page.mutable_size()->set_height(100);
  auto* base = document.add_texts()->mutable_formula()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->set_label(docv1::DOC_ITEM_LABEL_FORMULA);
  auto* prov = base->add_prov();
  prov->set_page_no(1);
  prov->mutable_bbox()->set_l(10);
  prov->mutable_bbox()->set_t(10);
  prov->mutable_bbox()->set_r(50);
  prov->mutable_bbox()->set_b(30);
  prov->mutable_bbox()->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
  const auto crops_after = [&document](grparse::PdfBackendFailure failure) {
    return grparse::code_formula_crops(document, false, true, 0.0, [failure](int) -> cv::Mat {
      throw grparse::PdfBackendUnavailable("render: the render limit ran out", failure);
    });
  };
  const auto late = crops_after(grparse::PdfBackendFailure::kDeadlineExceeded);
  require_cut(late.warnings, "the render limit ran out", "crops");
  const auto down = crops_after(grparse::PdfBackendFailure::kUnavailable);
  require(down.warnings.size() == 1 && !down.warnings[0].ran_out_of_time,
          "a backend that is down is not a timeout");
}

void verify_flagged_warnings_become_failures() {
  grparse::CoordinatorResult result;
  result.warnings.emplace_back(parsev1::COLLECTOR_EMAIL, grparse::Warning("a plain warning"));
  result.warnings.emplace_back(parsev1::COLLECTOR_EPUB,
                               grparse::Warning("the limit ran out").out_of_time());
  grparse::report_time_limits(&result);
  require_equal(result.failures.size(), size_t{1}, "only the flagged warning is a failure");
  require(result.failures[0].id == parsev1::COLLECTOR_EPUB &&
              result.failures[0].error == "the limit ran out" &&
              result.failures[0].code == grpc::StatusCode::DEADLINE_EXCEEDED,
          "under its collector, in its words, as a deadline");
  require_equal(result.warnings.size(), size_t{2}, "the warnings stay");
}

// ---- both surfaces ---------------------------------------------------------

class BlankSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    return std::nullopt;
  }
  cv::Mat render_page(int) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(1)).clone();
  }
};

class OneWordRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override {
    return {100, 200, {{"one", {{1, 2}, {20, 2}, {20, 12}, {1, 12}}}}};
  }
};

struct Answers {
  parsev1::ConvertSourceResponse unary;
  parsev1::DocumentComplete complete;
  std::vector<docv1::Document> streamed;
};

// One document over ConvertSource and over the event stream.
Answers convert_both_ways(const grparse::CollectorTargets& targets, const std::string& filename,
                          const std::string& content_type, const std::string& bytes) {
  OneWordRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<BlankSource>();
      });
  const auto endpoints = std::make_shared<grparse::CollectorEndpoints>(targets);
  grparse::DocumentParserService unary_service(scheduler, endpoints);
  grparse::DocumentStreamingService streaming_service(scheduler, endpoints);
  Served unary_server(&unary_service);
  Served streaming_server(&streaming_service);
  Answers answers;
  {
    parsev1::ConvertSourceRequest request;
    auto* source = request.mutable_request()->add_sources()->mutable_file();
    source->set_filename(filename);
    source->set_base64_string(grparse::encode_base64(bytes.data(), bytes.size()));
    grpc::ClientContext context;
    context.set_deadline(in(20s));
    const grpc::Status status = parsev1::ParseService::NewStub(unary_server.channel())
                                    ->ConvertSource(&context, request, &answers.unary);
    require(status.ok(), "the unary call keeps its document: " + status.error_message());
  }
  grpc::ClientContext context;
  context.set_deadline(in(20s));
  auto stub = parsev1::ParseStreamingService::NewStub(streaming_server.channel());
  auto stream = stub->StreamProcessDocument(&context);
  parsev1::DocumentChunk chunk;
  chunk.set_document_id("late");
  chunk.set_filename(filename);
  chunk.set_content_type(content_type);
  chunk.set_data(bytes);
  chunk.set_complete(true);
  require(stream->Write(chunk), "the stream takes the document");
  stream->WritesDone();
  parsev1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
    if (event.has_complete()) answers.complete = event.complete();
    if (event.has_collector_document()) {
      answers.streamed.push_back(event.collector_document().document());
    }
  }
  const grpc::Status status = stream->Finish();
  require(status.ok(), "the stream keeps its document: " + status.error_message());
  return answers;
}

void require_partial_on_both(const Answers& answers, parsev1::Collector collector,
                             const std::string& what) {
  const auto& unary = answers.unary.response();
  require_equal(parsev1::ConversionStatus_Name(unary.status()),
                "CONVERSION_STATUS_PARTIAL_SUCCESS", what + " is never a plain success");
  require_equal(unary.errors_size(), 1, what + ": one error");
  require(unary.errors(0).category() == parsev1::FAILURE_CATEGORY_TIMEOUT &&
              unary.errors(0).error_message().contains("the service's own limit ran out"),
          what + ": the error is a timeout that names its limit: " +
              unary.errors(0).ShortDebugString());
  require_equal(answers.complete.collector_failures_size(), 1, what + ": one streamed failure");
  const auto& failure = answers.complete.collector_failures(0);
  require(failure.collector() == collector &&
              failure.category() == parsev1::FAILURE_CATEGORY_TIMEOUT &&
              failure.error() == unary.errors(0).error_message(),
          what + ": the stream reports the same failure: " + failure.ShortDebugString());
}

void verify_email_timeout_is_partial_on_both_surfaces() {
  TwoBodyEmail email;
  SlowPageMarkup markup(Slow::kGivesUp);
  Served email_server(&email);
  Served markup_server(&markup);
  grparse::CollectorTargets targets;
  targets.email = email_server.address();
  targets.markup = markup_server.address();
  const Answers answers = convert_both_ways(targets, "m.eml", "message/rfc822",
                                            "From: a@example.com\r\nSubject: s\r\n\r\nx");
  require_partial_on_both(answers, parsev1::COLLECTOR_EMAIL, "an email body timeout");
  require(has_text(answers.unary.response().document().doc(), "read: fast") &&
              answers.streamed.size() == 1 && has_text(answers.streamed[0], "read: fast"),
          "and both surfaces deliver the body that finished");
}

void verify_form_field_timeout_is_partial_on_both_surfaces() {
  SlowFormBackend backend(Slow::kGivesUp);
  Served server(&backend);
  ::setenv("GRPARSE_PDF_BACKEND", server.address().c_str(), 1);
  const Answers answers = convert_both_ways({}, "form.pdf", "application/pdf", "%PDF-1.4\n");
  ::unsetenv("GRPARSE_PDF_BACKEND");
  require_partial_on_both(answers, parsev1::COLLECTOR_GRPARSE_CV, "a form field timeout");
  require(answers.unary.response().document().doc().texts_size() > 0,
          "and the recognized page is delivered");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("time limits", {
      verify_limit_names,
      verify_email_body_timeout_keeps_the_rest,
      verify_a_cancelled_call_is_not_a_timeout,
      verify_epub_chapter_timeout_keeps_the_rest,
      verify_sheet_timeout_keeps_the_rest,
      verify_form_field_timeout_is_flagged,
      verify_preview_timeout_is_flagged,
      verify_crop_timeout_is_flagged,
      verify_flagged_warnings_become_failures,
      verify_email_timeout_is_partial_on_both_surfaces,
      verify_form_field_timeout_is_partial_on_both_surfaces,
  });
}
