#include "grparse/document_parser_service.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>

#include "grparse/document_repair.h"
#include "source_parse.h"
#include "storage/connectors.h"
#include "streaming/document_stream_reactor.h"
#include "streaming/source_stream_reactor.h"
#include "targets/target_step.h"

namespace pipestream = ai::pipestream;

namespace grparse {

using streaming::DocumentStreamReactor;
using streaming::SourceStreamReactor;
using streaming::kSourceStreamSurface;

DocumentStreamingService::DocumentStreamingService(PageScheduler& scheduler,
                                                   std::shared_ptr<CollectorEndpoints> endpoints,
                                                   std::optional<RepairOptions> repair,
                                                   std::shared_ptr<InflightBytes> inflight,
                                                   std::shared_ptr<const CollectorDocumentTransferObserver> transfer_observer,
                                                   StreamingLimits limits)
    : scheduler_(scheduler),
      endpoints_(std::move(endpoints)),
      repair_(std::move(repair)),
      inflight_(std::move(inflight)),
      transfer_observer_(std::move(transfer_observer)),
      max_active_streams_(std::max<size_t>(1, limits.max_active_streams)),
      executor_(limits.executor) {}

grpc::ServerWriteReactor<pipestream::parse::v1::StreamDocumentResponse>*
DocumentStreamingService::StreamDocument(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::StreamDocumentRequest* request) {
  // What can be refused without a worker is refused here, before any
  // envelope: the request as a whole, not one of its sources, is wrong.
  const auto& convert = request->request();
  if (convert.sources().empty()) {
    return new SourceStreamReactor(grpc::Status(
        grpc::StatusCode::INVALID_ARGUMENT, "StreamDocument needs at least one source"));
  }
  // The stream has no envelope to report a delivery in, so a target that
  // asks for one is turned down, typed, rather than accepted and skipped.
  if (targets::needs_delivery(convert.target())) {
    return new SourceStreamReactor(option_rejected(
        "target", pipestream::parse::v1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
        storage::target_kind(convert.target()),
        "StreamDocument does not deliver to a target; its documents return on the stream only"));
  }
  if (grpc::Status options = validate_options(convert.options(), kSourceStreamSurface);
      !options.ok()) {
    return new SourceStreamReactor(std::move(options));
  }
  return new SourceStreamReactor(context, request, scheduler_, endpoints_, repair_,
                                 SourceAdmission{inflight_, fetch_slots_}, executor_);
}

grpc::ServerBidiReactor<pipestream::parse::v1::DocumentChunk, pipestream::parse::v1::DocumentStreamEvent>*
DocumentStreamingService::StreamProcessDocument(grpc::CallbackServerContext* context) {
  return new DocumentStreamReactor(context, scheduler_, endpoints_, repair_, inflight_,
                                   transfer_observer_, folded_pages_, executor_, active_streams_,
                                   max_active_streams_, stream_lock_probe_);
}

}  // namespace grparse
