#pragma once

// A hybrid chunker that is not this module's own, and which one a request
// gets. Internal seam of the chunking module: the service's two chunk paths
// call chunk_hybrid_with (below), the startup installs the engines, and an
// engine lives where its transport does (the turboembed server's is
// src/embeddings/turboembed_chunker.h).

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <grpcpp/support/status.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "chunker.h"

namespace grparse::chunking {

// True once the caller no longer wants the chunks.
using ChunkCancelled = std::function<bool()>;

class ChunkEngine {
 public:
  virtual ~ChunkEngine() = default;

  // Refuses the options this engine cannot honor, each as INVALID_ARGUMENT
  // naming the option. Runs on the thread a call arrives on, before any
  // parse: it reads the options and nothing else.
  virtual grpc::Status validate(
      const ai::pipestream::parse::v1::HybridChunkerOptions& options) const = 0;

  // Chunks `document` into `out`, with what chunk_hybrid promises of
  // `omissions` and `ran_with` (chunker.h). The document is the caller's
  // own and comes back as it was given: an engine may set parts of it aside
  // while it works (held_image_bytes.h) and restores them before it
  // returns, on every path. An engine that cannot chunk says why in its
  // status; there is no other chunker it falls back to.
  virtual grpc::Status chunk(ai::pipestream::document::v1::Document* document,
                             const OffsetTable& offsets,
                             const ai::pipestream::parse::v1::HybridChunkerOptions& options,
                             std::string_view filename, const ChunkCancelled& cancelled,
                             std::vector<ai::pipestream::parse::v1::Chunk>* out,
                             ai::pipestream::parse::v1::RenderOmissions* omissions,
                             ai::pipestream::parse::v1::HybridChunkerOptions* ran_with) const = 0;
};

// The engines of this process beside the built-in chunker.
struct ChunkEngines {
  // CHUNK_ENGINE_TURBOEMBED; null on a server that has none.
  std::shared_ptr<const ChunkEngine> turboembed;
  // Why there is none, for the request that names it.
  std::string turboembed_missing = "a server started with GRPARSE_TURBOEMBED_TARGET";
  // What a request that names no engine gets: CHUNK_ENGINE_BUILTIN or
  // CHUNK_ENGINE_TURBOEMBED (GRPARSE_CHUNK_ENGINE).
  ai::pipestream::parse::v1::ChunkEngine unset =
      ai::pipestream::parse::v1::CHUNK_ENGINE_BUILTIN;
};

// Sets the engines every later request selects from. The server calls it
// once, before it takes calls; a test calls it around its cases. Throws
// std::invalid_argument for a default that is no engine, or that names one
// `engines` does not hold.
void install_chunk_engines(ChunkEngines engines);

// The engine `options` selects: null in `engine` for the built-in chunker.
// INVALID_ARGUMENT for an engine value outside the enum, FAILED_PRECONDITION
// for CHUNK_ENGINE_TURBOEMBED on a server that has none, saying what it
// needs.
grpc::Status select_chunk_engine(const ai::pipestream::parse::v1::HybridChunkerOptions& options,
                                 std::shared_ptr<const ChunkEngine>* engine);

// chunk_hybrid (chunker.h) by the engine `options` selects. `options` must
// have passed validate_hybrid_options, which asks the same engine.
grpc::Status chunk_hybrid_with(ai::pipestream::document::v1::Document* document,
                               const OffsetTable& offsets,
                               const ai::pipestream::parse::v1::HybridChunkerOptions& options,
                               std::string_view filename, const ChunkCancelled& cancelled,
                               std::vector<ai::pipestream::parse::v1::Chunk>* out,
                               ai::pipestream::parse::v1::RenderOmissions* omissions = nullptr,
                               ai::pipestream::parse::v1::HybridChunkerOptions* ran_with = nullptr);

}  // namespace grparse::chunking
