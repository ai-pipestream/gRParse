// The page stream: what is read while pages go out, and what an unfinished
// or refused answer is reported as.

#include "cases.h"
#include "common.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include "grparse/page_previews.h"
#include "grparse/vlm_convert.h"
#include "support/check.h"

namespace vlm_convert_test {

namespace docv1 = ai::pipestream::document::v1;

namespace {

// A peer that answers each page before it reads the next: its answers fill
// this client's receive window, it stops reading, and an upload that sent
// every page before reading anything would stall until the deadline.
class InterleavingVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    vlmv1::ConvertPagesRequest request;
    uint32_t answered = 0;
    while (stream->Read(&request)) {
      if (!request.has_page_image()) continue;
      const uint32_t page_no = request.page_image().page_no();
      vlmv1::ConvertPagesResponse event;
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* text = page->mutable_document()->add_texts()->mutable_text();
      text->mutable_base()->set_self_ref("#/texts/0");
      text->mutable_base()->set_text(std::string(2U * 1024U * 1024U, 'x'));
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
};

}  // namespace

void verify_answers_are_read_while_pages_go_out() {
  InterleavingVlmConvertService interleaving;
  ServerFixture server(&interleaving);
  constexpr int kPages = 12;
  std::vector<cv::Mat> pages;
  cv::RNG noise(7);
  for (int index = 0; index < kPages; ++index) {
    cv::Mat page(700, 700, CV_8UC3);
    noise.fill(page, cv::RNG::UNIFORM, 0, 256);
    pages.push_back(page);
  }
  std::vector<unsigned char> tiff;
  require(cv::imencodemulti(".tiff", pages, tiff), "encode the multi-page fixture");
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(30000);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const auto started = std::chrono::steady_clock::now();
  const grparse::VlmConvertReport report = grparse::convert_vlm_pages(
      server.channel(), options,
      std::make_shared<const std::string>(reinterpret_cast<const char*>(tiff.data()), tiff.size()),
      /*pdf=*/false, &document);
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(15),
          "the convert finishes long before its deadline");
  require(report.success && report.pages_sent == kPages && report.pages_ok == kPages,
          "every page was answered: " + report.error);
  require(report.warnings.empty(), "a stream that reconciles raises nothing");
}

namespace {

// Reads every page, then answers from a script: one PageDocument per number
// in `documents` (a number may repeat, or name a page that was never sent),
// the PageRaw events as given, and the trailer when there is one. The stream
// always ends OK, the way a peer that stops early without failing does.
class ScriptedVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  struct Script {
    std::vector<uint32_t> documents;
    std::vector<vlmv1::PageRaw> raws;
    std::optional<vlmv1::ConvertComplete> trailer;
  };

  explicit ScriptedVlmConvertService(Script script) : script_(std::move(script)) {}

  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    vlmv1::ConvertPagesRequest request;
    while (stream->Read(&request)) {
    }
    for (const uint32_t page_no : script_.documents) {
      vlmv1::ConvertPagesResponse event;
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* text = page->mutable_document()->add_texts()->mutable_text();
      text->mutable_base()->set_self_ref("#/texts/0");
      text->mutable_base()->set_text("page-" + std::to_string(page_no));
      (*page->mutable_document()->mutable_pages())[page_no].set_page_no(page_no);
      stream->Write(event);
    }
    for (const vlmv1::PageRaw& raw : script_.raws) {
      vlmv1::ConvertPagesResponse event;
      *event.mutable_page_raw() = raw;
      stream->Write(event);
    }
    if (script_.trailer.has_value()) {
      vlmv1::ConvertPagesResponse done;
      *done.mutable_complete() = *script_.trailer;
      stream->Write(done);
    }
    return grpc::Status::OK;
  }

 private:
  const Script script_;
};

vlmv1::ConvertComplete trailer_of(uint32_t started, uint32_t ok, uint32_t failed) {
  vlmv1::ConvertComplete complete;
  complete.set_pages_started(started);
  complete.set_pages_ok(ok);
  complete.set_pages_failed(failed);
  return complete;
}

vlmv1::PageRaw raw_of(uint32_t page_no, const std::string& text, const std::string& error) {
  vlmv1::PageRaw raw;
  raw.set_page_no(page_no);
  raw.set_text(text);
  raw.set_error(error);
  return raw;
}

// A page the peer refused for its size: no text, the typed code, and the
// words grpc-vlm-convert sends with it.
vlmv1::PageRaw too_large_raw_of(uint32_t page_no) {
  vlmv1::PageRaw raw = raw_of(page_no, "",
                              "page PNG of 40000000 bytes is above the 33554432 byte cap "
                              "(GRPC_VLM_MAX_PAGE_BYTES); send a smaller raster");
  raw.set_error_code(vlmv1::PAGE_ERROR_CODE_PAGE_TOO_LARGE);
  return raw;
}

struct ScriptedConvert {
  grparse::VlmConvertReport report;
  docv1::Document document;
};

// Sends `pages` pages to a peer that answers from `script`.
ScriptedConvert convert_against(ScriptedVlmConvertService::Script script, int pages,
                                bool abort_on_error = false) {
  ScriptedVlmConvertService peer(std::move(script));
  ServerFixture server(&peer);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(5000);
  options.abort_on_error = abort_on_error;
  ScriptedConvert result;
  result.document.mutable_body()->set_self_ref("#/body");
  result.report = grparse::convert_vlm_pages(server.channel(), options, pages_tiff(pages),
                                             /*pdf=*/false, &result.document);
  return result;
}

std::vector<grparse::Warning> warnings_with(const grparse::VlmConvertReport& report,
                                            docv1::WarningCode code) {
  std::vector<grparse::Warning> found;
  for (const grparse::Warning& warning : report.warnings) {
    if (warning.code == code) found.push_back(warning);
  }
  return found;
}

}  // namespace

// Three pages go out, the peer answers one and closes the stream OK without
// ConvertComplete. gRPC calls that stream OK; the leg must not.
void verify_a_stream_without_its_trailer_is_not_a_finished_convert() {
  const ScriptedConvert convert =
      convert_against({.documents = {1}, .raws = {}, .trailer = std::nullopt}, 3);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.pages_sent == 3 && report.pages_ok == 1,
          "three pages went out and one came back: " + report.error);
  require(!report.success && report.code == grpc::StatusCode::INTERNAL &&
              report.error.contains("ConvertComplete"),
          "a stream that ends without its trailer fails the leg: success=" +
              std::to_string(report.success) + " error='" + report.error + "'");
}

// The peer finishes with its trailer but answered one page of three: the
// document stands, and each page with no answer is named by a typed warning
// and in the per-page outcomes. Under abort_on_error the same loss fails.
void verify_sent_pages_without_an_answer_are_reported_by_page() {
  const ScriptedVlmConvertService::Script script{
      .documents = {1}, .raws = {}, .trailer = trailer_of(3, 1, 0)};
  const ScriptedConvert convert = convert_against(script, 3);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.success && report.pages_sent == 3 && report.pages_ok == 1,
          "the answered page still converts: " + report.error);
  const auto unanswered = warnings_with(report, docv1::WARNING_CODE_PAGE_UNANSWERED);
  require(unanswered.size() == 2 && unanswered[0].page_no == 2 && unanswered[1].page_no == 3,
          "pages 2 and 3 are reported unanswered, by page: " +
              std::to_string(unanswered.size()) + " of " +
              std::to_string(report.warnings.size()) + " warnings");
  require(report.warnings.size() == 2, "the trailer's counts match, so nothing else is raised");
  require(report.pages.size() == 3 && report.pages[0].page_no == 1 &&
              report.pages[0].status == grparse::VlmPageStatus::kOk &&
              report.pages[1].page_no == 2 &&
              report.pages[1].status == grparse::VlmPageStatus::kUnanswered &&
              report.pages[2].page_no == 3 &&
              report.pages[2].status == grparse::VlmPageStatus::kUnanswered,
          "every sent page has an outcome");

  const ScriptedConvert aborted = convert_against(script, 3, /*abort_on_error=*/true);
  require(!aborted.report.success && aborted.report.code == grpc::StatusCode::INTERNAL &&
              aborted.report.error.contains("page 2"),
          "abort_on_error makes an unanswered page the leg's failure: " + aborted.report.error);
}

// Both pages arrive, but the trailer claims five page documents.
void verify_trailer_counts_are_reconciled_with_what_arrived() {
  const ScriptedConvert convert =
      convert_against({.documents = {1, 2}, .raws = {}, .trailer = trailer_of(2, 5, 0)}, 2);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.success && report.pages_ok == 2, "both pages convert: " + report.error);
  require(report.warnings.size() == 1 &&
              report.warnings[0].code == docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH &&
              !report.warnings[0].page_no.has_value(),
          "a trailer that disagrees with the stream is a typed count mismatch: " +
              std::to_string(report.warnings.size()) + " warnings");

  const ScriptedConvert started = convert_against(
      {.documents = {1, 2}, .raws = {}, .trailer = trailer_of(1, 2, 0)}, 2);
  require(started.report.success &&
              warnings_with(started.report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH)
                      .size() == 1,
          "a trailer that started fewer pages than were sent is a count mismatch too");
}

// A page whose model output could not be mapped arrives as PageRaw.text. The
// text is the model's work for that page: it stays in the page's outcome and
// on the Document, and the warning says by code that the page was unmapped.
// A PageRaw with only an error is a failed model call: nothing to keep.
void verify_raw_page_text_is_kept_and_typed() {
  const std::string raw_text = "<doctag><text>half a page<loc_1>";
  const ScriptedConvert convert = convert_against(
      {.documents = {1},
       .raws = {raw_of(2, raw_text, "unbalanced doctags"), raw_of(3, "", "endpoint HTTP 503")},
       .trailer = trailer_of(3, 1, 2)},
      3);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.success && report.pages_ok == 1 && report.pages_failed == 2,
          "one page converts beside two failures: " + report.error);
  require(report.pages.size() == 3 &&
              report.pages[1].status == grparse::VlmPageStatus::kFailed &&
              report.pages[1].raw_text == raw_text &&
              report.pages[1].error == "unbalanced doctags" &&
              report.pages[2].status == grparse::VlmPageStatus::kFailed &&
              report.pages[2].raw_text.empty() && report.pages[2].error == "endpoint HTTP 503",
          "the failed pages' outcomes keep the raw text and the peer's reason");
  const auto unmapped = warnings_with(report, docv1::WARNING_CODE_PAGE_OUTPUT_UNMAPPED);
  require(unmapped.size() == 1 && unmapped[0].page_no == 2 &&
              unmapped[0].message == "vlm convert: page 2 raw: unbalanced doctags",
          "the unmapped page is reported by code and page");
  require(report.warnings.size() == 2 && report.warnings[1].page_no == 3 &&
              report.warnings[1].message == "vlm convert: page 3 raw: endpoint HTTP 503",
          "the failed call keeps the peer's words and its page");
  require(report.warnings[1].code == docv1::WARNING_CODE_PAGE_MODEL_CALL_FAILED,
          "the failed call is typed as a failed model call, not left to its words: " +
              docv1::WarningCode_Name(report.warnings[1].code));
  require(convert.document.generation_traces_size() == 1 &&
              convert.document.generation_traces(0).page_no() == 2 &&
              convert.document.generation_traces(0).text() == raw_text &&
              convert.document.generation_traces(0).source().collector() == "vlm-convert",
          "the model's raw output for the unmapped page reaches the Document: " +
              std::to_string(convert.document.generation_traces_size()) + " traces");
}

// A page over the peer's byte cap comes back as a PageRaw with
// PAGE_ERROR_CODE_PAGE_TOO_LARGE while the stream goes on (grpc-vlm-convert
// #55). It fails alone: the pages around it merge, its outcome carries the
// peer's code, and its warning says by its own code (PAGE_TOO_LARGE) that the
// page was refused for its size, not that a model call failed. Under
// abort_on_error it is the leg's failure.
void verify_an_oversized_page_fails_alone_and_typed() {
  const ScriptedVlmConvertService::Script script{
      .documents = {1, 3}, .raws = {too_large_raw_of(2)}, .trailer = trailer_of(3, 2, 1)};
  const ScriptedConvert convert = convert_against(script, 3);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.success && report.code == grpc::StatusCode::OK && report.pages_sent == 3 &&
              report.pages_ok == 2 && report.pages_failed == 1,
          "the oversized page fails beside two that convert: " + report.error);
  require(report.pages.size() == 3 && report.pages[0].status == grparse::VlmPageStatus::kOk &&
              report.pages[0].error_code == vlmv1::PAGE_ERROR_CODE_UNSPECIFIED &&
              report.pages[1].status == grparse::VlmPageStatus::kFailed &&
              report.pages[1].error_code == vlmv1::PAGE_ERROR_CODE_PAGE_TOO_LARGE &&
              report.pages[1].raw_text.empty() &&
              report.pages[1].error.contains("above the 33554432 byte cap") &&
              report.pages[2].status == grparse::VlmPageStatus::kOk,
          "page 2's outcome carries the peer's typed code: " +
              vlmv1::PageErrorCode_Name(report.pages[1].error_code));
  require(report.warnings.size() == 1 &&
              report.warnings[0].code == docv1::WARNING_CODE_PAGE_TOO_LARGE &&
              report.warnings[0].page_no == 2 &&
              report.warnings[0].message ==
                  "vlm convert: page 2 is over the peer's page size cap and was not read: "
                  "page PNG of 40000000 bytes is above the 33554432 byte cap "
                  "(GRPC_VLM_MAX_PAGE_BYTES); send a smaller raster",
          "the oversized page is one typed warning on its page, not a failed model call: " +
              (report.warnings.empty() ? std::string("no warning")
                                       : docv1::WarningCode_Name(report.warnings[0].code) + " " +
                                             report.warnings[0].message));
  require(convert.document.texts_size() == 2 &&
              convert.document.texts(0).text().base().text() == "page-1" &&
              convert.document.texts(1).text().base().text() == "page-3" &&
              convert.document.generation_traces_size() == 0,
          "the pages around it merge in order and the refused page leaves no trace: " +
              std::to_string(convert.document.texts_size()) + " texts");

  // Only PAGE_TOO_LARGE reads as a refused page: another typed failure
  // with no model output stays a failed model call.
  vlmv1::PageRaw timed_out = raw_of(2, "", "endpoint timed out");
  timed_out.set_error_code(vlmv1::PAGE_ERROR_CODE_TIMEOUT);
  const ScriptedConvert other = convert_against(
      {.documents = {1, 3}, .raws = {timed_out}, .trailer = trailer_of(3, 2, 1)}, 3);
  require(other.report.success && other.report.warnings.size() == 1 &&
              other.report.warnings[0].code == docv1::WARNING_CODE_PAGE_MODEL_CALL_FAILED &&
              other.report.pages[1].error_code == vlmv1::PAGE_ERROR_CODE_TIMEOUT,
          "a timed-out page keeps its own code and stays a failed model call");

  const ScriptedConvert aborted = convert_against(script, 3, /*abort_on_error=*/true);
  require(!aborted.report.success && aborted.report.code == grpc::StatusCode::INTERNAL &&
              aborted.report.error.contains("page 2 is over the peer's page size cap"),
          "under abort_on_error the oversized page fails the leg: " + aborted.report.error);
}

// Each sent page is answered once. A second answer would merge the page
// twice and an answer for a page that never went out belongs to no page of
// this document, so either ends the leg.
void verify_an_answer_for_no_sent_page_is_refused() {
  const ScriptedConvert twice = convert_against(
      {.documents = {1, 1}, .raws = {}, .trailer = trailer_of(2, 2, 0)}, 2);
  require(!twice.report.success && twice.report.code == grpc::StatusCode::INTERNAL &&
              twice.report.error.contains("page 1 was answered twice"),
          "a second answer for one page is refused: " + twice.report.error);

  const ScriptedConvert stray = convert_against(
      {.documents = {1, 7}, .raws = {}, .trailer = trailer_of(2, 2, 0)}, 2);
  require(!stray.report.success && stray.report.code == grpc::StatusCode::INTERNAL &&
              stray.report.error.contains("page 7 was not sent"),
          "an answer for a page that was not sent is refused: " + stray.report.error);
}

// A page the peer answered with finish_reason "repetition" merges with a
// typed REPETITION stop reason, and the peer's truncated-generation warning
// reaches the report by page: the page is partial, as docling reports it.
void verify_a_repetition_stop_merges_typed_and_reported() {
  FakeVlmConvertService fake;
  fake.set_finish_reason("repetition");
  ServerFixture server(&fake);
  cv::Mat image(16, 12, CV_8UC3, cv::Scalar(1, 2, 3));
  std::vector<unsigned char> png;
  require(cv::imencode(".png", image, png, grparse::kPngEncodeParams), "encode fixture");
  auto bytes = std::make_shared<const std::string>(reinterpret_cast<const char*>(png.data()),
                                                   png.size());
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(5000);
  options.preset = vlmv1::VLM_PRESET_GRANITE_DOCLING;
  options.endpoint = "http://vlm.test:9";
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const grparse::VlmConvertReport report =
      grparse::convert_vlm_pages(server.channel(), options, bytes, /*pdf=*/false, &document);
  require(report.success && report.pages_ok == 1, "the page converts: " + report.error);
  const docv1::GenerationSource* generation = nullptr;
  for (const auto& source : document.texts(0).text().base().source()) {
    if (source.has_generation()) generation = &source.generation();
  }
  require(generation != nullptr &&
              generation->stop_reason() == docv1::VLM_STOP_REASON_REPETITION &&
              generation->finish_reason() == "repetition" && !generation->has_truncation(),
          "the merged fragment carries REPETITION, the verbatim reason, and no streaming flag");
  bool reported = false;
  for (const auto& warning : report.warnings) {
    if (warning.page_no == 1 &&
        warning.message.contains("PAGE_WARNING_CODE_GENERATION_TRUNCATED") &&
        warning.message.contains("repetition")) {
      reported = true;
    }
  }
  require(reported, "the repetition stop is reported for its page");
}

namespace {

// A peer page document whose TableCell has an inverted range (docling-core
// #887) is not merged: the page fails, typed, and the other page stands.
class InvalidTableVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    vlmv1::ConvertPagesRequest request;
    while (stream->Read(&request)) {
    }
    for (const uint32_t page_no : {1u, 2u}) {
      vlmv1::ConvertPagesResponse event;
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* table = page->mutable_document()->add_tables();
      table->set_self_ref("#/tables/0");
      auto* cell = table->mutable_data()->add_table_cells();
      cell->set_text("cell-" + std::to_string(page_no));
      cell->set_start_row_offset_idx(page_no == 2 ? 3 : 0);
      cell->set_end_row_offset_idx(1);
      cell->set_start_col_offset_idx(0);
      cell->set_end_col_offset_idx(1);
      (*page->mutable_document()->mutable_pages())[page_no].set_page_no(page_no);
      stream->Write(event);
    }
    vlmv1::ConvertPagesResponse done;
    // The peer counts both pages ok; this side refuses one.
    done.mutable_complete()->set_pages_started(2);
    done.mutable_complete()->set_pages_ok(2);
    stream->Write(done);
    return grpc::Status::OK;
  }
};

}  // namespace

void verify_a_page_with_an_invalid_table_cell_fails_that_page() {
  for (const bool abort_on_error : {false, true}) {
    InvalidTableVlmConvertService peer;
    ServerFixture server(&peer);
    grparse::VlmConvertOptions options;
    options.target = server.target();
    options.timeout = std::chrono::milliseconds(5000);
    options.abort_on_error = abort_on_error;
    docv1::Document document;
    document.mutable_body()->set_self_ref("#/body");
    const auto report = grparse::convert_vlm_pages(server.channel(), options, pages_tiff(2),
                                                   /*pdf=*/false, &document);
    if (abort_on_error) {
      require(!report.success && report.error.contains("invalid TableCell"),
              "abort_on_error fails the leg on the refused page: " + report.error);
      continue;
    }
    require(report.success && report.pages_ok == 1 && report.pages_failed == 1,
            "page 1 converts and page 2 fails: " + report.error);
    require(document.tables_size() == 1 &&
                document.tables(0).data().table_cells(0).text() == "cell-1",
            "only the valid page's table merges");
    require(report.pages.size() == 2 && report.pages[1].status == grparse::VlmPageStatus::kFailed &&
                report.pages[1].error.contains("end_row_offset_idx (1) must be >= "
                                               "start_row_offset_idx (3)"),
            "page 2's outcome names the rule");
    const auto unmapped = warnings_with(report, docv1::WARNING_CODE_PAGE_OUTPUT_UNMAPPED);
    require(unmapped.size() == 1 && unmapped[0].page_no == 2, "one typed warning on page 2");
    require(warnings_with(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH).empty(),
            "the refused page is reconciled with the peer's ok count");
  }
}

}  // namespace vlm_convert_test

