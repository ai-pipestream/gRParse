#include "grparse/document_collectors.h"

#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/imgcodecs.hpp>

#include "../parse_support.h"
#include "ai/pipestream/unlimitedocr/v1/unlimited_ocr.grpc.pb.h"
#include "collector_support.h"
#include "grparse/in_memory_document.h"
#include "grparse/page_previews.h"
#include "grparse/page_source_watch.h"

namespace grparse {
namespace {

namespace ocr = ai::pipestream::unlimitedocr::v1;
namespace doc = ai::pipestream::document::v1;
namespace parse = ai::pipestream::parse::v1;

constexpr char kName[] = "unlimited-ocr";

// A page's raw decode is independent of which blocks the peer could fold.
// In particular, EOS and guard interventions have no corresponding item.
void append_trace(ocr::PageTokens& tokens, doc::Document& document) {
  auto* trace = document.add_generation_traces();
  trace->set_page_no(static_cast<int32_t>(tokens.page_no()));
  trace->set_first_step(tokens.first_step());
  trace->set_text(std::move(*tokens.mutable_text()));
  trace->mutable_source()->set_collector(kName);
  trace->mutable_source()->set_model("Unlimited-OCR-2");
  trace->mutable_steps()->Reserve(tokens.steps_size());
  for (auto& step : *tokens.mutable_steps()) {
    auto* out = trace->add_steps();
    out->set_token(step.token());
    out->set_piece(std::move(*step.mutable_piece()));
    out->set_logprob(step.logprob());
    out->set_model_token(step.model_token());
    out->set_model_logprob(step.model_logprob());
    out->set_intervention(static_cast<doc::GenerationIntervention>(step.intervention()));
  }
}

doc::WarningCode warning_code(ocr::PageFailureCode code) {
  switch (code) {
    case ocr::PAGE_FAILURE_CODE_IMAGE_DECODE: return doc::WARNING_CODE_PAGE_RENDER_UNREADABLE;
    case ocr::PAGE_FAILURE_CODE_INFERENCE: return doc::WARNING_CODE_PAGE_MODEL_CALL_FAILED;
    case ocr::PAGE_FAILURE_CODE_UNPARSEABLE_OUTPUT: return doc::WARNING_CODE_PAGE_OUTPUT_UNMAPPED;
    case ocr::PAGE_FAILURE_CODE_TOKEN_CAP:
    case ocr::PAGE_FAILURE_CODE_REPETITION: return doc::WARNING_CODE_PAGE_PASS_INCOMPLETE;
    default: return doc::WARNING_CODE_UNSPECIFIED;
  }
}

// A failed page still closes with PageTokens (possibly empty), and can
// report more than one failure. Count pages, not warning events.
struct DecodeRecord {
  uint32_t pages = 0;
  uint32_t failed = 0;
  uint64_t steps = 0;
  bool page_failed = false;
  bool document_seen = false;
  bool complete = false;
  doc::Document traces;

  std::string accept(ocr::ParseDocumentResponse& event, uint32_t expected,
                     CollectorOutcome& outcome) {
    if (complete) return "event after ParseComplete";
    if (event.has_complete()) {
      if (!document_seen) return "ParseComplete before document";
      const auto& trailer = event.complete();
      if (trailer.pages_failed() != failed || trailer.pages_ok() != pages - failed ||
          trailer.completion_tokens() != steps) {
        return "ParseComplete counters disagree with PageTokens or PageFailure";
      }
      complete = true;
    } else if (document_seen) {
      return "expected ParseComplete after document";
    } else if (event.has_document()) {
      if (pages != expected) return "missing PageTokens before document";
      outcome.document = std::move(*event.mutable_document());
      document_seen = true;
    } else if (event.has_page_failure()) {
      const auto& failure = event.page_failure();
      if (pages >= expected || failure.page_no() != pages + 1) return "unexpected PageFailure page";
      page_failed = true;
      outcome.warnings.push_back(
          Warning(warning_code(failure.code()),
                  ocr::PageFailureCode_Name(failure.code()) + ": " + failure.detail())
              .on_page(static_cast<int32_t>(failure.page_no())));
    } else if (event.has_tokens()) {
      auto& tokens = *event.mutable_tokens();
      if (pages >= expected || tokens.page_no() != pages + 1) return "unexpected PageTokens page";
      // An empty failed page has no first step. Preserve the peer's offset verbatim.
      if (!tokens.steps().empty() && tokens.first_step() != steps) {
        return "noncontiguous PageTokens.first_step";
      }
      if (!page_failed && tokens.steps().empty()) return "empty PageTokens for successful page";
      steps += static_cast<uint64_t>(tokens.steps_size());
      ++pages;
      if (page_failed) ++failed;
      page_failed = false;
      append_trace(tokens, traces);
    }
    return {};
  }
};

}  // namespace

CollectorOutcome collect_unlimited_ocr_document(
    const std::shared_ptr<grpc::Channel>& channel, const parse::UnlimitedOcrOptions& options,
    const std::shared_ptr<const std::string>& bytes, bool pdf, double render_scale,
    CollectorDeadline inbound_deadline, CollectorCancelled cancelled) {
  CollectorOutcome outcome;
  const auto fail = [&](grpc::StatusCode code, const std::string& detail) {
    outcome.code = code;
    outcome.error = "unlimited-ocr collector: " + detail;
    return std::move(outcome);
  };
  if (!parse::UnlimitedOcrOptions::ViewMode_IsValid(options.view_mode())) {
    return fail(grpc::StatusCode::INVALID_ARGUMENT, "unknown view_mode");
  }
  const auto deadline = capped_collector_deadline(inbound_deadline, kDeadline);
  const auto stop = [&] {
    return (cancelled && cancelled()) || std::chrono::system_clock::now() >= deadline;
  };
  const double dpi = render_scale > 0.0 ? render_scale * 72.0 : kDefaultRenderDpi;
  std::shared_ptr<PageSource> source;
  try {
    source = open_in_memory_document(bytes, pdf, dpi,
                                     SourceOpening::kOnFirstUse);
  } catch (...) {
    return outcome_from_exception(std::current_exception());
  }
  if (!source) return fail(grpc::StatusCode::INVALID_ARGUMENT, "no pages");
  const PageSourceWatch source_watch(source, deadline, stop);
  int pages = 0;
  try {
    pages = source->page_count();
  } catch (...) {
    if (cancelled && cancelled()) return cancelled_outcome();
    if (stop()) return fail(grpc::StatusCode::DEADLINE_EXCEEDED, "deadline opening document");
    return outcome_from_exception(std::current_exception());
  }
  if (pages <= 0) return fail(grpc::StatusCode::INVALID_ARGUMENT, "no pages");

  auto stub = ocr::UnlimitedOcrService::NewStub(channel);
  grpc::ClientContext context;
  context.set_deadline(deadline);
  const CancelWatch watch(context, cancelled);
  auto stream = stub->ParseDocument(&context);

  // Render one page at a time while draining responses. Skipping a bad
  // render would leave the peer waiting for a promised page.
  grpc::Status upload_error;
  std::atomic<bool> response_ended{false};
  ConcurrentUpload upload(context, [&] {
    ocr::ParseDocumentRequest frame;
    auto* first = frame.mutable_options();
    first->set_page_count(static_cast<uint32_t>(pages));
    first->set_emit_document(true);
    first->set_view_mode(static_cast<ocr::ViewMode>(options.view_mode()));
    first->set_page_window(options.page_window());
    first->set_max_tokens_per_page(options.max_tokens_per_page());
    first->set_abort_on_error(options.abort_on_error());
    if (!stream->Write(frame)) return;
    for (int page = 1; page <= pages; ++page) {
      if (response_ended.load()) return;
      try {
        const cv::Mat raster = source->render_page(page);
        std::vector<unsigned char> png;
        if (raster.empty() || !cv::imencode(".png", raster, png, kPngEncodeParams)) {
          throw std::runtime_error("could not render PNG");
        }
        auto* image = frame.mutable_page();
        image->set_page_no(static_cast<uint32_t>(page));
        image->set_width_px(static_cast<uint32_t>(raster.cols));
        image->set_height_px(static_cast<uint32_t>(raster.rows));
        image->set_png(png.data(), png.size());
        if (!stream->Write(frame)) return;
      } catch (...) {
        // A peer rejection cancels the renderer below. Do not cancel
        // the OCR call in response and lose its original status.
        if (response_ended.load()) return;
        upload_error = status_from_exception(std::current_exception());
        context.TryCancel();
        return;
      }
    }
    stream->WritesDone();
  });

  // Keep draining after a protocol error. Finish may carry a more precise
  // failure, e.g. ABORTED after a page failure with abort_on_error.
  DecodeRecord record;
  std::string protocol_error;
  ocr::ParseDocumentResponse event;
  while (stream->Read(&event)) {
    if (protocol_error.empty()) {
      protocol_error = record.accept(event, static_cast<uint32_t>(pages), outcome);
    }
  }
  // Admission can fail while a PDF render is still blocked. Release
  // that call before joining the writer, without cancelling Finish.
  response_ended.store(true);
  source->cancel();
  upload.join();
  const auto status = stream->Finish();
  if (!upload_error.ok() && (status.ok() || status.error_code() == grpc::StatusCode::CANCELLED)) {
    if (cancelled && cancelled()) return cancelled_outcome();
    if (stop()) return fail(grpc::StatusCode::DEADLINE_EXCEEDED, "deadline rendering page");
    return fail(upload_error.error_code(), upload_error.error_message());
  }
  if (!status.ok()) {
    outcome.code = status.error_code();
    outcome.error = collector_status_text(kName, status);
    return outcome;
  }
  if (!protocol_error.empty()) return fail(grpc::StatusCode::DATA_LOSS, protocol_error);
  if (!record.complete) return fail(grpc::StatusCode::DATA_LOSS, "missing ParseComplete");
  for (auto& trace : *record.traces.mutable_generation_traces()) {
    *outcome.document.add_generation_traces() = std::move(trace);
  }
  outcome.success = true;
  return outcome;
}

}  // namespace grparse
