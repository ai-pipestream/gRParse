#pragma once

// What the two stream surfaces share: StreamProcessDocument
// (document_stream_reactor.h) and StreamDocument (source_stream_reactor.h).

#include <string>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.pb.h"

namespace grparse::streaming {

// True for the status codes that refuse a request, as against a parse that
// ran and failed; what the completion metric counts as rejected.
bool is_stream_rejection_code(grpc::StatusCode code);

// One collector that could not contribute, as both stream surfaces report
// it: on the complete event of StreamProcessDocument and on the
// source_result of StreamDocument. The category is the one
// failure_category_for gives the leg's status class, which is what the
// unary surface puts on that collector's ErrorItem, so no surface can
// classify the same failure differently.
void report_collector_failure(ai::pipestream::parse::v1::Collector collector,
                              grpc::StatusCode code, const std::string& error,
                              ai::pipestream::parse::v1::CollectorFailure* failure);

}  // namespace grparse::streaming
