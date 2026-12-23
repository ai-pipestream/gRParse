// Greedy packing for the hybrid chunker's split pass. Internal seam of the
// chunking module (src/chunking/*).
//
// Where a piece ends is part of the hybrid rule set a chunk's rules_digest
// names, so the cuts are fixed: a piece grows by whole units, sentences
// first and words inside a sentence that is over budget on its own, and ends
// before the first unit that takes its count over the budget. The search for
// that unit allows for a count that falls by up to 8 tokens as a unit is
// added, and takes a unit with no tokens of its own to add none; past a
// deeper fall a piece may end later.
#ifndef GRPARSE_CHUNKING_PACK_SPANS_H
#define GRPARSE_CHUNKING_PACK_SPANS_H

#include <functional>
#include <vector>

#include "sentence_rules.h"

namespace grparse::chunking {

// The token count of one span of the text being packed.
using SpanCounter = std::function<int(const Span&)>;

// Splits `points` into pieces of at most `budget` tokens each, trimmed of
// surrounding whitespace, in order. A word over budget on its own is cut
// inside: every `budget` code points when `codepoint_bounded` (no token
// spans fewer than one code point, as under wordish/1), else at the longest
// prefix whose count fits, and always after at least one code point.
std::vector<Span> pack_spans(const std::vector<char32_t>& points, int budget,
                             const SpanCounter& tokens_in, bool codepoint_bounded);

}  // namespace grparse::chunking

#endif
