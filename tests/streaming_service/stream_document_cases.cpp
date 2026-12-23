// StreamDocument: the envelopes of a batch of inline sources, and what each
// carries of the unary conversion.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "google/rpc/status.pb.h"
#include "grparse/base64.h"
#include "../../src/source_parse.h"
#include "support/check.h"

namespace streaming_service_test {
namespace {

bool is_status(const pipestream::parse::v1::StreamDocumentResponse& envelope,
               pipestream::parse::v1::StreamStatus::Phase phase) {
  return envelope.has_status() && envelope.status().phase() == phase;
}

}  // namespace

// StreamDocument over inline sources: the envelopes run QUEUED, STARTED,
// then per source PROCESSING and either EXPORTING, the final_document, its
// source_outputs and a source_result, or an error with a failed
// source_result, and close with COMPLETED. The final_document and the
// exports are the ones the unary ConvertSource returns for the same bytes
// and options, and a failed source does not stop the next one.
void verify_stream_document_inline_sources(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  auto client = server->stub();
  const auto convert = unary_request();
  grpc::ClientContext unary_context;
  unary_context.set_deadline(std::chrono::system_clock::now() + 10s);
  parsev1::ConvertSourceResponse unary;
  require(server->unary_stub()->ConvertSource(&unary_context, convert, &unary).ok(),
          "the unary conversion the stream is compared with");

  auto request = stream_document_request(convert);
  request.set_request_id("req-377");
  auto* broken = request.mutable_request()->add_sources()->mutable_file();
  broken->set_filename("broken.png");
  broken->set_base64_string("%%%%");
  *request.mutable_request()->add_sources() = convert.request().sources(0);

  const EnvelopeRun run = run_stream_document(client.get(), request);
  require(run.status.ok(), "StreamDocument finishes OK: " + run.status.error_message());
  require_envelope_order(run, "req-377", "inline sources");
  const auto& envelopes = run.envelopes;
  require(envelopes.size() == 16,
          "QUEUED, STARTED, five envelopes for each converted source and three for the "
          "failed one, COMPLETED; got " +
              std::to_string(envelopes.size()));
  require(is_status(envelopes[0], parsev1::StreamStatus::PHASE_QUEUED) &&
              !envelopes[0].has_source_index() && envelopes[0].status().num_docs() == 3,
          "the stream opens QUEUED with the source count");
  require(is_status(envelopes[1], parsev1::StreamStatus::PHASE_STARTED), "then STARTED");
  // Where each source's envelopes start: the failed one in the middle
  // sends no EXPORTING and no source_outputs.
  const size_t first[] = {2, 7, 10};
  for (uint32_t index = 0; index < 3; ++index) {
    const bool converted = index != 1;
    const auto& processing = envelopes[first[index]];
    const auto& outcome = envelopes[first[index] + (converted ? 2 : 1)];
    const auto& result = envelopes[first[index] + (converted ? 4 : 2)];
    const std::string label = "sources[" + std::to_string(index) + "]";
    require(is_status(processing, parsev1::StreamStatus::PHASE_PROCESSING) &&
                processing.source_index() == index &&
                processing.status().num_processed() == index,
            label + " opens with PROCESSING");
    require(outcome.has_source_index() && outcome.source_index() == index &&
                result.has_source_result() && result.source_index() == index &&
                result.source_result().source_index() == index,
            label + "'s envelopes are scoped to it");
    if (index == 1) {
      require(outcome.has_error() && !outcome.error().terminal() &&
                  outcome.error().code() == parsev1::STREAM_ERROR_CODE_INVALID_ARGUMENT &&
                  outcome.error().has_failure() &&
                  outcome.error().failure().category() == parsev1::FAILURE_CATEGORY_POLICY &&
                  !outcome.error().failure().retryable(),
              "an undecodable source fails with a typed, classified error");
      require(!result.source_result().success() && result.source_result().has_error_message() &&
                  result.source_result().filename() == "broken.png",
              "its source_result reports the failure");
      require(result.source_result().status() == parsev1::CONVERSION_STATUS_FAILURE &&
                  result.source_result().collector_failures_size() == 0,
              "and types it: status FAILURE, no Document a collector is missing from");
      continue;
    }
    const auto& exporting = envelopes[first[index] + 1];
    const auto& outputs = envelopes[first[index] + 3];
    require(is_status(exporting, parsev1::StreamStatus::PHASE_EXPORTING) &&
                exporting.source_index() == index,
            label + " reports EXPORTING before its results");
    require(outcome.has_final_document(), label + " streams its final_document");
    require(same_message(outcome.final_document(), unary.response().document().doc()),
            label + "'s final_document is the unary ConvertSource Document");
    require(outputs.has_source_outputs() && outputs.source_index() == index &&
                outputs.source_outputs().exports().text() == "one\ntwo\nthree" &&
                same_message(outputs.source_outputs().exports(),
                             unary.response().document().exports()),
            label + "'s source_outputs carries the unary exports");
    require(result.source_result().success() && result.source_result().filename() == "image.png" &&
                !result.source_result().has_error_message(),
            label + "'s source_result reports success");
    require(result.source_result().status() == parsev1::CONVERSION_STATUS_SUCCESS &&
                result.source_result().collector_failures_size() == 0,
            label + "'s source_result is a full conversion: status SUCCESS, no failed collector");
  }
  const auto& closing = envelopes.back();
  require(is_status(closing, parsev1::StreamStatus::PHASE_COMPLETED) &&
              closing.status().num_processed() == 3 && closing.status().num_succeeded() == 2 &&
              closing.status().num_failed() == 1 && closing.status().progress_percentage() == 1.0F,
          "the stream closes COMPLETED with the counts");

  // No source converted: the stream still runs every source and closes
  // FAILED, OK on the wire; the envelopes carry the failure.
  parsev1::StreamDocumentRequest failing;
  *failing.mutable_request()->add_sources()->mutable_file() = *broken;
  const EnvelopeRun failed = run_stream_document(client.get(), failing);
  require(failed.status.ok(), "a stream whose every source failed still finishes OK");
  require_envelope_order(failed, std::nullopt, "failing source");
  require(failed.envelopes.size() == 6 && failed.envelopes[3].has_error() &&
              is_status(failed.envelopes.back(), parsev1::StreamStatus::PHASE_FAILED) &&
              failed.envelopes.back().status().num_failed() == 1,
          "and closes FAILED");
}

// A source one collector failed on while another converted it is a partial
// conversion, and its source_result says so in typed fields: success stays
// true (a Document was produced), status is PARTIAL_SUCCESS as the unary
// ConvertSource reports it for the same request, and collector_failures
// names the leg with the category the unary ErrorItem carries. The joined
// error_message stays for readers that predate them.
void verify_stream_document_types_a_partial_conversion(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  // The email collector is not configured here, so it fails beside CV.
  auto convert = unary_request();
  convert.mutable_request()->mutable_options()->add_collectors(parsev1::COLLECTOR_GRPARSE_CV);
  convert.mutable_request()->mutable_options()->add_collectors(parsev1::COLLECTOR_EMAIL);
  grpc::ClientContext unary_context;
  unary_context.set_deadline(std::chrono::system_clock::now() + 10s);
  parsev1::ConvertSourceResponse unary;
  require(server->unary_stub()->ConvertSource(&unary_context, convert, &unary).ok(),
          "the unary conversion the stream is compared with");
  require(unary.response().status() == parsev1::CONVERSION_STATUS_PARTIAL_SUCCESS &&
              unary.response().errors_size() == 1 &&
              unary.response().errors(0).module_name() == "collector:email" &&
              unary.response().errors(0).category() == parsev1::FAILURE_CATEGORY_BACKEND_FAILURE,
          "the unary surface reports the failed email leg as a partial success");

  auto client = server->stub();
  const EnvelopeRun run = run_stream_document(client.get(), stream_document_request(convert));
  require(run.status.ok(), "a partial conversion still streams: " + run.status.error_message());
  const parsev1::StreamSourceResult* result = nullptr;
  bool document_sent = false;
  for (const auto& envelope : run.envelopes) {
    if (envelope.has_final_document()) document_sent = true;
    if (envelope.has_source_result()) result = &envelope.source_result();
  }
  require(document_sent && result != nullptr,
          "the surviving collector's Document and the source_result arrive");
  require(result->success(), "success says a Document was produced");
  require_equal(std::string(parsev1::ConversionStatus_Name(result->status())),
                std::string("CONVERSION_STATUS_PARTIAL_SUCCESS"),
                "the source_result's status tells the partial conversion from a full one");
  require_equal(result->collector_failures_size(), 1, "one typed failure for the one failed leg");
  const auto& failure = result->collector_failures(0);
  require(failure.collector() == parsev1::COLLECTOR_EMAIL,
          "the failure names its collector as an enum, not inside a string");
  require(failure.category() == unary.response().errors(0).category(),
          "with the category the unary ErrorItem carries: " +
              parsev1::FailureCategory_Name(failure.category()));
  require_equal(failure.error(), unary.response().errors(0).error_message(),
                "and the collector's own error text");
  require(result->has_error_message() &&
              result->error_message() == "collector:email: " + failure.error(),
          "error_message keeps its line for older readers: " + result->error_message());
  const auto& closing = run.envelopes.back();
  require(is_status(closing, parsev1::StreamStatus::PHASE_COMPLETED) &&
              closing.status().num_partially_succeeded() == 1 &&
              closing.status().num_succeeded() == 0 && closing.status().num_failed() == 0,
          "the closing counts place the source under partially succeeded");
}

// What the stream refuses as a whole is refused before any envelope, with
// the status the unary surface would give.
void verify_stream_document_refuses_requests(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  auto client = server->stub();
  const EnvelopeRun empty = run_stream_document(client.get(), {});
  require(empty.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              empty.envelopes.empty(),
          "a request without a source is refused without an envelope");

  auto targeted = stream_document_request(unary_request());
  targeted.mutable_request()->mutable_target()->mutable_zip();
  const EnvelopeRun target = run_stream_document(client.get(), targeted);
  require(target.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              target.status.error_message().contains("target") && target.envelopes.empty(),
          "a delivery target is refused: " + target.status.error_message());
  // The refusal is typed: a program reads which request field the stream
  // cannot serve without parsing the message.
  google::rpc::Status rich;
  parsev1::OptionRejection rejection;
  require(rich.ParseFromString(target.status.error_details()) && rich.details_size() == 1 &&
              rich.details(0).UnpackTo(&rejection),
          "the target refusal carries an OptionRejection");
  require(rejection.option_path() == "target" &&
              rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED &&
              rejection.rejected_value_raw() == "zip",
          "the OptionRejection names the target and its kind; got " +
              rejection.ShortDebugString());

  auto unsupported = stream_document_request(unary_request());
  unsupported.mutable_request()->mutable_options()->set_ocr_engine(
      parsev1::OCR_ENGINE_EASYOCR);
  grpc::ClientContext unary_context;
  parsev1::ConvertSourceRequest unary;
  *unary.mutable_request() = unsupported.request();
  parsev1::ConvertSourceResponse ignored;
  const grpc::Status unary_status =
      server->unary_stub()->ConvertSource(&unary_context, unary, &ignored);
  const EnvelopeRun options = run_stream_document(client.get(), unsupported);
  require(!options.status.ok() && options.status.error_code() == unary_status.error_code() &&
              options.envelopes.empty(),
          "invalid options are refused as ConvertSource refuses them: " +
              options.status.error_message());
}

// A client that cancels mid-stream ends the call CANCELLED, and the page
// work still queued for it is cancelled rather than run.
void verify_stream_document_cancels_with_the_client() {
  TestServer server(200ms);
  auto client = server.stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto reader = client->StreamDocument(&context, stream_document_request(unary_request()));
  pipestream::parse::v1::StreamDocumentResponse envelope;
  bool processing = false;
  while (!processing && reader->Read(&envelope)) {
    processing = is_status(envelope, pipestream::parse::v1::StreamStatus::PHASE_PROCESSING);
  }
  require(processing, "the stream reaches its first source");
  context.TryCancel();
  bool final_document = false;
  while (reader->Read(&envelope)) final_document = final_document || envelope.has_final_document();
  require(reader->Finish().error_code() == grpc::StatusCode::CANCELLED,
          "a cancelled StreamDocument ends CANCELLED");
  require(!final_document, "no final_document follows the cancel");
  for (int attempt = 0; attempt < 100 && server.metrics().pages_cancelled == 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(server.metrics().pages_cancelled > 0, "the cancel reached the queued page work");
}

namespace {

// Element-wise same_message over two repeated fields.
template <typename Message>
bool same_messages(const google::protobuf::RepeatedPtrField<Message>& a,
                   const google::protobuf::RepeatedPtrField<Message>& b) {
  return std::ranges::equal(a, b, [](const Message& left, const Message& right) {
    return same_message(left, right);
  });
}

}  // namespace

// StreamDocument delivers the conversion ConvertSource returns, not the
// Document alone: after an EXPORTING status, each converted source sends its
// final_document and then a source_outputs envelope with the exports, the
// chunks, the structure findings, the confidence and the offset table of
// the unary response for the same source and options. The two sources
// cover both kinds of content: a storage page whose table breaks the cell
// limit (findings, no CV page to grade) and a raster the CV path reads
// (confidence, no finding).
void verify_stream_document_sends_the_whole_conversion(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  parsev1::StreamDocumentRequest request;
  auto* table = request.mutable_request()->add_sources()->mutable_file();
  table->set_filename("table.confluence");
  table->set_base64_string(grparse::encode_base64(kStorageTable, sizeof(kStorageTable) - 1));
  *request.mutable_request()->add_sources() = unary_request().request().sources(0);
  auto* options = request.mutable_request()->mutable_options();
  options->add_to_formats(parsev1::OUTPUT_FORMAT_MARKDOWN);
  options->add_to_formats(parsev1::OUTPUT_FORMAT_CHUNKS);
  options->set_structure_validation(parsev1::STRUCTURE_VALIDATION_REPORT);
  options->mutable_structure_table_cell_limits()->set_max_table_cells(3);

  auto client = server->stub();
  const EnvelopeRun run = run_stream_document(client.get(), request);
  require(run.status.ok(), "the stream finishes OK: " + run.status.error_message());
  require_envelope_order(run, std::nullopt, "whole conversion");
  const auto& envelopes = run.envelopes;
  const auto outputs_sent = std::ranges::count_if(
      envelopes, [](const auto& envelope) { return envelope.has_source_outputs(); });
  require(outputs_sent == 2,
          "each of the two converted sources sends its source_outputs; got " +
              std::to_string(outputs_sent));
  require(envelopes.size() == 13,
          "QUEUED, STARTED, two sources of five envelopes, COMPLETED; got " +
              std::to_string(envelopes.size()));

  for (uint32_t index = 0; index < 2; ++index) {
    const std::string label = "sources[" + std::to_string(index) + "]";
    parsev1::ConvertSourceRequest convert;
    *convert.mutable_request()->add_sources() = request.request().sources(static_cast<int>(index));
    *convert.mutable_request()->mutable_options() = request.request().options();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    parsev1::ConvertSourceResponse unary;
    const grpc::Status converted = server->unary_stub()->ConvertSource(&context, convert, &unary);
    require(converted.ok(), label + " converts over ConvertSource: " + converted.error_message());
    const auto& expected = unary.response();

    const auto& processing = envelopes[2 + index * 5];
    const auto& exporting = envelopes[3 + index * 5];
    const auto& document = envelopes[4 + index * 5];
    const auto& outputs = envelopes[5 + index * 5];
    const auto& result = envelopes[6 + index * 5];
    require(is_status(processing, parsev1::StreamStatus::PHASE_PROCESSING) &&
                processing.source_index() == index,
            label + " opens with PROCESSING");
    require(is_status(exporting, parsev1::StreamStatus::PHASE_EXPORTING) &&
                exporting.source_index() == index && exporting.status().num_processed() == index,
            label + " reports EXPORTING once it parsed");
    require(document.has_final_document() &&
                same_message(document.final_document(), expected.document().doc()),
            label + "'s final_document is the unary Document");
    require(outputs.has_source_outputs() && outputs.source_index() == index,
            label + "'s source_outputs follows its final_document");
    require(result.has_source_result() && result.source_result().success(),
            label + " closes with its source_result");

    const auto& sent = outputs.source_outputs();
    require(sent.exports().has_md() && !sent.exports().md().empty() &&
                same_message(sent.exports(), expected.document().exports()),
            label + "'s exports are the unary exports");
    require(sent.chunks_size() > 0 && same_messages(sent.chunks(), expected.chunks()),
            label + "'s chunks are the unary chunks; got " + std::to_string(sent.chunks_size()) +
                " where " + std::to_string(expected.chunks_size()) + " were due");
    require(same_messages(sent.structure_findings(), expected.structure_findings()),
            label + "'s structure findings are the unary findings");
    require(sent.has_confidence() == expected.has_confidence() &&
                same_message(sent.confidence(), expected.confidence()),
            label + "'s confidence is the unary confidence");
    require(sent.text_offsets_size() > 0 &&
                same_messages(sent.text_offsets(), expected.text_offsets()),
            label + "'s offset table is the unary offset table");
    // Each kind of content reaches the comparison non-empty on one source.
    if (index == 0) {
      require(rules_on_the_wire(sent.structure_findings()) ==
                  std::vector<int>{parsev1::STRUCTURE_RULE_TABLE_CELLS_OVER_LIMIT} &&
                  !sent.has_confidence(),
              "the storage table's cell finding streams, with no CV confidence");
    } else {
      require(sent.has_confidence() && sent.structure_findings().empty(),
              "the raster's confidence streams, with no finding");
    }
  }
}

// An option the server accepts and does not apply as named is named on the
// response of every surface that takes ConvertDocumentOptions, typed and
// the same everywhere: the unary conversion, StreamDocument's source_outputs
// (its completion of a source), both chunk RPCs' response and StreamChunks'
// summary. A request that sets none of them carries no notice.
void verify_ignored_options_are_noticed_on_every_surface(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  parsev1::ConvertDocumentOptions options;
  options.set_table_mode(parsev1::TABLE_FORMER_MODE_ACCURATE);
  options.set_pdf_backend(parsev1::PDF_BACKEND_DLPARSE_V4);
  options.mutable_picture_description_local()->set_repo_id("HuggingFaceTB/SmolVLM-256M-Instruct");
  options.mutable_picture_description_local()->set_prompt("Describe this image.");
  (*options.mutable_picture_classification_custom_config())["threshold"].set_double_value(0.5);
  parsev1::Source source;
  source.mutable_file()->set_filename("handbook.confluence");
  source.mutable_file()->set_base64_string(
      grparse::encode_base64(kStorageBody, sizeof(kStorageBody) - 1));

  const auto paths = [](const google::protobuf::RepeatedPtrField<parsev1::OptionNotice>& sent) {
    std::string joined;
    for (const auto& notice : sent) joined += notice.option_path() + ";";
    return joined;
  };
  const std::string expected_paths =
      "pdf_backend;table_mode;picture_description_local.prompt;"
      "picture_classification_custom_config.threshold;";

  auto client = server->unary_stub();
  parsev1::ConvertSourceRequest convert;
  *convert.mutable_request()->add_sources() = source;
  *convert.mutable_request()->mutable_options() = options;
  parsev1::ConvertSourceResponse unary;
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    const grpc::Status status = client->ConvertSource(&context, convert, &unary);
    require(status.ok(), "a request with ignored options still converts: " + status.error_message());
  }
  const auto& notices = unary.response().option_notices();
  require(paths(notices) == expected_paths,
          "ConvertSource names every ignored option, in field order; got '" + paths(notices) + "'");
  require(notices.Get(0).reason() ==
                  parsev1::OPTION_NOTICE_REASON_IGNORED_SINGLE_IMPLEMENTATION &&
              notices.Get(2).reason() == parsev1::OPTION_NOTICE_REASON_IGNORED_NOT_FORWARDED &&
              notices.Get(3).reason() == parsev1::OPTION_NOTICE_REASON_READ_BY_ANOTHER_STAGE,
          "each notice carries its typed reason");

  {
    parsev1::StreamDocumentRequest request;
    *request.mutable_request() = convert.request();
    auto stream_client = server->stub();
    const EnvelopeRun run = run_stream_document(stream_client.get(), request);
    require(run.status.ok(), "the stream finishes OK: " + run.status.error_message());
    const auto outputs = std::ranges::find_if(
        run.envelopes, [](const auto& envelope) { return envelope.has_source_outputs(); });
    require(outputs != run.envelopes.end(), "the stream sends the source's outputs");
    require(same_messages(outputs->source_outputs().option_notices(), notices),
            "StreamDocument's source_outputs carries the unary notices; got '" +
                paths(outputs->source_outputs().option_notices()) + "'");
  }
  {
    parsev1::ChunkHierarchicalSourceRequest request;
    *request.mutable_request()->add_sources() = source;
    *request.mutable_request()->mutable_convert_options() = options;
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    parsev1::ChunkHierarchicalSourceResponse response;
    const grpc::Status status = client->ChunkHierarchicalSource(&context, request, &response);
    require(status.ok(), "the hierarchical chunks: " + status.error_message());
    require(same_messages(response.response().option_notices(), notices),
            "ChunkHierarchicalSource carries the unary notices; got '" +
                paths(response.response().option_notices()) + "'");
  }
  {
    parsev1::ChunkHybridSourceRequest request;
    *request.mutable_request()->add_sources() = source;
    *request.mutable_request()->mutable_convert_options() = options;
    request.mutable_request()->mutable_chunking_options()->set_max_tokens(64);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    parsev1::ChunkHybridSourceResponse response;
    const grpc::Status status = client->ChunkHybridSource(&context, request, &response);
    require(status.ok(), "the hybrid chunks: " + status.error_message());
    require(same_messages(response.response().option_notices(), notices),
            "ChunkHybridSource carries the unary notices; got '" +
                paths(response.response().option_notices()) + "'");
  }
  {
    parsev1::StreamChunksRequest request;
    *request.mutable_hierarchical()->add_sources() = source;
    *request.mutable_hierarchical()->mutable_convert_options() = options;
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto reader = client->StreamChunks(&context, request);
    parsev1::StreamChunksResponse message;
    std::optional<parsev1::StreamChunksSummary> summary;
    while (reader->Read(&message)) {
      if (message.has_summary()) summary = message.summary();
    }
    const grpc::Status status = reader->Finish();
    require(status.ok() && summary.has_value(),
            "StreamChunks ends with its summary: " + status.error_message());
    require(same_messages(summary->option_notices(), notices),
            "StreamChunks' summary carries the unary notices; got '" +
                paths(summary->option_notices()) + "'");
  }
  {
    convert.mutable_request()->clear_options();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    parsev1::ConvertSourceResponse plain;
    const grpc::Status status = client->ConvertSource(&context, convert, &plain);
    require(status.ok(), "the plain request converts: " + status.error_message());
    require(plain.response().option_notices().empty(),
            "a request that sets no ignored option carries no notice; got '" +
                paths(plain.response().option_notices()) + "'");
  }
}

}  // namespace streaming_service_test
