#include "hybrid_passes.h"

#include <algorithm>
#include <cstdio>
#include <print>
#include <string>
#include <utility>
#include <vector>

#include "pack_spans.h"
#include "sentence_rules.h"
#include "token_counter.h"

namespace grparse::chunking {

namespace {

int heading_tokens(const WorkChunk& chunk, const TokenCounter& counter) {
  std::string block;
  for (const auto& heading : chunk.headings) {
    block += heading;
    block.push_back('\n');
  }
  return counter.count(block);
}

void fold_peer(WorkChunk* into, WorkChunk&& next, std::string&& merged_text) {
  into->text = std::move(merged_text);
  for (auto& caption : next.captions) into->captions.push_back(std::move(caption));
  for (auto& item : next.doc_items) into->doc_items.push_back(std::move(item));
  into->pages.insert(next.pages.begin(), next.pages.end());
  into->offsets_complete = into->offsets_complete && next.offsets_complete;
  into->languages.merge(next.languages);
  into->language_unknown = into->language_unknown || next.language_unknown;
  if (into->offsets_known && next.offsets_known) {
    into->start = std::min(into->start, next.start);
    into->end = std::max(into->end, next.end);
  } else {
    into->offsets_known = false;
  }
  into->offsets_exact = false;
  if (next.min_confidence.has_value() &&
      (!into->min_confidence.has_value() || *next.min_confidence < *into->min_confidence)) {
    into->min_confidence = next.min_confidence;
  }
  into->saw_digital = into->saw_digital || next.saw_digital;
  into->saw_ocr = into->saw_ocr || next.saw_ocr;
}

}  // namespace

std::vector<WorkChunk> merge_peers(std::vector<WorkChunk>&& work, int max_tokens,
                                   const TokenCounter& counter) {
  std::vector<WorkChunk> merged;
  for (auto& chunk : work) {
    if (!merged.empty() && merged.back().headings == chunk.headings) {
      std::string candidate = merged.back().text + "\n" + chunk.text;
      WorkChunk probe;
      probe.headings = chunk.headings;
      probe.text = candidate;
      if (counter.count(contextualized(probe)) <= max_tokens) {
        fold_peer(&merged.back(), std::move(chunk), std::move(candidate));
        continue;
      }
    }
    merged.push_back(std::move(chunk));
  }
  return merged;
}

std::vector<WorkChunk> split_oversized(std::vector<WorkChunk>&& work, int max_tokens,
                                       const TokenCounter& counter) {
  std::vector<WorkChunk> split;
  int unsplit = 0;
  int still_over = 0;
  for (auto& chunk : work) {
    if (counter.count(contextualized(chunk)) <= max_tokens) {
      split.push_back(std::move(chunk));
      continue;
    }
    int budget = max_tokens - heading_tokens(chunk, counter);
    if (budget <= 0) {
      // The heading trail alone fills the budget, so no piece of the text
      // fits beside it; cutting it to single tokens would only multiply
      // chunks that are each still over. It goes out whole, logged, the
      // case docling-core's HybridChunker also warns about.
      ++unsplit;
      split.push_back(std::move(chunk));
      continue;
    }
    const std::vector<char32_t> points = decode_utf8(chunk.text);
    const SpanCounter tokens_in = [&points, &counter](const Span& span) {
      return counter.count(points.data() + span.begin, points.data() + span.end);
    };
    std::vector<Span> pieces = pack_spans(points, budget, tokens_in, counter.codepoint_bounded());
    // The budget above assumes heading + text counts add up. A tokenizer
    // whose merges cross the heading's newline breaks that, so each piece is
    // re-measured in context and the text budget shrinks by the worst
    // overflow until every piece fits: docling-core #690's convergence loop.
    // When shrinking would take the budget to zero, the loop stops and the
    // last packing ships as it is: its pieces (or the whole chunk, when the
    // packing is one piece) are still over max_tokens, counted apart from
    // the heading-trail case above.
    std::string headings_block;
    for (const auto& heading : chunk.headings) {
      headings_block += heading;
      headings_block.push_back('\n');
    }
    while (true) {
      int overflow = 0;
      for (const Span& piece : pieces) {
        const std::string text =
            encode_utf8(points.data() + piece.begin, points.data() + piece.end);
        overflow = std::max(overflow, counter.count(headings_block + text) - max_tokens);
      }
      if (overflow <= 0) {
        break;
      }
      if (budget - overflow <= 0) {
        ++still_over;
        break;
      }
      budget -= overflow;
      pieces = pack_spans(points, budget, tokens_in, counter.codepoint_bounded());
    }
    if (pieces.size() <= 1) {
      split.push_back(std::move(chunk));
      continue;
    }
    // `points` holds the text; a copy of it in every part would cost the
    // square of the item.
    chunk.text.clear();
    for (const Span& piece : pieces) {
      WorkChunk part = chunk;
      part.text = encode_utf8(points.data() + piece.begin, points.data() + piece.end);
      if (chunk.offsets_exact) {
        part.start = chunk.start + piece.begin;
        part.end = chunk.start + piece.end;
      } else {
        part.offsets_known = false;
      }
      split.push_back(std::move(part));
    }
  }
  if (unsplit > 0) {
    std::println(stderr,
                 "gRParse chunker: {} chunk(s) left unsplit over max_tokens={}: the heading "
                 "trail alone reaches the budget",
                 unsplit, max_tokens);
  }
  if (still_over > 0) {
    std::println(stderr,
                 "gRParse chunker: {} chunk(s) still over max_tokens={} after splitting: the "
                 "contextualized pieces did not converge under the budget",
                 still_over, max_tokens);
  }
  return split;
}

}  // namespace grparse::chunking
