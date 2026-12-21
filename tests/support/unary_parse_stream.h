// ParseStream for test backends written against the unary Probe, Parse and
// Render calls. gRParse's PDF page sources speak only ParseStream, so a
// test backend derives from UnaryParseStreamBackend instead of
// PdfBackendService::Service, implements the unary calls as before, and
// calls serve_stream_on(*server) once its server is built. Each stream
// request is then answered by calling the same server's unary method in
// process, so the backend's call counters, hooks and injected failures
// apply unchanged:
//
// - the open (header_only, as gRParse sends it) is one Probe on the
//   uploaded bytes, and its capabilities become the open's header;
// - each ParsePages is one Parse, each RenderPages one Render, their
//   messages relayed under the request's id and closed by a RequestDone
//   whose outcome is the unary status's counterpart (a status with none,
//   UNAVAILABLE or INTERNAL, is REQUEST_OUTCOME_ENGINE_ERROR);
// - a Cancel for the request in flight cancels its unary call, and the
//   stream's own cancellation or deadline reaches the unary call too.
//
// Header only, and test-only: nothing under src/ or include/ may include it.
#ifndef GRPARSE_TESTS_SUPPORT_UNARY_PARSE_STREAM_H
#define GRPARSE_TESTS_SUPPORT_UNARY_PARSE_STREAM_H

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"

namespace grparse_test {

class UnaryParseStreamBackend : public ai::protomolt::parse::pdf::v1::PdfBackendService::Service {
 public:
  void serve_stream_through(std::shared_ptr<grpc::Channel> self) {
    const std::lock_guard<std::mutex> lock(self_mutex_);
    self_ = std::move(self);
  }

  // serve_stream_through() an in-process channel to `server`, which has
  // this backend registered, with no message size limit (a raster can
  // pass 4 MiB).
  void serve_stream_on(grpc::Server& server) {
    grpc::ChannelArguments args;
    args.SetMaxReceiveMessageSize(-1);
    args.SetMaxSendMessageSize(-1);
    serve_stream_through(server.InProcessChannel(args));
  }

  grpc::Status ParseStream(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<ai::protomolt::parse::pdf::v1::ParseStreamResponse,
                               ai::protomolt::parse::pdf::v1::ParseStreamRequest>* stream)
      override {
    namespace pdfv1 = ai::protomolt::parse::pdf::v1;
    std::shared_ptr<grpc::Channel> self;
    {
      const std::lock_guard<std::mutex> lock(self_mutex_);
      self = self_;
    }
    if (self == nullptr) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                          "test backend was not given serve_stream_through()");
    }
    auto stub = pdfv1::PdfBackendService::NewStub(self);

    pdfv1::ParseStreamRequest first;
    if (!stream->Read(&first) || !first.has_open()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "the first message must be the open");
    }
    const pdfv1::ParseStreamOpen open = first.open();

    // Every later message is read on its own thread, so a Cancel reaches
    // the unary call in flight while this thread waits on it.
    Inbox inbox;
    std::thread reader([&] {
      pdfv1::ParseStreamRequest message;
      while (stream->Read(&message)) {
        const std::lock_guard<std::mutex> lock(inbox.mutex);
        if (message.has_cancel() && message.cancel().has_request_id()) {
          inbox.cancelled.insert(message.cancel().request_id());
          if (inbox.active_id == message.cancel().request_id() && inbox.active != nullptr) {
            inbox.active->TryCancel();
          }
        } else {
          inbox.messages.push_back(message);
        }
        inbox.changed.notify_all();
      }
      const std::lock_guard<std::mutex> lock(inbox.mutex);
      inbox.closed = true;
      inbox.changed.notify_all();
    });
    // Ends the call early: the reader is blocked in Read, so the call is
    // cancelled to release it.
    const auto end_early = [&](grpc::Status status) {
      context->TryCancel();
      reader.join();
      return status;
    };

    const auto done = [&](uint32_t id, pdfv1::RequestOutcome outcome, const std::string& detail) {
      pdfv1::ParseStreamResponse out;
      out.set_request_id(id);
      out.mutable_request_done()->set_outcome(outcome);
      if (!detail.empty()) out.mutable_request_done()->set_detail(detail);
      stream->Write(out);
    };

    std::string bytes;
    bool complete = false;
    bool loaded = false;
    std::deque<pdfv1::ParseStreamRequest> waiting;
    pdfv1::PdfDocument document;

    for (;;) {
      pdfv1::ParseStreamRequest message;
      {
        std::unique_lock<std::mutex> lock(inbox.mutex);
        inbox.changed.wait(lock, [&] { return !inbox.messages.empty() || inbox.closed; });
        if (inbox.messages.empty()) break;
        message = std::move(inbox.messages.front());
        inbox.messages.pop_front();
      }
      if (message.has_cancel()) continue;  // a Cancel without an id: the half-close follows
      if (message.has_chunk()) {
        if (complete || message.chunk().offset() != bytes.size()) {
          return end_early(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "chunk out of order"));
        }
        bytes += message.chunk().data();
        if (!message.chunk().last()) continue;
        complete = true;
        document.set_data(bytes);
        if (open.has_sha256()) document.set_sha256(open.sha256());
        if (open.has_password()) document.set_password(open.password());
        if (open.has_doc_id()) document.set_doc_id(open.doc_id());

        pdfv1::ProbeRequest probe;
        *probe.mutable_document() = document;
        pdfv1::ProbeResponse probed;
        auto call = grpc::ClientContext::FromServerContext(*context);
        const grpc::Status status = stub->Probe(call.get(), probe, &probed);
        if (status.ok()) {
          pdfv1::ParseStreamResponse header;
          header.set_request_id(0);
          *header.mutable_parse()->mutable_header()->mutable_capabilities() =
              probed.capabilities();
          stream->Write(header);
          done(0, pdfv1::REQUEST_OUTCOME_OK, {});
          loaded = probed.capabilities().load_status() == pdfv1::LOAD_STATUS_OK;
        } else {
          // The open failed: every request waiting on it, and every later
          // one, is answered NOT_LOADED.
          done(0, outcome_of(status.error_code()), status.error_message());
        }
        for (const auto& request : waiting) serve(*stub, context, stream, inbox, request, loaded, document, done);
        waiting.clear();
        continue;
      }
      if (!message.has_parse() && !message.has_render()) continue;
      if (!complete) {
        waiting.push_back(std::move(message));
        continue;
      }
      serve(*stub, context, stream, inbox, message, loaded, document, done);
    }
    // The loop ends once the reader saw the half-close (or the call ended).
    reader.join();
    if (context->IsCancelled()) return grpc::Status::CANCELLED;
    pdfv1::ParseStreamResponse finished;
    finished.mutable_done()->set_bytes_received(bytes.size());
    stream->Write(finished);
    return grpc::Status::OK;
  }

 private:
  struct Inbox {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<ai::protomolt::parse::pdf::v1::ParseStreamRequest> messages;
    std::set<uint32_t> cancelled;
    bool closed = false;
    // The unary call in flight and the request it serves.
    grpc::ClientContext* active = nullptr;
    uint32_t active_id = 0;
  };

  static ai::protomolt::parse::pdf::v1::RequestOutcome outcome_of(grpc::StatusCode code) {
    namespace pdfv1 = ai::protomolt::parse::pdf::v1;
    switch (code) {
      case grpc::StatusCode::OK:
        return pdfv1::REQUEST_OUTCOME_OK;
      case grpc::StatusCode::CANCELLED:
        return pdfv1::REQUEST_OUTCOME_CANCELLED;
      case grpc::StatusCode::INVALID_ARGUMENT:
        return pdfv1::REQUEST_OUTCOME_INVALID_ARGUMENT;
      case grpc::StatusCode::RESOURCE_EXHAUSTED:
        return pdfv1::REQUEST_OUTCOME_RESOURCE_EXHAUSTED;
      case grpc::StatusCode::DEADLINE_EXCEEDED:
        return pdfv1::REQUEST_OUTCOME_DEADLINE_EXCEEDED;
      default:
        return pdfv1::REQUEST_OUTCOME_ENGINE_ERROR;
    }
  }

  // Serves one ParsePages or RenderPages through the unary call.
  template <typename Done>
  static void serve(
      ai::protomolt::parse::pdf::v1::PdfBackendService::Stub& stub, grpc::ServerContext* context,
      grpc::ServerReaderWriter<ai::protomolt::parse::pdf::v1::ParseStreamResponse,
                               ai::protomolt::parse::pdf::v1::ParseStreamRequest>* stream,
      Inbox& inbox, const ai::protomolt::parse::pdf::v1::ParseStreamRequest& request, bool loaded,
      const ai::protomolt::parse::pdf::v1::PdfDocument& document, const Done& done) {
    namespace pdfv1 = ai::protomolt::parse::pdf::v1;
    const uint32_t id =
        request.has_parse() ? request.parse().request_id() : request.render().request_id();
    auto call = grpc::ClientContext::FromServerContext(*context);
    {
      const std::lock_guard<std::mutex> lock(inbox.mutex);
      if (inbox.cancelled.contains(id)) {
        done(id, pdfv1::REQUEST_OUTCOME_CANCELLED, {});
        return;
      }
      inbox.active = call.get();
      inbox.active_id = id;
    }
    struct Clear {
      Inbox& inbox;
      ~Clear() {
        const std::lock_guard<std::mutex> lock(inbox.mutex);
        inbox.active = nullptr;
      }
    } clear{inbox};
    if (!loaded) {
      done(id, pdfv1::REQUEST_OUTCOME_NOT_LOADED, {});
      return;
    }
    grpc::Status status;
    if (request.has_parse()) {
      pdfv1::ParseRequest parse;
      *parse.mutable_document() = document;
      *parse.mutable_families() = request.parse().families();
      if (request.parse().has_pages()) *parse.mutable_pages() = request.parse().pages();
      auto reader = stub.Parse(call.get(), parse);
      pdfv1::ParseResponse message;
      while (reader->Read(&message)) {
        pdfv1::ParseStreamResponse out;
        out.set_request_id(id);
        *out.mutable_parse() = std::move(message);
        stream->Write(out);
      }
      status = reader->Finish();
    } else {
      pdfv1::RenderRequest render;
      *render.mutable_document() = document;
      if (request.render().has_pages()) *render.mutable_pages() = request.render().pages();
      render.set_dpi(request.render().dpi());
      render.set_pixel_format(request.render().pixel_format());
      auto reader = stub.Render(call.get(), render);
      pdfv1::RenderResponse message;
      while (reader->Read(&message)) {
        pdfv1::ParseStreamResponse out;
        out.set_request_id(id);
        *out.mutable_render() = std::move(message);
        stream->Write(out);
      }
      status = reader->Finish();
    }
    done(id, outcome_of(status.error_code()), status.ok() ? std::string() : status.error_message());
  }

  std::mutex self_mutex_;
  std::shared_ptr<grpc::Channel> self_;
};

}  // namespace grparse_test

#endif  // GRPARSE_TESTS_SUPPORT_UNARY_PARSE_STREAM_H
