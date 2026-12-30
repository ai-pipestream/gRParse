// Which chunker a hybrid request runs on.

#include "chunk_engine.h"

#include <format>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

std::mutex& engines_mutex() {
  static std::mutex mutex;
  return mutex;
}

ChunkEngines& installed() {
  static ChunkEngines engines;
  return engines;
}

}  // namespace

void install_chunk_engines(ChunkEngines engines) {
  if (engines.unset != parsev1::CHUNK_ENGINE_BUILTIN &&
      engines.unset != parsev1::CHUNK_ENGINE_TURBOEMBED) {
    throw std::invalid_argument("the default chunk engine must be builtin or turboembed");
  }
  if (engines.unset == parsev1::CHUNK_ENGINE_TURBOEMBED && !engines.turboembed) {
    throw std::invalid_argument(
        "the default chunk engine is turboembed and no turboembed chunk engine was built");
  }
  const std::lock_guard lock(engines_mutex());
  installed() = std::move(engines);
}

grpc::Status select_chunk_engine(const parsev1::HybridChunkerOptions& options,
                                 std::shared_ptr<const ChunkEngine>* engine) {
  ChunkEngines engines;
  {
    const std::lock_guard lock(engines_mutex());
    engines = installed();
  }
  const parsev1::ChunkEngine asked =
      options.engine() == parsev1::CHUNK_ENGINE_UNSPECIFIED ? engines.unset : options.engine();
  switch (asked) {
    case parsev1::CHUNK_ENGINE_BUILTIN:
      engine->reset();
      return grpc::Status::OK;
    case parsev1::CHUNK_ENGINE_TURBOEMBED:
      if (!engines.turboembed) {
        return {grpc::StatusCode::FAILED_PRECONDITION,
                "chunking_options.engine CHUNK_ENGINE_TURBOEMBED needs " +
                    engines.turboembed_missing};
      }
      *engine = std::move(engines.turboembed);
      return grpc::Status::OK;
    default:
      return {grpc::StatusCode::INVALID_ARGUMENT,
              std::format("chunking_options.engine {} is not a chunk engine",
                          static_cast<int>(options.engine()))};
  }
}

grpc::Status chunk_hybrid_with(docv1::Document* document, const OffsetTable& offsets,
                               const parsev1::HybridChunkerOptions& options,
                               std::string_view filename, const ChunkCancelled& cancelled,
                               std::vector<parsev1::Chunk>* out,
                               parsev1::RenderOmissions* omissions,
                               parsev1::HybridChunkerOptions* ran_with) {
  std::shared_ptr<const ChunkEngine> engine;
  if (grpc::Status selected = select_chunk_engine(options, &engine); !selected.ok()) {
    return selected;
  }
  if (!engine) return chunk_hybrid(*document, offsets, options, filename, out, omissions, ran_with);
  return engine->chunk(document, offsets, options, filename, cancelled, out, omissions, ran_with);
}

}  // namespace grparse::chunking
