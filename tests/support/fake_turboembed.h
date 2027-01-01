// An in-process turboembed AnalysisService for the embedding backend's tests:
// a capability listing a test can rewrite, and an AnalyzeStream that answers
// each document the way the test scripted it.  Header only, and test-only:
// nothing under src/ or include/ may include it.
#ifndef GRPARSE_TESTS_SUPPORT_FAKE_TURBOEMBED_H
#define GRPARSE_TESTS_SUPPORT_FAKE_TURBOEMBED_H

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "turbo_analysis.grpc.pb.h"

namespace grparse_test {

namespace turbo = ::turbo::result::v1;

// What the fake does with one document, keyed by the document's text.
enum class TurboAnswer {
  kVector,        // a unit vector whose first slots encode the text's number
  kOverCapacity,  // AnalyzeFailure TURBO_E_CAPACITY
  kFailure,       // AnalyzeFailure TURBO_E_INVALID_UTF8, with a message that names the input
  kWrongId,
  kWrongWidth,
  kShortData,
  kQuantized,
  kTruncated,
  kWrongVersion,
  kNoOutcome,
  kBreakStream,  // the call ends UNAVAILABLE before this document is answered
  kHang,         // nothing more is answered until the client cancels
};

inline constexpr std::uint32_t kTurboWidth = 384;

// The listing a healthy server on an Intel GPU gives for the MiniLM bundle.
inline turbo::CapabilitiesResponse minilm_listing() {
  turbo::CapabilitiesResponse listing;
  auto* bundle = listing.add_bundles();
  bundle->set_name("all-minilm-l6-v2");
  bundle->mutable_model()->set_id("sentence-transformers/all-MiniLM-L6-v2");
  bundle->mutable_model()->set_revision("1");
  bundle->mutable_model()->set_sha256("0f17adc4");
  bundle->set_task("TASK_EMBED");
  bundle->add_widths(kTurboWidth);
  bundle->set_context_limit(256);
  bundle->set_truncate_limit(256);
  bundle->set_batch_limit(4);
  bundle->mutable_execution()->set_backend(turbo::DEVICE_BACKEND_LEVELZERO);
  bundle->mutable_execution()->set_kind(turbo::DEVICE_KIND_GPU);
  bundle->mutable_execution()->set_device_name("Intel(R) Graphics [0xe223]");
  return listing;
}

// The vector the fake answers "<number>" with: unit length, and the number
// readable back out of it so a test can tell the answers kept their order.
inline std::vector<float> turbo_vector(std::size_t number) {
  std::vector<float> values(kTurboWidth, 0.0F);
  values[number % kTurboWidth] = 1.0F;
  return values;
}

class FakeTurboEmbed final : public turbo::AnalysisService::Service {
 public:
  // The listing every later Capabilities call answers with.
  void set_listing(turbo::CapabilitiesResponse listing) {
    const std::lock_guard<std::mutex> lock(mutex_);
    listing_ = std::move(listing);
  }
  // Edits the listing's one bundle in place.
  template <typename Edit>
  void edit_bundle(Edit edit) {
    const std::lock_guard<std::mutex> lock(mutex_);
    edit(listing_.mutable_bundles(0));
  }
  void answer(const std::string& text, TurboAnswer how) {
    const std::lock_guard<std::mutex> lock(mutex_);
    answers_[text] = how;
  }
  // Documents the fake reads before it answers any of them (at least 1): a
  // client that waits for an answer before it has sent this many deadlocks.
  void hold_back(std::size_t documents) {
    const std::lock_guard<std::mutex> lock(mutex_);
    hold_ = std::max<std::size_t>(1, documents);
  }

  int streams() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return streams_;
  }
  int listings() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return listing_calls_;
  }
  std::vector<turbo::AnalyzeDocument> documents() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return documents_;
  }
  std::vector<turbo::AnalyzeStreamHeader> headers() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return headers_;
  }

  grpc::Status Capabilities(grpc::ServerContext*, const turbo::CapabilitiesRequest*,
                            turbo::CapabilitiesResponse* response) override {
    const std::lock_guard<std::mutex> lock(mutex_);
    ++listing_calls_;
    *response = listing_;
    return grpc::Status::OK;
  }

  // What AnalyzeDocumentProgressive does; unset, the call is UNIMPLEMENTED,
  // as on a server from before the pipeline call. Set before the server
  // takes calls (fake_turbo_chunks.h has one that chunks).
  using Pipeline = std::function<grpc::Status(grpc::ServerContext*,
                                              const turbo::AnalyzePipelineRequest&,
                                              grpc::ServerWriter<turbo::AnalyzeProgressiveEvent>*)>;
  void set_pipeline(Pipeline pipeline) { pipeline_ = std::move(pipeline); }

  grpc::Status AnalyzeDocumentProgressive(
      grpc::ServerContext* context, const turbo::AnalyzePipelineRequest* request,
      grpc::ServerWriter<turbo::AnalyzeProgressiveEvent>* events) override {
    if (!pipeline_) return {grpc::StatusCode::UNIMPLEMENTED, "no pipeline here"};
    return pipeline_(context, *request, events);
  }

  grpc::Status AnalyzeStream(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<turbo::AnalyzeStreamResponse, turbo::AnalyzeStreamRequest>* stream)
      override {
    turbo::AnalyzeStreamRequest request;
    if (!stream->Read(&request) || !request.has_header()) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "the first message must be the header"};
    }
    std::size_t hold = 1;
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      ++streams_;
      headers_.push_back(request.header());
      hold = hold_;
    }
    std::vector<turbo::AnalyzeDocument> held;
    bool open = true;
    while (open) {
      open = stream->Read(&request);
      if (open) {
        if (!request.has_document()) {
          return {grpc::StatusCode::INVALID_ARGUMENT, "a document was due"};
        }
        held.push_back(request.document());
        const std::lock_guard<std::mutex> lock(mutex_);
        documents_.push_back(request.document());
      }
      if (open && held.size() < hold) continue;
      for (const auto& document : held) {
        const grpc::Status status = answer_one(context, stream, document);
        if (!status.ok()) return status;
      }
      held.clear();
    }
    return grpc::Status::OK;
  }

 private:
  grpc::Status answer_one(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<turbo::AnalyzeStreamResponse, turbo::AnalyzeStreamRequest>* stream,
      const turbo::AnalyzeDocument& document) {
    TurboAnswer how = TurboAnswer::kVector;
    std::string version;
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      if (const auto found = answers_.find(document.text()); found != answers_.end()) {
        how = found->second;
      }
      version = listing_.bundles(0).model().revision();
    }
    if (how == TurboAnswer::kBreakStream) {
      return {grpc::StatusCode::UNAVAILABLE, "device lost while reading /bundles/minilm"};
    }
    if (how == TurboAnswer::kHang) {
      while (!context->IsCancelled()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
      return grpc::Status::CANCELLED;
    }
    turbo::AnalyzeStreamResponse response;
    response.set_id(how == TurboAnswer::kWrongId ? "someone-else" : document.id());
    if (how == TurboAnswer::kOverCapacity || how == TurboAnswer::kFailure) {
      auto* failure = response.mutable_failure();
      failure->set_turbo_code(how == TurboAnswer::kOverCapacity ? 771 : 258);
      failure->set_message(how == TurboAnswer::kOverCapacity
                               ? "TURBO_E_CAPACITY: texts[0]: 402 tokens is over max_tokens 256"
                               : "TURBO_E_INVALID_UTF8: texts[0]: \"quarterly figures\"");
    } else if (how != TurboAnswer::kNoOutcome) {
      const std::vector<float> values = turbo_vector(std::stoul(document.text()));
      auto* vectors = response.mutable_vectors();
      vectors->set_model(document.model());
      vectors->set_version(how == TurboAnswer::kWrongVersion ? "2" : version);
      vectors->set_dim(how == TurboAnswer::kWrongWidth ? 768 : kTurboWidth);
      vectors->set_quantization(how == TurboAnswer::kQuantized ? 1 : 0);
      const std::size_t bytes =
          (how == TurboAnswer::kShortData ? values.size() - 1 : values.size()) * sizeof(float);
      vectors->mutable_data()->assign(reinterpret_cast<const char*>(values.data()), bytes);
      vectors->mutable_tokens()->set_kept(3);
      vectors->mutable_tokens()->set_seen(3);
      vectors->mutable_tokens()->set_truncated(how == TurboAnswer::kTruncated);
    }
    stream->Write(response);
    return grpc::Status::OK;
  }

  mutable std::mutex mutex_;
  turbo::CapabilitiesResponse listing_ = minilm_listing();
  Pipeline pipeline_;
  std::map<std::string, TurboAnswer> answers_;
  std::size_t hold_ = 1;
  int streams_ = 0;
  int listing_calls_ = 0;
  std::vector<turbo::AnalyzeDocument> documents_;
  std::vector<turbo::AnalyzeStreamHeader> headers_;
};

// The fake on a loopback port, for as long as the fixture lives.
class TurboEmbedServer {
 public:
  explicit TurboEmbedServer(FakeTurboEmbed* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) {
      throw std::runtime_error("fake turboembed failed to start");
    }
  }
  ~TurboEmbedServer() { stop(); }
  void stop() {
    if (server_ == nullptr) return;
    server_->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
    server_.reset();
  }
  std::string target() const { return "127.0.0.1:" + std::to_string(port_); }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

}  // namespace grparse_test

#endif  // GRPARSE_TESTS_SUPPORT_FAKE_TURBOEMBED_H
