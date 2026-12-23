#include "pack_spans.h"

#include <algorithm>
#include <cstddef>

#include "token_counter.h"

namespace grparse::chunking {
namespace {

// How far a count may fall when a unit is added. Under a tokenizer whose
// tokens can span a space, one more word can let the words before it join
// into fewer tokens, so a prefix that fits can follow one that does not.
// A search that lands past such a prefix is walked back over the counts
// this close to the budget, for at most kWalkedUnits units, since units that
// count as nothing would never leave that range.
constexpr int kCountDip = 8;
constexpr std::size_t kWalkedUnits = 32;

// Packs consecutive units, each of which fits the budget on its own.
class UnitPacker {
 public:
  UnitPacker(const std::vector<char32_t>& points, int budget, const SpanCounter& tokens_in,
             std::vector<Span>* pieces)
      : points_(points), budget_(budget), tokens_in_(tokens_in), pieces_(*pieces) {}

  // `tokens` is the count of the unit alone.
  void add(const Span& unit, int tokens) {
    units_.push_back(unit);
    unit_tokens_.push_back(tokens);
  }

  // Emits the pieces of the units added so far. The next unit starts a piece.
  void drain() {
    for (std::size_t first = 0; first < units_.size();) {
      const std::size_t last = last_that_fits(first);
      const Span piece = trim({units_[first].begin, units_[last].end});
      if (!piece.empty()) pieces_.push_back(piece);
      first = last + 1;
    }
    units_.clear();
    unit_tokens_.clear();
  }

 private:
  int count(std::size_t first, std::size_t last) const {
    return tokens_in_({units_[first].begin, units_[last].end});
  }

  // The unit where the counts of the units alone add up to the budget.
  std::size_t guess(std::size_t first) const {
    std::size_t last = first;
    long total = unit_tokens_[first];
    while (last + 1 < units_.size() && total + unit_tokens_[last + 1] <= budget_) {
      total += unit_tokens_[++last];
    }
    return last;
  }

  // The last unit before the first one that takes the piece starting at
  // `first` over the budget, as long as counts fall by no more than
  // kCountDip as units are added. The search starts at the guess, doubles away
  // from it and bisects, so it counts a few pieces' worth of text where one
  // count for each unit added would cost the square of the piece.
  std::size_t last_that_fits(std::size_t first) const {
    std::size_t fits = first;
    std::size_t over = units_.size();
    int fits_count = 0;
    const auto fits_at = [&](std::size_t last) {
      const int counted = count(first, last);
      if (counted > budget_) {
        over = last;
        return false;
      }
      fits = last;
      fits_count = counted;
      return true;
    };
    const std::size_t start = guess(first);
    if (start == first || fits_at(start)) {
      for (std::size_t step = 1; over - fits > 1; step *= 2) {
        if (!fits_at(std::min(over - 1, fits + step))) break;
      }
    } else {
      for (std::size_t step = 1; over - fits > 1; step *= 2) {
        if (fits_at(over - std::min(step, over - fits - 1))) break;
      }
    }
    while (over - fits > 1) fits_at(fits + (over - fits) / 2);

    int counted = fits_count;
    const std::size_t stop = fits - std::min(fits - first, kWalkedUnits);
    for (std::size_t last = fits;
         last > std::max(stop, first + 1) && counted > budget_ - kCountDip;) {
      counted = count(first, --last);
      if (counted > budget_) fits = last - 1;
    }
    return fits;
  }

  Span trim(Span span) const {
    while (span.begin < span.end && is_wordish_whitespace(points_[span.begin])) ++span.begin;
    while (span.end > span.begin && is_wordish_whitespace(points_[span.end - 1])) --span.end;
    return span;
  }

  const std::vector<char32_t>& points_;
  int budget_;
  const SpanCounter& tokens_in_;
  std::vector<Span>& pieces_;
  std::vector<Span> units_;
  std::vector<int> unit_tokens_;
};

void cut_by_code_points(const Span& word, int budget, std::vector<Span>* pieces) {
  const auto step = static_cast<std::size_t>(budget);
  for (std::size_t cut = word.begin; cut < word.end; cut += step) {
    pieces->push_back({cut, std::min(word.end, cut + step)});
  }
}

// Measured cut: O(log P) counts of at most 2P code points per piece of P, so
// a long unbroken run (a data URI, a minified blob) costs about its own
// length times log P rather than its square.
void cut_by_count(const Span& word, int budget, const SpanCounter& tokens_in,
                  std::vector<Span>* pieces) {
  std::size_t cut = word.begin;
  while (cut < word.end) {
    std::size_t fits = cut + 1;
    std::size_t over = word.end + 1;
    for (std::size_t step = 1; fits < word.end; step *= 2) {
      const std::size_t probe = std::min(word.end, fits + step);
      if (tokens_in({cut, probe}) > budget) {
        over = probe;
        break;
      }
      fits = probe;
    }
    while (over <= word.end && over - fits > 1) {
      const std::size_t middle = fits + (over - fits) / 2;
      if (tokens_in({cut, middle}) <= budget) {
        fits = middle;
      } else {
        over = middle;
      }
    }
    pieces->push_back({cut, fits});
    cut = fits;
  }
}

}  // namespace

std::vector<Span> pack_spans(const std::vector<char32_t>& points, int budget,
                             const SpanCounter& tokens_in, bool codepoint_bounded) {
  std::vector<Span> pieces;
  UnitPacker packer(points, budget, tokens_in, &pieces);
  for (const Span& sentence : split_sentences(points)) {
    if (const int tokens = tokens_in(sentence); tokens <= budget) {
      packer.add(sentence, tokens);
      continue;
    }
    // Words of a sentence over budget start a piece of their own; the last
    // of them may share one with the sentences that follow.
    packer.drain();
    std::size_t index = sentence.begin;
    while (index < sentence.end) {
      while (index < sentence.end && is_wordish_whitespace(points[index])) ++index;
      if (index >= sentence.end) break;
      std::size_t word_end = index;
      while (word_end < sentence.end && !is_wordish_whitespace(points[word_end])) ++word_end;
      const Span word{index, word_end};
      index = word_end;
      if (const int tokens = tokens_in(word); tokens <= budget) {
        packer.add(word, tokens);
        continue;
      }
      packer.drain();
      if (codepoint_bounded) {
        cut_by_code_points(word, budget, &pieces);
      } else {
        cut_by_count(word, budget, tokens_in, &pieces);
      }
    }
  }
  packer.drain();
  return pieces;
}

}  // namespace grparse::chunking
