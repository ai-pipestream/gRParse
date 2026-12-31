#include "turboembed_backend.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <simdutf.h>

#include "../collectors/collector_support.h"
#include "failure.h"
#include "grparse/document_parser_service.h"
#include "grparse_session_ep.h"
#include "turbo_analysis.grpc.pb.h"
#include "turboembed_config.h"

namespace grparse::embedding::detail {
namespace {
namespace turbo = ::turbo::result::v1;

constexpr std::string_view kBackend = "turboembed";

// turbo.h's option and status values, which AnalyzeOptions and
// AnalyzeFailure carry as plain integers.
constexpr std::uint32_t kTruncateNone = 1;  // TURBO_TRUNCATE_NONE
constexpr std::uint32_t kPoolingMean = 1;   // TURBO_POOLING_MEAN
constexpr std::uint32_t kNormalizeL2 = 2;   // TURBO_NORMALIZE_L2
constexpr std::int32_t kCapacity = 771;     // TURBO_E_CAPACITY

// How long a batch waits for the capability listing it checks before its
// stream; the server answers it from memory.
constexpr std::chrono::seconds kListingTimeout{10};

// The bundle as the server's capability listing describes it.
struct ServedBundle {
  EmbeddingModelIdentity identity;
  std::string version;      // the bundle revision every answer echoes
  std::string device;       // "<backend>:<ordinal>", the way turboembed names a device
  std::string device_name;  // the device as its runtime reports it
  std::size_t window = 0;   // documents in flight on one stream
  std::size_t window_bytes = 0;  // text bytes in flight on one stream; 0 is no limit

  // The same model, bytes and device; the stream limits may differ.
  bool same_model(const ServedBundle& other) const {
    return identity.model_id == other.identity.model_id &&
           identity.revision == other.identity.revision &&
           identity.dimensions == other.identity.dimensions &&
           identity.max_input_tokens == other.identity.max_input_tokens &&
           version == other.version && device == other.device && device_name == other.device_name;
  }
};

std::string_view backend_name(turbo::DeviceBackend backend) {
  switch (backend) {
    case turbo::DEVICE_BACKEND_CPU: return "cpu";
    case turbo::DEVICE_BACKEND_CUDA: return "cuda";
    case turbo::DEVICE_BACKEND_LEVELZERO: return "levelzero";
    case turbo::DEVICE_BACKEND_METAL: return "metal";
    case turbo::DEVICE_BACKEND_HAILO: return "hailo";
    case turbo::DEVICE_BACKEND_NPU: return "npu";
    default: return "unknown";
  }
}

// The option value ("gpu", "npu", "cpu") a reported device kind satisfies;
// empty for a kind the listing left unspecified.
std::string_view kind_name(turbo::DeviceKind kind) {
  switch (kind) {
    case turbo::DEVICE_KIND_GPU:
    case turbo::DEVICE_KIND_IGPU: return "gpu";
    case turbo::DEVICE_KIND_NPU: return "npu";
    case turbo::DEVICE_KIND_CPU: return "cpu";
    default: return {};
  }
}

std::string served_names(const turbo::CapabilitiesResponse& listing) {
  std::string names;
  for (const auto& bundle : listing.bundles()) {
    if (!names.empty()) names += ", ";
    names += bundle.name();
  }
  return names.empty() ? "none" : names;
}

// Reads `options.model` out of `listing`. Returns why it cannot be used, or
// an empty string with `served` filled.
std::string read_bundle(const turbo::CapabilitiesResponse& listing,
                        const TurboEmbedOptions& options, ServedBundle* served) {
  const auto found = std::ranges::find(listing.bundles(), options.model,
                                       &turbo::BundleCapabilities::name);
  if (found == listing.bundles().end()) {
    return std::format("it does not serve a bundle named {} (it serves: {})", options.model,
                       served_names(listing));
  }
  if (found->task() != "TASK_EMBED") {
    return std::format("bundle {} serves {}, not TASK_EMBED", options.model, found->task());
  }
  const auto& execution = found->execution();
  const std::string_view kind = kind_name(execution.kind());
  if (kind != options.device_kind) {
    const std::string runs_on =
        kind.empty() ? "a device of unreported kind" : std::format("a {} device", kind);
    return std::format("bundle {} runs on {} ({}: {}), and GRPARSE_TURBOEMBED_DEVICE requires {}",
                       options.model, runs_on, backend_name(execution.backend()),
                       execution.device_name(), options.device_kind);
  }
  if (found->widths().empty() || found->context_limit() == 0) {
    return std::format("bundle {} reports no vector width or no token limit", options.model);
  }
  const auto& model = found->model();
  const std::size_t token_limit = found->truncate_limit() == 0
      ? found->context_limit()
      : std::min(found->context_limit(), found->truncate_limit());
  served->identity = {model.id(), model.sha256().empty() ? model.revision() : model.sha256(),
                      std::string(kBackend), "attention-mask-mean", found->widths(0),
                      token_limit, true};
  served->version = model.revision();
  served->device = std::format("{}:{}", backend_name(execution.backend()), execution.ordinal());
  served->device_name = execution.device_name();
  const auto& stream = listing.server().stream();
  const std::uint64_t inflight = stream.max_inflight_items_per_stream();
  const std::uint64_t queued = stream.max_queued_items_per_stream();
  const std::uint64_t batch = std::max<std::uint32_t>(1, found->batch_limit());
  // One model batch at a time unless the server says it takes more.
  served->window = static_cast<std::size_t>(std::max<std::uint64_t>(
      1, std::min(inflight == 0 ? batch : inflight, queued == 0 ? batch : queued)));
  served->window_bytes = static_cast<std::size_t>(stream.max_queued_bytes_per_stream());
  return {};
}

grpc::Status cancelled_status() { return {grpc::StatusCode::CANCELLED, "embedding cancelled"}; }

// A transport failure as the caller sees it: the server could not be
// reached or the stream broke. Logged and counted like every other failure
// (failure.h), answered UNAVAILABLE so a caller can tell it from a bad batch.
grpc::Status unavailable(std::string_view target, const grpc::Status& status,
                         std::string_view during) {
  static_cast<void>(report_failure(
      kBackend, EmbeddingFailureStage::kInference,
      std::format("{} at {}: {} (status {})", during, target,
                  status.error_message().empty() ? std::string("no message")
                                                 : status.error_message(),
                  static_cast<int>(status.error_code())),
      ""));
  return {grpc::StatusCode::UNAVAILABLE, "turboembed server unavailable"};
}

// One answer's vector, checked against the bundle before it is believed.
// `detail` says what was wrong when the return is false.
bool take_vector(const turbo::AnalyzeVectors& answer, const ServedBundle& bundle,
                 std::vector<float>* vector, std::string* detail) {
  const std::size_t width = bundle.identity.dimensions;
  if (answer.version() != bundle.version) {
    *detail = std::format("the answer names bundle revision {} where the listing named {}",
                          answer.version(), bundle.version);
  } else if (answer.dim() != width || answer.data().size() != width * sizeof(float) ||
             answer.quantization() != 0) {
    *detail = std::format("the answer carries {} bytes of width {} (quantization {}) where "
                          "the model has {} f32 values",
                          answer.data().size(), answer.dim(), answer.quantization(), width);
  } else if (answer.tokens().truncated()) {
    *detail = std::format("the server truncated a text to {} tokens with truncation off",
                          answer.tokens().kept());
  } else {
    vector->resize(width);
    // The wire row is little-endian f32, which is this build's float layout
    // on every target gRParse ships for.
    std::memcpy(vector->data(), answer.data().data(), width * sizeof(float));
    return true;
  }
  return false;
}

class TurboEmbedEngine final : public EmbeddingEngine {
 public:
  TurboEmbedEngine(const EmbeddingConfig& config, std::shared_ptr<grpc::Channel> channel)
      : options_(config.turboembed),
        batch_bytes_(config.max_batch_bytes),
        channel_(std::move(channel)) {
    if (options_.target.empty() && !channel_) {
      throw std::invalid_argument(
          "the turboembed embedding backend needs GRPARSE_TURBOEMBED_TARGET");
    }
    if (batch_bytes_ == 0 || config.max_batch_size == 0) {
      throw std::invalid_argument("positive embedding batch limits are required");
    }
    if (!channel_) {
      channel_ = grpc::CreateCustomChannel(options_.target, grpc::InsecureChannelCredentials(),
                                           turboembed_channel_arguments());
    }
    stub_ = turbo::AnalysisService::NewStub(channel_);
    std::string problem;
    const grpc::Status listed = list_bundle(options_.connect_timeout, true, &bundle_, &problem);
    if (!listed.ok()) {
      throw std::invalid_argument(std::format(
          "turboembed server at {} did not answer its capability listing within {} ms: {} ({})",
          options_.target, options_.connect_timeout.count(), listed.error_message(),
          static_cast<int>(listed.error_code())));
    }
    if (!problem.empty()) {
      throw std::invalid_argument(std::format(
          "turboembed server at {} cannot serve embeddings: {}", options_.target, problem));
    }
    batch_size_ = config.max_batch_size;
    record_embedding_placement(OrtEp::kTurboEmbed, bundle_.device, {bundle_.device_name, {}});
    std::println("gRParse turboembed: {} serves {} ({}, revision {}) on {} ({}), at most {} "
                 "documents unanswered per stream",
                 options_.target, options_.model, bundle_.identity.model_id,
                 bundle_.identity.revision, bundle_.device, bundle_.device_name, bundle_.window);
  }

  EmbeddingModelIdentity identity() const override { return bundle_.identity; }
  std::size_t max_batch_size() const override { return batch_size_; }

  grpc::Status embed(const std::vector<std::string>& texts, const EmbeddingCancelled& cancelled,
                     EmbeddingBatchResult* result) override {
    if (!result) return {grpc::StatusCode::INVALID_ARGUMENT, "embedding result is required"};
    const auto is_cancelled = [&] { return cancelled && cancelled(); };
    if (is_cancelled()) return cancelled_status();
    if (texts.size() > batch_size_) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "embedding batch exceeds configured size"};
    }
    std::size_t bytes = 0;
    for (const auto& text : texts) {
      if (!simdutf::validate_utf8(text.data(), text.size())) {
        return {grpc::StatusCode::INVALID_ARGUMENT, "embedding text must be valid UTF-8"};
      }
      if (text.size() > batch_bytes_ - bytes) {
        return {grpc::StatusCode::RESOURCE_EXHAUSTED, "embedding batch exceeds byte limit"};
      }
      bytes += text.size();
    }
    EmbeddingBatchResult pending{bundle_.identity, {}};
    if (!texts.empty()) {
      ServedBundle now;
      if (const grpc::Status same = same_bundle(&now); !same.ok()) return same;
      if (is_cancelled()) return cancelled_status();
      const grpc::Status streamed = run_stream(texts, now, cancelled, &pending.vectors);
      if (is_cancelled()) return cancelled_status();
      if (!streamed.ok()) return streamed;
    }
    *result = std::move(pending);
    return grpc::Status::OK;
  }

 private:
  // The capability listing's view of the bundle. `problem` is why the
  // listing rules the bundle out; the status is the call's own.
  grpc::Status list_bundle(std::chrono::milliseconds timeout, bool wait_for_ready,
                           ServedBundle* served, std::string* problem) const {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + timeout);
    context.set_wait_for_ready(wait_for_ready);
    turbo::CapabilitiesResponse listing;
    const grpc::Status status = stub_->Capabilities(&context, {}, &listing);
    if (status.ok()) *problem = read_bundle(listing, options_, served);
    return status;
  }

  // The bundle is still the one the identity was read from: same model,
  // same bytes, same device. A server restarted with another bundle, or on
  // the CPU after its GPU went away, fails here instead of answering under
  // the identity and placement gRParse reported. `now` is the listing as it
  // stands, for the stream limits this batch keeps to.
  grpc::Status same_bundle(ServedBundle* now) const {
    std::string problem;
    const grpc::Status listed = list_bundle(kListingTimeout, false, now, &problem);
    if (!listed.ok()) return unavailable(options_.target, listed, "capability listing");
    if (problem.empty() && !now->same_model(bundle_)) {
      problem = std::format("bundle {} changed since startup: now {} revision {} on {} ({})",
                            options_.model, now->identity.model_id, now->identity.revision,
                            now->device, now->device_name);
    }
    if (problem.empty()) return grpc::Status::OK;
    return report_failure(
        kBackend, EmbeddingFailureStage::kInference,
        std::format("turboembed server at {}: {}", options_.target, problem),
        "turboembed server no longer serves the embedding model gRParse started with");
  }

  // What one document's answer means for the batch. OK with `vector` filled,
  // or the status the batch ends with: a failure the server reports is its
  // inference failing, an answer that does not fit the bundle is bad output.
  grpc::Status read_answer(const turbo::AnalyzeStreamResponse& answer, std::size_t index,
                           std::vector<float>* vector) const {
    if (answer.id() == std::to_string(index) && answer.has_failure()) {
      if (answer.failure().turbo_code() == kCapacity) {
        return {grpc::StatusCode::INVALID_ARGUMENT,
                std::format("embedding text exceeds {} tokens; use smaller chunks",
                            bundle_.identity.max_input_tokens)};
      }
      return report_failure(kBackend, EmbeddingFailureStage::kInference,
                            std::format("document {} failed with turbo code {}: {}", index,
                                        answer.failure().turbo_code(), answer.failure().message()),
                            "turboembed embedding inference failed");
    }
    std::string detail;
    if (answer.id() != std::to_string(index)) {
      detail = std::format("answer \"{}\" arrived where document {} was due", answer.id(), index);
    } else if (!answer.has_vectors()) {
      detail = std::format("document {} was answered with no vectors", index);
    } else if (take_vector(answer.vectors(), bundle_, vector, &detail)) {
      return grpc::Status::OK;
    }
    return report_failure(kBackend, EmbeddingFailureStage::kOutput, detail,
                          "turboembed returned an invalid embedding answer");
  }

  // One stream for the batch: the header, then the documents, each answer
  // read in input order. No more documents, and no more text bytes, are
  // unanswered at a time than `limits` says one stream may queue, so the
  // server never has to stall this side's writes while this side is not
  // reading its answers.
  grpc::Status run_stream(const std::vector<std::string>& texts, const ServedBundle& limits,
                          const EmbeddingCancelled& cancelled,
                          std::vector<std::vector<float>>* vectors) const {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + options_.batch_timeout);
    const CancelWatch watch(context,
                            cancelled ? CollectorCancelled(cancelled) : CollectorCancelled());
    const auto stream = stub_->AnalyzeStream(&context);
    turbo::AnalyzeStreamRequest request;
    request.mutable_header()->set_order(turbo::ANALYZE_ORDER_INPUT);
    request.mutable_header()->set_max_inflight(static_cast<std::uint32_t>(limits.window));
    bool writing = stream->Write(request);
    bool closed = false;
    std::size_t sent = 0;
    std::size_t unanswered_bytes = 0;
    const auto fits = [&] {
      const std::size_t unanswered = sent - vectors->size();
      if (unanswered == 0) return true;  // one document always goes
      return unanswered < limits.window &&
             (limits.window_bytes == 0 ||
              unanswered_bytes + texts[sent].size() <= limits.window_bytes);
    };
    grpc::Status outcome = grpc::Status::OK;
    vectors->reserve(texts.size());
    while (vectors->size() < texts.size()) {
      while (writing && sent < texts.size() && fits()) {
        fill_document(texts[sent], sent, &request);
        writing = stream->Write(request);
        if (writing) unanswered_bytes += texts[sent++].size();
      }
      if (writing && sent == texts.size() && !closed) closed = stream->WritesDone();
      turbo::AnalyzeStreamResponse answer;
      if (!stream->Read(&answer)) break;
      std::vector<float> vector;
      outcome = read_answer(answer, vectors->size(), &vector);
      if (!outcome.ok()) break;
      unanswered_bytes -= texts[vectors->size()].size();
      vectors->push_back(std::move(vector));
    }
    const bool complete = outcome.ok() && vectors->size() == texts.size();
    const grpc::Status finished = end_stream(&context, stream.get(), !outcome.ok(), closed);
    if (complete || !outcome.ok()) return outcome;
    if (cancelled && cancelled()) return cancelled_status();
    return unavailable(options_.target, finished,
                       std::format("stream ended after {} of {} answers", vectors->size(),
                                   texts.size()));
  }

  // Ends the call and returns its status. A batch this side gave up on
  // (`abandoned`: an answer it could not use) is cancelled first, so the
  // server stops work nobody will read. A stream the server ended is not:
  // its own status is the reason, and a cancel would replace it.
  static grpc::Status end_stream(
      grpc::ClientContext* context,
      grpc::ClientReaderWriter<turbo::AnalyzeStreamRequest, turbo::AnalyzeStreamResponse>* stream,
      bool abandoned, bool closed) {
    if (abandoned) context->TryCancel();
    if (!closed) stream->WritesDone();
    turbo::AnalyzeStreamResponse rest;
    while (stream->Read(&rest)) {}
    return stream->Finish();
  }

  void fill_document(const std::string& text, std::size_t index,
                     turbo::AnalyzeStreamRequest* request) const {
    auto* document = request->mutable_document();
    document->set_id(std::to_string(index));
    document->set_model(options_.model);
    document->set_text(text);
    document->set_output(turbo::ANALYZE_OUTPUT_VECTORS);
    auto* asked = document->mutable_options();
    asked->set_truncate(kTruncateNone);
    asked->set_pooling(kPoolingMean);
    asked->set_normalize(kNormalizeL2);
  }

  TurboEmbedOptions options_;
  std::size_t batch_bytes_;
  std::shared_ptr<grpc::Channel> channel_;
  std::unique_ptr<turbo::AnalysisService::Stub> stub_;
  ServedBundle bundle_;
  std::size_t batch_size_ = 0;
};

}  // namespace

std::shared_ptr<EmbeddingEngine> make_turboembed_engine(const EmbeddingConfig& config,
                                                        std::shared_ptr<grpc::Channel> channel) {
  return std::make_shared<TurboEmbedEngine>(config, std::move(channel));
}

}  // namespace grparse::embedding::detail
