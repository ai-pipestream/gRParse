#pragma once

// The finished chunks as the wire carries them, each with its key and metadata.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "chunker.h"
#include "token_counter.h"
#include "work_chunk.h"

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

std::vector<parsev1::Chunk> materialize(const std::vector<WorkChunk>& work,
                                        std::string_view filename, const ChunkOptions& options,
                                        const std::string& digest, const TokenCounter& counter,
                                        const docv1::Document& document);

// What a chunker that counts its own tokens says of one chunk.
struct CountedChunk {
  std::int32_t num_tokens = 0;
  bool over_budget = false;
};

// The same, for chunks whose token counts come with them (`counted`, one
// for each chunk of `work`) instead of from a counter of this module.
std::vector<parsev1::Chunk> materialize(const std::vector<WorkChunk>& work,
                                        const std::vector<CountedChunk>& counted,
                                        std::string_view filename, const ChunkOptions& options,
                                        const std::string& digest,
                                        const docv1::Document& document);

}  // namespace grparse::chunking
