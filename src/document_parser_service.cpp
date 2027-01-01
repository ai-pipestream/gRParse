// The service's own state, the conversion RPCs and the service's information.
// The chunking and the task RPCs are in parser_service/.

#include "grparse/document_parser_service.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "grparse/service_health.h"
#include "grparse/service_version.h"
#include "conversion_outputs.h"
#include "parser_service/call_reactors.h"
#include "parser_service/rpc_support.h"
#include "source_parse.h"
#include "targets/target_step.h"
#include "task_registry.h"

namespace pipestream = ai::pipestream;

namespace grparse {

DocumentParserService::DocumentParserService(PageScheduler& scheduler,
                                             std::shared_ptr<CollectorEndpoints> endpoints,
                                             CallExecutor::Options executor_options,
                                             std::optional<RepairOptions> repair,
                                             std::shared_ptr<EmbeddingEngine> embedding_engine,
                                             EmbeddingConfig embedding_config,
                                             std::shared_ptr<InflightBytes> inflight)
    : scheduler_(scheduler),
      endpoints_(std::move(endpoints)),
      repair_(std::move(repair)),
      embedder_(std::move(embedding_engine), std::move(embedding_config)),
      inflight_(std::move(inflight)),
      tasks_(std::make_unique<TaskRegistry>(TaskRegistryOptions{}, inflight_)),
      executor_(executor_options) {}

DocumentParserService::~DocumentParserService() {
  // Before the executor joins: a task still queued or running sees its
  // ParseCall cancelled and ends instead of running to completion.
  tasks_->stop();
}

grpc::ServerWriteReactor<pipestream::parse::v1::ConvertSourceStreamResponse>*
DocumentParserService::ConvertSourceStream(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::ConvertSourceStreamRequest* request) {
  const uint64_t charge =
      request->ByteSizeLong() + decoded_source_bytes(request->request().sources());
  const std::string_view initial_doctype = request_doctype(request->request().sources());
  return new ParseWriteReactor<pipestream::parse::v1::ConvertSourceStreamResponse>(
      context, executor_, inflight_, charge, initial_doctype,
      [this, context, request, initial_doctype](
          std::vector<pipestream::parse::v1::ConvertSourceStreamResponse>* messages,
          InflightCharge* fetched_charge) {
        const auto started = std::chrono::steady_clock::now();
        SourceParse parsed;
        parsed.doctype = initial_doctype;
        bool partial_success = false;
        auto& message = messages->emplace_back();
        grpc::Status status =
            convert_source(ParseCall(context), request->request(), "ConvertSourceStream",
                           &parsed, message.mutable_response(), &partial_success);
        if (status.ok()) {
          status = refuse_oversized_response(message, response_byte_cap_, "ConvertSourceStream");
        }
        record_rpc_completion(parsed, status, partial_success, started);
        if (!status.ok()) return status;
        *fetched_charge = std::move(parsed.fetched_charge);
        return grpc::Status::OK;
      });
}

grpc::ServerUnaryReactor* DocumentParserService::ExtractSource(
    grpc::CallbackServerContext* context, const pipestream::parse::v1::ExtractSourceRequest*,
    pipestream::parse::v1::ExtractSourceResponse*) {
  return finish_inline(context, grpc::Status(grpc::StatusCode::UNIMPLEMENTED,
                                             "ExtractSource: gRParse has no extraction collector "
                                             "yet (docling #4218, docling-serve #695)"));
}

grpc::ServerUnaryReactor* DocumentParserService::ClearConverters(
    grpc::CallbackServerContext* context, const pipestream::parse::v1::ClearConvertersRequest*,
    pipestream::parse::v1::ClearConvertersResponse* response) {
  response->mutable_response()->set_status("ok");
  return finish_inline(context, grpc::Status::OK);
}

grpc::Status refuse_oversized_response(const google::protobuf::MessageLite& response,
                                       uint64_t cap, const std::string& surface) {
  const uint64_t bytes = response.ByteSizeLong();
  if (bytes <= cap) return grpc::Status::OK;
  return grpc::Status(
      grpc::StatusCode::RESOURCE_EXHAUSTED,
      surface + ": the response is " + std::to_string(bytes) + " bytes, over the " +
          std::to_string(cap) +
          " byte unary response limit (GRPARSE_MAX_RESPONSE_BYTES); convert this document "
          "over StreamProcessDocument, which delivers the document page by page and names "
          "on its complete event the steps it does not run (DocumentComplete.omitted_steps), "
          "or request fewer to_formats");
}

grpc::Status DocumentParserService::convert_source(
    const ParseCall& call, const pipestream::parse::v1::ConvertDocumentRequest& request,
    const std::string& surface, SourceParse* parsed,
    pipestream::parse::v1::ConvertDocumentResponse* converted, bool* partial_success) {
  const auto started = std::chrono::steady_clock::now();
  const grpc::Status parse_status =
      parse_source(call, request, scheduler_, endpoints_, repair_,
                   SourceAdmission{inflight_, fetch_slots_}, surface, parsed);
  if (!parse_status.ok()) return parse_status;
  auto& result = parsed->result;
  *partial_success = !result.failures.empty();
  auto* document_response = converted->mutable_document();
  document_response->set_filename(parsed->filename.string());
  auto* document = document_response->mutable_doc();
  *document = std::move(result.document);
  report_failures(result.failures, converted->mutable_errors());
  // The same function fills StreamDocument's source_outputs, so the two
  // surfaces answer a request with the same conversion.
  if (grpc::Status outputs =
          fill_conversion_outputs(surface, request.options(), document, parsed,
                                  document_response->mutable_exports(), converted,
                                  [&call] { return call.cancelled(); });
      !outputs.ok()) {
    return outputs;
  }
  // The conversion's own status is settled before the target runs: the
  // bundle a target delivers carries the response's status and errors as
  // they stand here, so whoever reads the bucket sees a partial conversion
  // as one.
  converted->set_status(result.failures.empty()
                            ? pipestream::parse::v1::CONVERSION_STATUS_SUCCESS
                            : pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS);
  // The target delivers the same conversion somewhere else; the response
  // body above keeps everything it already carries either way. It runs
  // here on the conversion's own worker because it compresses and uploads,
  // which is not work a gRPC event thread may be handed.
  const auto& target = request.target();
  if (targets::needs_delivery(target)) {
    const grpc::Status delivered =
        targets::deliver(target, *converted, converted->mutable_target_result());
    if (!delivered.ok()) {
      // Delivery is additive, never a replacement: the conversion the
      // response already carries survives a store that would not take it.
      // The failure lands as an error item and a partial status, except a
      // misconfigured target itself, which the caller must fix and gets
      // told about at the RPC layer.
      if (delivered.error_code() == grpc::StatusCode::INVALID_ARGUMENT ||
          delivered.error_code() == grpc::StatusCode::UNIMPLEMENTED) {
        return delivered;
      }
      converted->set_status(pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS);
      *partial_success = true;
      auto* error = converted->add_errors();
      error->set_component_type(pipestream::parse::v1::COMPONENT_TYPE_PIPELINE);
      error->set_module_name("target-delivery");
      error->set_error_message(delivered.error_message());
      error->set_category(pipestream::parse::v1::FAILURE_CATEGORY_TARGET_UNAVAILABLE);
    }
  }
  converted->set_processing_time(
      std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
  (*converted->mutable_timings())["total"] = converted->processing_time();
  // Full ProfilingItem sample matching serve's additive profiling map; totals
  // stay on timings for older clients.
  auto& profile = (*converted->mutable_profiling())["total"];
  profile.set_scope(pipestream::parse::v1::PROFILING_SCOPE_DOCUMENT);
  profile.set_count(1);
  profile.add_times(converted->processing_time());
  return grpc::Status::OK;
}

grpc::ServerUnaryReactor* DocumentParserService::ConvertSource(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::ConvertSourceRequest* request,
    pipestream::parse::v1::ConvertSourceResponse* response) {
  // The wire message and the copy its base64 source decodes to; a remote
  // source's fetched copy is charged after the fetch (parse_source).
  const uint64_t charge =
      request->ByteSizeLong() + decoded_source_bytes(request->request().sources());
  const std::string_view initial_doctype = request_doctype(request->request().sources());
  return new ParseUnaryReactor(
      context, executor_, inflight_, charge, initial_doctype,
      [this, context, request, response, initial_doctype] {
        const auto started = std::chrono::steady_clock::now();
        SourceParse parsed;
        parsed.doctype = initial_doctype;
        bool partial_success = false;
        grpc::Status status =
            convert_source(ParseCall(context), request->request(), "ConvertSource", &parsed,
                           response->mutable_response(), &partial_success);
        // Last, once the response is whole: a response the wire will not carry
        // is refused here, with a status that says what to do instead, rather
        // than failing in the transport after the call has done all its work.
        if (status.ok()) {
          status = refuse_oversized_response(*response, response_byte_cap_, "ConvertSource");
          if (!status.ok()) response->Clear();
        }
        record_rpc_completion(parsed, status, partial_success, started);
        return status;
      });
}

grpc::ServerUnaryReactor* DocumentParserService::Health(
    grpc::CallbackServerContext* context, const pipestream::parse::v1::HealthRequest*,
    pipestream::parse::v1::HealthResponse* response) {
  if (health_ != nullptr) {
    health_->describe(response);
  } else {
    // Nobody told this service what it was started with (set_health).
    response->set_state(pipestream::parse::v1::SERVING_STATE_NOT_SERVING);
    response->set_status(serving_status_text(pipestream::parse::v1::SERVING_STATE_NOT_SERVING));
  }
  response->set_version(std::string(kServiceVersion));
  return finish_inline(context, grpc::Status::OK);
}

grpc::ServerUnaryReactor* DocumentParserService::GetServiceInfo(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::GetServiceInfoRequest*,
    pipestream::parse::v1::GetServiceInfoResponse* response) {
  response->set_name("gRParse");
  response->set_version(std::string(kServiceVersion));
  auto* ui = response->mutable_ui();
  ui->set_title("gRParse");
  ui->set_path("/ui/grparse");
  ui->set_description("Diskless PDF/image to page-streamed protobuf with OCR and layout");
  const auto embeddings = embedder_.capabilities();
  if (embeddings.available()) *response->mutable_embeddings() = embeddings;
  return finish_inline(context, grpc::Status::OK);
}

}  // namespace grparse
