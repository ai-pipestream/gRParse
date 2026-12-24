// The two chunkers: the walk alone, and the walk followed by the hybrid passes.

#include "chunker.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <grpcpp/support/status.h>

#include "chunk_proto.h"
#include "document_walk.h"
#include "hybrid_options.h"
#include "hybrid_passes.h"
#include "token_counter.h"

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

std::vector<parsev1::Chunk> chunk_hierarchical(const docv1::Document& document,
                                               const OffsetTable& offsets,
                                               const ChunkOptions& options,
                                               std::string_view filename,
                                               parsev1::RenderOmissions* omissions) {
  Chunker chunker(document, offsets, options);
  const std::vector<WorkChunk> work = chunker.run();
  chunker.report(omissions);
  // The hierarchical chunker has no tokenizer option; its informational
  // num_tokens is always the wordish/1 count.
  const TokenCounter counter;
  return materialize(work, filename, options, std::string(kHierarchicalRules), counter,
                     document);
}

grpc::Status chunk_hybrid(const docv1::Document& document, const OffsetTable& offsets,
                          const parsev1::HybridChunkerOptions& options,
                          std::string_view filename, std::vector<parsev1::Chunk>* out,
                          parsev1::RenderOmissions* omissions,
                          parsev1::HybridChunkerOptions* ran_with) {
  const ChunkOptions serialization = chunk_options_from(options);
  parsev1::HybridChunkerOptions settled = options;
  TokenCounter counter;
  if (grpc::Status status = settle_hybrid_options(&settled, &counter); !status.ok()) return status;
  const int max_tokens = settled.max_tokens();
  // The wire default of an unset merge_peers is on: peers merge unless the
  // caller says otherwise.
  const bool peers = !options.has_merge_peers() || options.merge_peers();
  Chunker chunker(document, offsets, serialization);
  std::vector<WorkChunk> work = chunker.run();
  chunker.report(omissions);
  try {
    if (peers) work = merge_peers(std::move(work), max_tokens, counter);
    work = split_oversized(std::move(work), max_tokens, counter);
    *out = materialize(work, filename, serialization,
                       hybrid_rules_digest(max_tokens, peers,
                                           settled.has_tokenizer() ? settled.tokenizer()
                                                                   : counter.rules()),
                       counter, document);
  } catch (const UncountableText& error) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, error.what());
  }
  if (ran_with != nullptr) *ran_with = std::move(settled);
  return grpc::Status::OK;
}

}  // namespace grparse::chunking
