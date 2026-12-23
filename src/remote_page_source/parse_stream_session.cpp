#include "parse_stream_session.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <grpcpp/grpcpp.h>

namespace grparse::remote_pdf {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

// Upload frame size: the collector streams' (collectors/collector_support.h),
// small enough to interleave with the page requests that share the stream's
// write side.
constexpr size_t kStreamChunkBytes = 256U * 1024U;

// How long closing a session waits for the backend's ParseStreamDone after
// the half-close before cancelling the call.
constexpr auto kStreamCloseGrace = std::chrono::seconds(5);

}  // namespace

ParseStreamSession::ParseStreamSession(pdfv1::PdfBackendService::Stub* stub,
                                       std::shared_ptr<const std::string> bytes,
                                       const pdfv1::ParseStreamOpen& open,
                                       std::chrono::system_clock::time_point deadline)
    : bytes_(std::move(bytes)) {
  context_.set_deadline(deadline);
  pending_[0];  // the open's own answer
  stream_ = stub->ParseStream(&context_);
  reader_ = std::thread([this] { read_loop(); });
  upload_ = std::thread([this, open] { upload(open); });
}

bool ParseStreamSession::ended() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return ended_;
}

void ParseStreamSession::send(uint32_t id, const pdfv1::ParseStreamRequest& request) {
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (ended_) return;
    pending_[id];
  }
  write(request);
}

bool ParseStreamSession::await(uint32_t id, std::chrono::system_clock::time_point until,
                               StreamAnswer* out) {
  std::unique_lock<std::mutex> lock(mutex_);
  const bool settled = changed_.wait_until(lock, until, [&] {
    const auto it = pending_.find(id);
    return ended_ || (it != pending_.end() && it->second.done.has_value());
  });
  if (!settled) return false;
  auto it = pending_.find(id);
  if (it != pending_.end()) {
    *out = std::move(it->second);
    pending_.erase(it);
  }
  if (!out->done.has_value()) out->stream_status = status_;
  return true;
}

void ParseStreamSession::abandon(uint32_t id) {
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    pending_.erase(id);
  }
  pdfv1::ParseStreamRequest cancel;
  cancel.mutable_cancel()->set_request_id(id);
  write(cancel);
}

bool ParseStreamSession::write(const pdfv1::ParseStreamRequest& message) {
  const std::lock_guard<std::mutex> lock(write_mutex_);
  if (writes_closed_) return false;
  if (!stream_->Write(message)) writes_closed_ = true;
  return !writes_closed_;
}

void ParseStreamSession::upload(const pdfv1::ParseStreamOpen& open) {
  pdfv1::ParseStreamRequest message;
  *message.mutable_open() = open;
  if (!write(message)) return;
  const std::string& bytes = *bytes_;
  size_t offset = 0;
  do {
    const size_t length = std::min(kStreamChunkBytes, bytes.size() - offset);
    message.Clear();
    auto* chunk = message.mutable_chunk();
    chunk->set_offset(offset);
    chunk->set_data(bytes.data() + offset, length);
    offset += length;
    chunk->set_last(offset >= bytes.size());
    if (!write(message)) return;
  } while (offset < bytes.size());
  uploaded_.store(true);
}

void ParseStreamSession::read_loop() {
  pdfv1::ParseStreamResponse message;
  while (stream_->Read(&message)) {
    if (message.has_done()) continue;
    const std::lock_guard<std::mutex> lock(mutex_);
    auto it = pending_.find(message.request_id());
    if (it == pending_.end()) continue;
    if (message.has_request_done()) {
      it->second.done = message.request_done();
      changed_.notify_all();
    } else {
      it->second.messages.push_back(std::move(message));
    }
  }
  grpc::Status status;
  {
    // Finish must not race a Write: the write side closes first.
    const std::lock_guard<std::mutex> lock(write_mutex_);
    writes_closed_ = true;
    status = stream_->Finish();
  }
  const std::lock_guard<std::mutex> lock(mutex_);
  ended_ = true;
  status_ = status;
  changed_.notify_all();
}

void ParseStreamSession::close() {
  if (!uploaded_.load()) context_.TryCancel();
  if (upload_.joinable()) upload_.join();
  {
    const std::lock_guard<std::mutex> lock(write_mutex_);
    if (!writes_closed_) {
      stream_->WritesDone();
      writes_closed_ = true;
    }
  }
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!changed_.wait_for(lock, kStreamCloseGrace, [this] { return ended_; })) {
      context_.TryCancel();
    }
  }
  if (reader_.joinable()) reader_.join();
}

}  // namespace grparse::remote_pdf
