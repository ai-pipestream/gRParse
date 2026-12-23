#include "stream_support.h"

#include <string>

#include "grparse/collector_coordinator.h"

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

bool is_stream_rejection_code(grpc::StatusCode code) {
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

void report_collector_failure(pipestream::parse::v1::Collector collector, grpc::StatusCode code,
                              const std::string& error,
                              pipestream::parse::v1::CollectorFailure* failure) {
  failure->set_collector(collector);
  failure->set_error(error);
  failure->set_category(failure_category_for(code));
}

}  // namespace grparse::streaming
