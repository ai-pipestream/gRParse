#pragma once

// What every collector client in this directory shares: the upload and
// drain halves of a bidirectional collector stream, the status mapping, and
// the deadline ceilings. One file per collector holds the wire specifics;
// nothing here knows which collector it is serving.
//
// Internal to src/collectors: the public surface stays
// include/grparse/document_collectors.h.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "grparse/collector_coordinator.h"

namespace grparse {

// Upload chunk size: small enough to interleave with response reads (see
// ConcurrentUpload), large enough to keep the frame count low.
inline constexpr size_t kChunkBytes = 256U * 1024U;

// A hung collector must not pin the parse forever. ASR gets a longer leash:
// transcription runs at a fraction of media real time, not of byte count.
// These are ceilings, not the deadline: capped_collector_deadline pulls each
// leg in to the inbound call's own deadline whenever the caller passed one.
inline constexpr std::chrono::minutes kDeadline{5};
inline constexpr std::chrono::minutes kAsrDeadline{30};

// Names the limit behind a DEADLINE_EXCEEDED, for an error a person reads:
// `own_limit` ("the collector's 300 s limit") when the leg's cap was the
// sooner of the two, "the request's deadline" when the request's was, and
// "the service's own limit" when neither has passed yet, since then the peer
// gave up by itself. Call it when the leg ends.
std::string time_limit_name(CollectorDeadline inbound_deadline, CollectorDeadline leg_deadline,
                            const std::string& own_limit);
std::string time_limit_name(CollectorDeadline inbound_deadline, CollectorDeadline leg_deadline,
                            std::chrono::seconds cap);

// The collector's own status classes survive where they are meaningful to
// the caller; transport-level failures collapse to UNAVAILABLE.
grpc::StatusCode map_code(grpc::StatusCode code);

// The shared tail of every client: turn stream results into an outcome.
// `document_seen` distinguishes "collector too old to know emit_document"
// from a healthy stream; both trailer and document are hard requirements.
CollectorOutcome finish_outcome(const char* name, const grpc::Status& status,
                                bool trailer_seen, bool document_seen,
                                CollectorOutcome outcome);

// How often a polled CancelWatch asks whether the inbound call is still
// there.
inline constexpr std::chrono::milliseconds kCancelPoll{100};

// Cancels `context` once the inbound call is gone, so a collector leg ends
// with the inbound call that asked for it instead of running out its own
// cap. A pushed `cancelled` (one with a CancelRegistry behind it) registers
// the context for the length of the watch and costs no thread: the inbound
// call's own cancel reaches TryCancel directly. A polled one is asked on a
// helper thread every kCancelPoll; an empty hook watches nothing. Declare it
// right after the context it cancels, so it stops before the context goes
// away.
class CancelWatch {
 public:
  CancelWatch(grpc::ClientContext& context, CollectorCancelled cancelled);
  ~CancelWatch();
  CancelWatch(const CancelWatch&) = delete;
  CancelWatch& operator=(const CancelWatch&) = delete;

 private:
  std::shared_ptr<CancelRegistry> registry_;
  CancelRegistry::Token token_ = 0;
  std::mutex mutex_;
  std::condition_variable stop_;
  bool stopping_ = false;
  std::thread thread_;
};

// Writes the options request already staged in `request`, then the payload
// in kChunkBytes frames, then half-closes. `fill_chunk(frame, offset,
// length, last)` stages one payload frame in place; `always_send_chunk`
// forces one frame even for an empty payload, for wires whose final frame
// carries a completion marker. A failed Write ends the upload early; the
// reason surfaces through the stream's Finish status.
template <typename Stream, typename Request, typename FillChunk>
void upload_stream(Stream& stream, Request& request, const std::string& bytes,
                   bool always_send_chunk, FillChunk fill_chunk) {
  if (!stream.Write(request)) return;
  size_t offset = 0;
  bool chunk_sent = false;
  while (offset < bytes.size() || (always_send_chunk && !chunk_sent)) {
    const size_t length = std::min(kChunkBytes, bytes.size() - offset);
    request.Clear();
    fill_chunk(request, offset, length, offset + length >= bytes.size());
    offset += length;
    chunk_sent = true;
    if (!stream.Write(request)) return;
  }
  stream.WritesDone();
}

// Runs upload_stream on its own thread while the caller drains the response
// stream. Collectors that answer while they still read (fastwarc, xml,
// lol-html) stop reading once their bounded response channel and this
// client's receive window are full; an upload that sent the whole payload
// before reading anything would deadlock against them until the deadline.
// Call join() once the reads are drained and before Finish, which must not
// race a Write. A leg that leaves early (an exception) cancels the call in
// the destructor so the writer cannot stay blocked.
class ConcurrentUpload {
 public:
  template <typename Stream, typename Request, typename FillChunk>
  ConcurrentUpload(grpc::ClientContext& context, Stream& stream, Request& request,
                   const std::string& bytes, bool always_send_chunk, FillChunk fill_chunk)
      : context_(context),
        thread_([&stream, &request, &bytes, always_send_chunk,
                 fill_chunk = std::move(fill_chunk)]() mutable {
          upload_stream(stream, request, bytes, always_send_chunk, fill_chunk);
        }) {}
  // For a wire whose upload is not one byte payload (page rasters rendered
  // one at a time): `upload()` runs on the thread, writes its own frames and
  // half-closes, under the same join and cancel rules.
  template <typename Upload>
  ConcurrentUpload(grpc::ClientContext& context, Upload upload)
      : context_(context), thread_(std::move(upload)) {}
  ~ConcurrentUpload() {
    if (!thread_.joinable()) return;
    context_.TryCancel();
    thread_.join();
  }
  ConcurrentUpload(const ConcurrentUpload&) = delete;
  ConcurrentUpload& operator=(const ConcurrentUpload&) = delete;

  void join() {
    if (thread_.joinable()) thread_.join();
  }

 private:
  grpc::ClientContext& context_;
  std::thread thread_;
};

// Drains the response stream into an outcome, joining `upload` before
// Finish. The document event is the
// payload; the collector's typed events are dropped, because the fold
// already happened where the events were made. `on_status(event, warnings)`
// returns true when the event is the terminal status, appending any
// warnings that status carries.
template <typename Response, typename Stream, typename OnStatus>
CollectorOutcome drain_stream(const char* name, Stream& stream, ConcurrentUpload& upload,
                              OnStatus on_status) {
  CollectorOutcome outcome;
  bool trailer_seen = false;
  bool document_seen = false;
  Response event;
  while (stream.Read(&event)) {
    if (event.has_document()) {
      outcome.document = std::move(*event.mutable_document());
      document_seen = true;
    } else if (on_status(event, outcome.warnings)) {
      trailer_seen = true;
    }
    event.Clear();
  }
  upload.join();
  return finish_outcome(name, stream.Finish(), trailer_seen, document_seen,
                        std::move(outcome));
}

}  // namespace grparse
