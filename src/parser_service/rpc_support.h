#pragma once

// What the parser service's RPCs share: the metrics labels and completion
// they record, the failures they report, and what a request is charged.

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <google/protobuf/message.h>
#include <google/protobuf/repeated_ptr_field.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse.pb.h"
#include "grparse/collector_coordinator.h"
#include "../source_parse.h"

namespace grparse {

// The document type a request is counted under before its parse has named one.
std::string_view request_doctype(
    const google::protobuf::RepeatedPtrField<ai::pipestream::parse::v1::Source>& sources);

// Counts one finished RPC as a success, a partial one, a rejection (nothing was
// parsed) or a failure.
void record_rpc_completion(const SourceParse& parsed, const grpc::Status& status,
                           bool partial_success, std::chrono::steady_clock::time_point started);

// The collector failures of a parse, as the error list every conversion
// surface reports them under.
void report_failures(
    const std::vector<CollectorFailureInfo>& failures,
    google::protobuf::RepeatedPtrField<ai::pipestream::parse::v1::ErrorItem>* errors);

// The chunk responses have no target result to report a delivery in, so a
// target that asks for one is turned down rather than silently skipped.
grpc::Status refuse_target(const ai::pipestream::parse::v1::Target& target,
                           const std::string& surface);

// The wire message, the sources copied into the parse request, and the
// copy their base64 decodes to.
uint64_t chunk_charge(
    const google::protobuf::Message& request,
    const google::protobuf::RepeatedPtrField<ai::pipestream::parse::v1::Source>& sources);

// The trivial surfaces answer on the reaction thread through the context's own
// reactor, which allocates nothing.
grpc::ServerUnaryReactor* finish_inline(grpc::CallbackServerContext* context, grpc::Status status);

}  // namespace grparse
