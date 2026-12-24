#pragma once

// The finished chunks as the wire carries them, each with its key and metadata.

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

}  // namespace grparse::chunking
