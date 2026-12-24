#pragma once

// What the hybrid chunker does to the walk's chunks: join small neighbours, then
// split what is over the token budget.

#include <vector>

#include "token_counter.h"
#include "work_chunk.h"

namespace grparse::chunking {

// Pass 2: consecutive chunks under the same heading trail join while their
// contextualized text still fits the budget. A different trail always
// breaks the run, whatever the budget allows.
std::vector<WorkChunk> merge_peers(std::vector<WorkChunk>&& work, int max_tokens,
                                   const TokenCounter& counter);

// Pass 3: split what is still over budget. The pieces keep the headings and
// the doc items of the chunk they came from; their offsets narrow only when
// the chunk was exactly one offset-table entry's text.
std::vector<WorkChunk> split_oversized(std::vector<WorkChunk>&& work, int max_tokens,
                                       const TokenCounter& counter);

}  // namespace grparse::chunking
