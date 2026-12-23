#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"

namespace grparse::remote_pdf {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

// The answer to one ParseStream request.
struct StreamAnswer {
  std::vector<pdfv1::ParseStreamResponse> messages;
  // How the request ended; unset when the stream ended first.
  std::optional<pdfv1::RequestDone> done;
  // The stream's status when it ended before the request did.
  grpc::Status stream_status;
};

// One open ParseStream: the document uploads on its own thread while a
// reader thread files every response under its request_id, so page requests
// from any thread share the stream and the bytes go up once. This is the
// ConcurrentUpload pattern of the collector clients, except that the upload
// does not half-close: the stream stays open for the page requests that
// follow, and Close() half-closes it.
class ParseStreamSession {
 public:
  ParseStreamSession(pdfv1::PdfBackendService::Stub* stub, std::shared_ptr<const std::string> bytes,
                     const pdfv1::ParseStreamOpen& open,
                     std::chrono::system_clock::time_point deadline);
  ParseStreamSession(const ParseStreamSession&) = delete;
  ParseStreamSession& operator=(const ParseStreamSession&) = delete;
  ~ParseStreamSession() { close(); }

  grpc::ClientContext* context() { return &context_; }

  uint32_t next_id() { return next_id_.fetch_add(1); }

  bool ended() const;

  // Registers id's answer slot and sends the request. A request sent after
  // the stream ended is answered by Await with the stream's status.
  void send(uint32_t id, const pdfv1::ParseStreamRequest& request);

  // Waits for request id to end, or for the stream to. False when `until`
  // passed first; the caller then abandons the request.
  bool await(uint32_t id, std::chrono::system_clock::time_point until, StreamAnswer* out);

  // Stops a request its caller gave up on; its late messages are dropped.
  void abandon(uint32_t id);

 private:
  bool write(const pdfv1::ParseStreamRequest& message);
  void upload(const pdfv1::ParseStreamOpen& open);
  void read_loop();
  // Half-closes once the upload is through and lets the backend end the
  // stream; an upload still running, or a backend that does not end the
  // stream in time, is cancelled.
  void close();

  std::shared_ptr<const std::string> bytes_;
  grpc::ClientContext context_;
  std::unique_ptr<grpc::ClientReaderWriter<pdfv1::ParseStreamRequest, pdfv1::ParseStreamResponse>>
      stream_;
  std::mutex write_mutex_;
  bool writes_closed_ = false;
  std::atomic<bool> uploaded_{false};
  std::atomic<uint32_t> next_id_{1};
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::map<uint32_t, StreamAnswer> pending_;
  bool ended_ = false;
  grpc::Status status_;
  std::thread reader_;
  std::thread upload_;
};

}  // namespace grparse::remote_pdf
