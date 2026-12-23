#include "grparse/document_collectors.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "collector_support.h"
#include "lol_html/lol_html_fold.h"
#include "lolhtml/v1/lolhtml_service.grpc.pb.h"

namespace grparse {

namespace lolv1 = lolhtml::v1;

namespace {

// The run's own report: a bail-out, and every rule that matched nothing. A
// rule that matched nothing is worth saying out loud, because an empty group
// and a mistyped selector look identical otherwise.
void note_finished(const lolv1::ExtractFinished& finished,
                   std::vector<Warning>* warnings) {
  if (finished.bailed_out()) {
    std::string prefix = "bailed out before the end of the document";
    if (finished.bytes_parsed() > 0) {
      prefix += " after " + std::to_string(finished.bytes_parsed()) + " bytes";
    }
    warnings->push_back(prefix + ": " + finished.bail_out_reason());
  }
  for (const auto& [rule, count] : finished.matches_by_rule()) {
    if (count == 0) warnings->push_back("rule '" + rule + "' matched nothing");
  }
}

// The in-band terminal error: the RPC itself still ends OK, so the outcome
// carries the collector's own code.
void note_error(const lolv1::StreamError& error, CollectorOutcome* outcome) {
  outcome->error = "lol-html collector: " + lolv1::ParseErrorCode_Name(error.code()) + ": " +
                   error.message();
  outcome->code = error.code() == lolv1::PARSE_ERROR_CODE_MEMORY_LIMIT_EXCEEDED
                      ? grpc::StatusCode::RESOURCE_EXHAUSTED
                      : grpc::StatusCode::INVALID_ARGUMENT;
}

}  // namespace

CollectorOutcome collect_lol_html_document(const std::shared_ptr<grpc::Channel>& channel,
                                           const std::optional<lolv1::ExtractOptions>& options,
                                           const std::string& bytes,
                                           CollectorDeadline inbound_deadline,
                                           CollectorCancelled cancelled) {
  CollectorOutcome outcome;
  if (!options.has_value()) {
    // Nothing to dial: the collector extracts what its selector rules name,
    // and this client never invents rules.
    outcome.error = "lol-html collector: a parse requires lol_html_options";
    outcome.code = grpc::StatusCode::INVALID_ARGUMENT;
    return outcome;
  }

  auto stub = lolv1::LolHtmlService::NewStub(channel);
  grpc::ClientContext context;
  context.set_deadline(capped_collector_deadline(inbound_deadline, kDeadline));
  const CancelWatch watch(context, std::move(cancelled));
  auto stream = stub->Extract(&context);

  lolv1::ExtractRequest request;
  *request.mutable_options() = *options;
  ConcurrentUpload upload(
      context, *stream, request, bytes, /*always_send_chunk=*/false,
      [&bytes](lolv1::ExtractRequest& frame, size_t offset, size_t length, bool /*last*/) {
        frame.set_chunk(bytes.data() + offset, length);
      });

  lol_html::LolHtmlFold fold(outcome.document, *options, outcome.warnings);
  bool finished_seen = false;
  bool error_seen = false;
  lolv1::ExtractResponse event;
  while (stream->Read(&event)) {
    switch (event.event_case()) {
      case lolv1::ExtractResponse::kStarted:
        fold.started(event.started());
        break;
      case lolv1::ExtractResponse::kElement:
        fold.element(event.element());
        break;
      case lolv1::ExtractResponse::kText:
        fold.text_node(event.text());
        break;
      case lolv1::ExtractResponse::kComment:
        fold.comment(event.comment());
        break;
      case lolv1::ExtractResponse::kDoctype:
        fold.doctype(event.doctype());
        break;
      case lolv1::ExtractResponse::kEndTag:
        fold.end_tag(event.end_tag());
        break;
      case lolv1::ExtractResponse::kFinished:
        fold.finish();
        finished_seen = true;
        note_finished(event.finished(), &outcome.warnings);
        break;
      case lolv1::ExtractResponse::kError:
        // Terminal and in-band by contract; the RPC itself still ends OK.
        fold.finish();
        error_seen = true;
        note_error(event.error(), &outcome);
        break;
      default:
        break;
    }
    event.Clear();
  }

  upload.join();
  const grpc::Status status = stream->Finish();
  if (!status.ok()) {
    outcome.error = std::string("lol-html collector: ") + status.error_message();
    outcome.code = map_code(status.error_code());
    return outcome;
  }
  if (error_seen) return outcome;
  if (!finished_seen) {
    outcome.error = "lol-html collector: stream ended without a terminal event";
    outcome.code = grpc::StatusCode::UNAVAILABLE;
    return outcome;
  }
  outcome.success = true;
  return outcome;
}

}  // namespace grparse
