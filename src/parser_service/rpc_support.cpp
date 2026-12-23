#include "rpc_support.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <google/protobuf/message.h>
#include <google/protobuf/repeated_ptr_field.h>
#include <grpcpp/grpcpp.h>

#include "grparse/collector_coordinator.h"
#include "grparse/document_parser_service.h"
#include "grparse/prometheus_metrics.h"
#include "../source_parse.h"
#include "../targets/target_step.h"

namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

bool is_rejection_code(grpc::StatusCode code) {
  switch (code) {
    case grpc::StatusCode::INVALID_ARGUMENT:
    case grpc::StatusCode::FAILED_PRECONDITION:
    case grpc::StatusCode::PERMISSION_DENIED:
    case grpc::StatusCode::UNIMPLEMENTED:
    case grpc::StatusCode::RESOURCE_EXHAUSTED:
      return true;
    default:
      return false;
  }
}

// What a copy of the request's sources holds: the chunk surfaces copy them
// into the ConvertDocumentRequest the shared parse reads.
uint64_t sources_bytes(
    const google::protobuf::RepeatedPtrField<pipestream::parse::v1::Source>& sources) {
  uint64_t total = 0;
  for (const auto& source : sources) total += source.ByteSizeLong();
  return total;
}

}  // namespace

std::string_view request_doctype(
    const google::protobuf::RepeatedPtrField<pipestream::parse::v1::Source>& sources) {
  if (sources.size() == 1 && sources.Get(0).has_file()) {
    return classify_doctype(pipestream::parse::v1::INPUT_FORMAT_UNSPECIFIED,
                            sources.Get(0).file().filename());
  }
  return "other";
}

void record_rpc_completion(const SourceParse& parsed, const grpc::Status& status,
                           bool partial_success,
                           std::chrono::steady_clock::time_point started) {
  const auto elapsed_ns = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - started)
          .count());
  DocumentCompletionStatus completion = DocumentCompletionStatus::kSuccess;
  if (!status.ok()) {
    completion = (!parsed.collectors_ran && is_rejection_code(status.error_code()))
                     ? DocumentCompletionStatus::kRejected
                     : DocumentCompletionStatus::kFailure;
  } else if (partial_success) {
    completion = DocumentCompletionStatus::kPartialSuccess;
  }
  record_document_completion(parsed.doctype, completion, elapsed_ns);
}

void report_failures(const std::vector<CollectorFailureInfo>& failures,
                     google::protobuf::RepeatedPtrField<pipestream::parse::v1::ErrorItem>* errors) {
  for (const auto& failure : failures) {
    auto* error = errors->Add();
    error->set_component_type(pipestream::parse::v1::COMPONENT_TYPE_PIPELINE);
    error->set_module_name(std::string("collector:") + collector_name(failure.id));
    error->set_error_message(failure.error);
    error->set_category(failure_category_for(failure.code));
  }
}

grpc::Status refuse_target(const pipestream::parse::v1::Target& target,
                           const std::string& surface) {
  if (!targets::needs_delivery(target)) return grpc::Status::OK;
  return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                      surface + " does not deliver to a target; its chunks return in the "
                                "response body only");
}

uint64_t chunk_charge(
    const google::protobuf::Message& request,
    const google::protobuf::RepeatedPtrField<pipestream::parse::v1::Source>& sources) {
  return request.ByteSizeLong() + sources_bytes(sources) + decoded_source_bytes(sources);
}

grpc::ServerUnaryReactor* finish_inline(grpc::CallbackServerContext* context,
                                        grpc::Status status) {
  auto* reactor = context->DefaultReactor();
  reactor->Finish(std::move(status));
  return reactor;
}

}  // namespace grparse
