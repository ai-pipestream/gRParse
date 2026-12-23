// Greedy packing for the hybrid chunker's split pass. Internal seam of the
// chunking module (src/chunking/*).
//
// Where a piece ends is part of the hybrid rule set a chunk's rules_digest
// names, so the cuts are fixed: a piece grows by whole units, sentences
// first and words inside a sentence that is over budget on its own, and ends
// before the first unit that takes its count over the budget. The search for
// that unit assumes two things about the counter:
//   - Adding one unit lowers a count by at most 8 tokens. Falls of several
//     units may add up.
//   - A run of units that counts as nothing, each unit alone and all of them
//     together, has no part that counts, and neither it nor any part of it
//     changes the count of the units before it.
// With a counter that breaks either, a piece may end earlier or later. The
// known way for a tokenizer to break the first is to delete a control
// character that separates two words, so a text with such words is packed
// without the search. For any counter, the code points counted to find the
// ends stay within 5 times those of growing each piece unit by unit.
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
