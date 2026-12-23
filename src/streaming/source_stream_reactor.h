#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.pb.h"
#include "grparse/call_executor.h"
#include "grparse/document_repair.h"
#include "grparse/document_parser_service.h"
#include "../source_parse.h"

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

// The surface StreamDocument's rejections name.
inline constexpr const char* kSourceStreamSurface = "StreamDocument";

// StreamDocument's reactor. Each source of the request is converted in turn
// the way ConvertSource converts it: parse_source (the fetch behind the
// remote fetch slots and the in-flight budget, plan, collector legs, merge
// and repair), then fill_conversion_outputs (exports, chunks, structure
// findings, confidence, offset table), on an executor worker; the reaction
// threads only write. The feed is:
//
//   status QUEUED                      once the call is admitted
//   status STARTED                     when a worker picks it up
//   per source, in request order:
//     status PROCESSING                source_index set
//     status EXPORTING                 the source parsed; its outputs render
//     final_document, source_outputs,  the merged Document, what the unary
//       source_result                  response carries beside it, success
//   or error, source_result            a failed source; the next one runs
//   status COMPLETED                   at least one source converted
//   or status FAILED                   none did
//
// and the call then finishes OK. A source's final_document and
// source_outputs are queued together or not at all: outputs that fail to
// render, or either message past the write limit, fail the source. A
// request refused before any work (no source, a target to deliver to,
// invalid options, no room in the budget or the executor) finishes with
// that status and no envelope; a client that goes away ends the call
// CANCELLED.
//
// The worker waits for each source's envelopes to be written before it
// parses the next, so at most one source's Document and outputs are held
// beyond the one being parsed, and a remote source's fetched copy stays
// charged until they are on the wire.
class SourceStreamReactor final
    : public grpc::ServerWriteReactor<pipestream::parse::v1::StreamDocumentResponse> {
 public:
  using Envelope = pipestream::parse::v1::StreamDocumentResponse;
  using Phase = pipestream::parse::v1::StreamStatus::Phase;

  // A call refused before any work: finished at once with `status`.
  explicit SourceStreamReactor(grpc::Status status) { Finish(std::move(status)); }

  SourceStreamReactor(grpc::CallbackServerContext* context,
                      const pipestream::parse::v1::StreamDocumentRequest* request,
                      PageScheduler& scheduler, std::shared_ptr<CollectorEndpoints> endpoints,
                      std::optional<RepairOptions> repair, SourceAdmission admission,
                      CallExecutor& executor);

  void OnWriteDone(bool ok) override;
  void OnDone() override;

 private:
  void run();
  void abandon(std::exception_ptr failure);
  bool stopped();
  void wait_drained(std::unique_lock<std::mutex>& lock);
  void record_source_completion(const SourceParse& parsed, const grpc::Status& status,
                                std::chrono::steady_clock::time_point started);
  void queue_status_locked(Phase phase, std::optional<uint32_t> source_index);
  void queue_locked(std::unique_ptr<Envelope> envelope);
  void pump_locked();

  grpc::CallbackServerContext* context_ = nullptr;
  const pipestream::parse::v1::StreamDocumentRequest* request_ = nullptr;
  PageScheduler* scheduler_ = nullptr;
  std::shared_ptr<CollectorEndpoints> endpoints_;
  std::optional<RepairOptions> repair_;
  SourceAdmission admission_;
  uint64_t charge_ = 0;

  std::mutex mutex_;
  std::condition_variable drained_;
  // Written front first; the front is the write in flight, if any.
  std::deque<std::unique_ptr<Envelope>> envelopes_;
  bool write_in_flight_ = false;
  // A write failed: the client is gone and nothing more is queued.
  bool broken_ = false;
  uint64_t sequence_ = 0;
  uint32_t processed_ = 0;
  uint32_t succeeded_ = 0;
  uint32_t partially_succeeded_ = 0;
  uint32_t failed_ = 0;
  // The worker's own: a source is being converted and its completion has
  // not been counted yet.
  bool source_open_ = false;
};

}  // namespace grparse::streaming
