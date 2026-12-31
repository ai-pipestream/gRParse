#include "turboembed_chunker.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <format>
#include <print>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "../chunking/chunk_proto.h"
#include "../chunking/held_image_bytes.h"
#include "../chunking/turbo_chunk_map.h"
#include "../collectors/collector_support.h"
#include "../targets/sha256.h"
#include "grparse/document_parser_service.h"
#include "turbo_analysis.grpc.pb.h"
#include "turboembed_config.h"

namespace grparse::embedding::detail {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace turbo = ::turbo::result::v1;

// The steps of one chunk request, in the order the server runs them. The
// Document seeds the structure layers itself, so no structure step is named.
constexpr std::string_view kSteps[] = {
    "turbo-sentdetect:rules",     "turbo-tokenize:uax29-untyped", "turbo:structure-boundaries",
    "turbo:clause-boundaries",    "turbo:subwords",               "turbo:chunker"};

constexpr std::string_view kSubwordLayer = "turbo:subwords";

grpc::Status refuse_option(std::string_view option, std::string_view why) {
  return {grpc::StatusCode::INVALID_ARGUMENT,
          std::format("chunking option '{}' {} under CHUNK_ENGINE_TURBOEMBED", option, why)};
}

// The model a served bundle chunks for.
struct ServedModel {
  std::string id;
  std::string revision;  // the bundle's SHA-256 when it states one
  bool same(const turbo::ModelRef& other) const {
    return other.id() == id && (other.sha256().empty() ? other.revision() : other.sha256()) == revision;
  }
};

// The rule set a chunk answer was cut under: what each layer of the answer
// says wrote it, in a form two answers under the same rules spell alike
// whatever the document held.
std::string rules_hash(const turbo::DocumentGraphResponse& answer) {
  std::set<std::string> writers;
  for (const turbo::LayerInfo& layer : answer.layers()) {
    writers.insert(std::format("{}/{}/{:016x}", layer.annotator(), layer.version(),
                               layer.config_hash()));
  }
  std::string material;
  for (const std::string& writer : writers) {
    material += std::format("{}:{}", writer.size(), writer);
  }
  return targets::sha256_hex(material).substr(0, 16);
}

class TurboChunkEngine final : public chunking::ChunkEngine {
 public:
  TurboChunkEngine(const TurboEmbedOptions& options, std::shared_ptr<grpc::Channel> channel)
      : options_(options), channel_(std::move(channel)) {
    if (options_.target.empty() && !channel_) {
      throw std::invalid_argument("the turboembed chunk engine needs GRPARSE_TURBOEMBED_TARGET");
    }
    if (!channel_) {
      channel_ = grpc::CreateCustomChannel(options_.target, grpc::InsecureChannelCredentials(),
                                           turboembed_channel_arguments());
    }
    stub_ = turbo::AnalysisService::NewStub(channel_);
    read_model();
    probe();
    std::println("gRParse turboembed chunker: {} chunks for {} ({}, revision {})",
                 options_.target, options_.model, model_.id, model_.revision);
  }

  grpc::Status validate(const parsev1::HybridChunkerOptions& options) const override {
    if (options.has_max_tokens() && options.max_tokens() <= 0) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "chunking option 'max_tokens' must be positive"};
    }
    if (options.has_tokenizer() && options.tokenizer() != model_.id &&
        options.tokenizer() != options_.model) {
      return refuse_option("tokenizer", std::format("must be unset or {}, the served model,",
                                                    model_.id));
    }
    if (!options.tokenizer_path().empty()) return refuse_option("tokenizer_path", "has no meaning");
    if (options.has_merge_peers() && !options.merge_peers()) {
      return refuse_option("merge_peers", "cannot be false");
    }
    if (options.use_markdown_tables()) return refuse_option("use_markdown_tables", "is not offered");
    if (options.use_markdown_images()) return refuse_option("use_markdown_images", "is not offered");
    if (options.has_image_placeholder()) return refuse_option("image_placeholder", "has no meaning");
    return grpc::Status::OK;
  }

  grpc::Status chunk(docv1::Document* document, const chunking::OffsetTable& offsets,
                     const parsev1::HybridChunkerOptions& options, std::string_view filename,
                     const chunking::ChunkCancelled& cancelled, std::vector<parsev1::Chunk>* out,
                     parsev1::RenderOmissions* omissions,
                     parsev1::HybridChunkerOptions* ran_with) const override {
    if (grpc::Status valid = validate(options); !valid.ok()) return valid;
    turbo::AnalyzePipelineRequest request = request_for(options);
    std::size_t image_bytes = 0;
    {
      // The pictures are no part of what a chunker reads, and most of a
      // large Document's bytes.
      const chunking::HeldImageBytes held(document);
      image_bytes = held.bytes();
      if (!document->SerializeToString(request.mutable_pipestream_document())) {
        return failed(grpc::StatusCode::INTERNAL, "the Document could not be serialized");
      }
    }
    const std::size_t sent_bytes = request.pipestream_document().size();
    turbo::DocumentGraphResponse answer;
    if (grpc::Status called = analyze(request, cancelled, &answer); !called.ok()) {
      return refusal(called, sent_bytes, image_bytes, cancelled);
    }
    request.Clear();
    if (grpc::Status sound = same_model(answer); !sound.ok()) return sound;
    chunking::ChunkOptions serialization;
    serialization.include_raw_text = options.include_raw_text();
    chunking::TurboChunks mapped;
    parsev1::RenderOmissions left_out;
    if (grpc::Status read = chunking::map_turbo_chunks(answer.typed(), *document, offsets,
                                                       serialization, &mapped, &left_out);
        !read.ok()) {
      return failed(read.error_code(), read.error_message());
    }
    const std::string digest = std::format(
        "turboembed-chunk/1;model={};rev={};max_tokens={};rules={}", model_.id, model_.revision,
        options.has_max_tokens() ? std::to_string(options.max_tokens()) : "model",
        rules_hash(answer));
    *out = chunking::materialize(mapped.work, mapped.counted, filename, serialization, digest,
                                 *document);
    if (omissions != nullptr) omissions->MergeFrom(left_out);
    if (ran_with != nullptr) {
      *ran_with = options;
      ran_with->set_engine(parsev1::CHUNK_ENGINE_TURBOEMBED);
      ran_with->set_tokenizer(model_.id);
      ran_with->set_merge_peers(true);
    }
    return grpc::Status::OK;
  }

 private:
  // Reads the served bundle's model from the capability listing; throws
  // when the server cannot be asked or does not serve the bundle.
  void read_model() {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + options_.connect_timeout);
    context.set_wait_for_ready(true);
    turbo::CapabilitiesResponse listing;
    const grpc::Status listed = stub_->Capabilities(&context, {}, &listing);
    if (!listed.ok()) {
      throw std::invalid_argument(std::format(
          "turboembed server at {} did not answer its capability listing within {} ms: {} ({})",
          options_.target, options_.connect_timeout.count(), listed.error_message(),
          static_cast<int>(listed.error_code())));
    }
    const auto found = std::ranges::find(listing.bundles(), options_.model,
                                         &turbo::BundleCapabilities::name);
    if (found == listing.bundles().end() || found->model().id().empty()) {
      throw std::invalid_argument(std::format(
          "turboembed server at {} cannot chunk for gRParse: it serves no bundle named {} with "
          "a model id",
          options_.target, options_.model));
    }
    const turbo::ModelRef& model = found->model();
    model_ = {model.id(), model.sha256().empty() ? model.revision() : model.sha256()};
  }

  // Chunks a one-line Document, so a server that lacks a step, or the item
  // layer the mapping reads, fails the startup with its own reason.
  void probe() const {
    docv1::Document document;
    document.mutable_body()->set_self_ref("#/body");
    document.mutable_body()->add_children()->set_ref("#/texts/0");
    auto* base = document.add_texts()->mutable_text()->mutable_base();
    base->set_self_ref("#/texts/0");
    base->set_text("gRParse checks that this server chunks a document.");
    turbo::AnalyzePipelineRequest request = request_for({});
    turbo::DocumentGraphResponse answer;
    grpc::Status probed =
        document.SerializeToString(request.mutable_pipestream_document())
            ? analyze(request, {}, &answer)
            : grpc::Status(grpc::StatusCode::INTERNAL, "the probe Document did not serialize");
    if (probed.ok()) probed = same_model(answer, false);
    chunking::TurboChunks mapped;
    if (probed.ok()) {
      probed = chunking::map_turbo_chunks(answer.typed(), document,
                                          chunking::derive_offsets(document), {}, &mapped, nullptr);
    }
    if (probed.ok() && mapped.work.size() != 1) {
      probed = {grpc::StatusCode::INTERNAL,
                std::format("it cut a one-line document into {} chunks", mapped.work.size())};
    }
    if (!probed.ok()) {
      throw std::invalid_argument(std::format(
          "turboembed server at {} cannot chunk for gRParse: {} ({})", options_.target,
          probed.error_message(), static_cast<int>(probed.error_code())));
    }
  }

  turbo::AnalyzePipelineRequest request_for(const parsev1::HybridChunkerOptions& options) const {
    turbo::AnalyzePipelineRequest request;
    request.set_doc_id("grparse");
    request.set_model(options_.model);
    for (const std::string_view step : kSteps) request.add_steps(std::string(step));
    request.mutable_typed_result()->set_offsets(turbo::OFFSET_MODE_UTF8);
    if (options.has_max_tokens()) {
      request.mutable_chunk_budget()->set_max_tokens(
          static_cast<std::uint32_t>(options.max_tokens()));
    }
    return request;
  }

  // One call: the events are read to the end, the Complete one is kept.
  // The call's own status when it is not OK; INTERNAL for a failed step or
  // a call that ended well without an answer.
  grpc::Status analyze(const turbo::AnalyzePipelineRequest& request,
                       const chunking::ChunkCancelled& cancelled,
                       turbo::DocumentGraphResponse* answer) const {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + options_.chunk_timeout);
    const CancelWatch watch(context,
                            cancelled ? CollectorCancelled(cancelled) : CollectorCancelled());
    const auto events = stub_->AnalyzeDocumentProgressive(&context, request);
    turbo::AnalyzeProgressiveEvent event;
    std::string failed_step;
    bool complete = false;
    while (events->Read(&event)) {
      if (event.has_step_failed() && failed_step.empty()) {
        failed_step = std::format("step {} failed: {}", event.step_failed().step_id(),
                                  event.step_failed().failure().message());
      } else if (event.has_complete()) {
        answer->Swap(event.mutable_complete());
        complete = true;
      }
    }
    if (const grpc::Status finished = events->Finish(); !finished.ok()) return finished;
    if (!failed_step.empty()) return {grpc::StatusCode::INTERNAL, failed_step};
    if (!complete || !answer->has_typed()) {
      return {grpc::StatusCode::INTERNAL, "the call ended without a typed answer"};
    }
    return grpc::Status::OK;
  }

  // The subwords of the answer were counted by the model this engine
  // reported: a server restarted with another bundle fails the request.
  grpc::Status same_model(const turbo::DocumentGraphResponse& answer, bool log = true) const {
    const auto subwords = std::ranges::find(answer.layers(), kSubwordLayer,
                                            &turbo::LayerInfo::layer);
    std::string problem;
    if (subwords == answer.layers().end()) {
      problem = "its answer names no model for the token counts";
    } else if (!model_.same(subwords->model())) {
      problem = std::format("it counted tokens with {} (revision {}) where it listed {} "
                            "(revision {}) at startup",
                            subwords->model().id(),
                            subwords->model().sha256().empty() ? subwords->model().revision()
                                                               : subwords->model().sha256(),
                            model_.id, model_.revision);
    }
    if (problem.empty()) return grpc::Status::OK;
    if (!log) return {grpc::StatusCode::FAILED_PRECONDITION, problem};
    return failed(grpc::StatusCode::FAILED_PRECONDITION, problem);
  }

  // What the caller sees for a call that did not end well.
  grpc::Status refusal(const grpc::Status& called, std::size_t sent_bytes,
                       std::size_t image_bytes, const chunking::ChunkCancelled& cancelled) const {
    if (cancelled && cancelled()) return {grpc::StatusCode::CANCELLED, "chunking cancelled"};
    const std::string& said = called.error_message();
    switch (called.error_code()) {
      case grpc::StatusCode::INVALID_ARGUMENT:
        // The budget is the caller's own option; the server's words name
        // what it takes.
        if (said.contains("chunk_budget.max_tokens")) {
          return {grpc::StatusCode::INVALID_ARGUMENT,
                  "chunking option 'max_tokens': the turboembed server answered: " + said};
        }
        return failed(grpc::StatusCode::FAILED_PRECONDITION, "it refused the request: " + said);
      case grpc::StatusCode::RESOURCE_EXHAUSTED:
        return failed(grpc::StatusCode::RESOURCE_EXHAUSTED,
                      std::format("the Document is {} bytes without its {} image bytes, more "
                                  "than the server takes in one request (its "
                                  "--max-message-bytes): {}",
                                  sent_bytes, image_bytes, said));
      case grpc::StatusCode::OUT_OF_RANGE:
        // The server's own capacity, its text limit among them; no setting
        // of this server moves it.
        return failed(grpc::StatusCode::RESOURCE_EXHAUSTED,
                      std::format("the Document ({} bytes without its {} image bytes) is over "
                                  "what the server takes: {}",
                                  sent_bytes, image_bytes, said));
      case grpc::StatusCode::DEADLINE_EXCEEDED:
        return failed(grpc::StatusCode::UNAVAILABLE,
                      std::format("the server did not answer in the {} ms a request has "
                                  "(GRPARSE_TURBOEMBED_CHUNK_SECONDS)",
                                  options_.chunk_timeout.count()));
      case grpc::StatusCode::UNAVAILABLE:
      case grpc::StatusCode::CANCELLED:
        return failed(grpc::StatusCode::UNAVAILABLE,
                      std::format("the server could not be reached or stopped answering: {} ({})",
                                  said.empty() ? "no message" : said,
                                  static_cast<int>(called.error_code())));
      case grpc::StatusCode::INTERNAL:
        return failed(grpc::StatusCode::INTERNAL, said);
      default:
        return failed(grpc::StatusCode::FAILED_PRECONDITION,
                      std::format("it refused the request: {} ({})", said,
                                  static_cast<int>(called.error_code())));
    }
  }

  // Logs the failure with the target and returns it as the caller sees it.
  grpc::Status failed(grpc::StatusCode code, std::string_view detail) const {
    std::println(stderr, "gRParse turboembed chunker: {}: {}", options_.target, detail);
    return {code, std::format("turboembed chunking failed: {}", detail)};
  }

  TurboEmbedOptions options_;
  std::shared_ptr<grpc::Channel> channel_;
  std::unique_ptr<turbo::AnalysisService::Stub> stub_;
  ServedModel model_;
};

}  // namespace

std::shared_ptr<const chunking::ChunkEngine> make_turboembed_chunk_engine(
    const TurboEmbedOptions& options, std::shared_ptr<grpc::Channel> channel) {
  return std::make_shared<TurboChunkEngine>(options, std::move(channel));
}

}  // namespace grparse::embedding::detail

namespace grparse::embedding {

chunking::ChunkEngines build_chunk_engines(const EmbeddingConfig& config,
                                           std::shared_ptr<grpc::Channel> channel) {
  const char* named = std::getenv("GRPARSE_CHUNK_ENGINE");
  const std::string_view engine = named == nullptr || *named == '\0' ? "builtin" : named;
  if (engine != "builtin" && engine != "turboembed") {
    throw std::invalid_argument("GRPARSE_CHUNK_ENGINE must be builtin or turboembed");
  }
  const bool by_default = engine == "turboembed";
  chunking::ChunkEngines engines;
  if (config.backend != EmbeddingBackend::turboembed) {
    if (by_default) {
      throw std::invalid_argument(
          "GRPARSE_CHUNK_ENGINE=turboembed needs GRPARSE_TURBOEMBED_TARGET (host:port)");
    }
  } else {
    try {
      engines.turboembed =
          detail::make_turboembed_chunk_engine(config.turboembed, std::move(channel));
    } catch (const std::invalid_argument& error) {
      if (by_default) throw;
      // The server still embeds; only a request that names this engine is
      // told what is missing.
      std::println(stderr, "gRParse turboembed chunker: not offered: {}", error.what());
      engines.turboembed_missing =
          std::format("a turboembed server that chunks: {}", error.what());
    }
  }
  if (by_default) engines.unset = ai::pipestream::parse::v1::CHUNK_ENGINE_TURBOEMBED;
  std::println("gRParse hybrid chunk engine: {} unless a request names one "
               "(GRPARSE_CHUNK_ENGINE)",
               engine);
  return engines;
}

}  // namespace grparse::embedding
