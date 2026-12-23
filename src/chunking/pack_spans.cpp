#include "pack_spans.h"

#include <algorithm>
#include <cstddef>

#include "token_counter.h"

namespace grparse::chunking {
namespace {

// How far a count may fall when a unit is added. Under a tokenizer whose
// tokens can span a space, one more word can let the words before it join
// into fewer tokens, so a prefix that fits can follow one that does not.
constexpr int kCountDip = 8;

// The search for a piece's end may count this many code points for each one
// that growing the piece unit by unit has counted.
constexpr std::size_t kSearchShare = 4;

// A piece expected to hold at most this many units is grown one by one,
// which counts less than the search and its proof do for so few.
constexpr std::size_t kGrownUnits = 32;

// Finds the end of the piece that starts at unit `first`: the last unit
// before the first one that takes the piece over the budget.
//
// Growing the piece one unit at a time finds it for any counter, but costs
// the square of the piece, so only short pieces are grown to their end. For
// the others the search looks for a unit that fits where the next does not,
// starting where the counts of the units alone add up to the budget, and then
// proves that every shorter piece fits too. The proof assumes what
// pack_spans.h states about the counter. Growing goes on beside the search
// for a fixed share of its cost, so a counter that defeats the search costs
// at most 1 + kSearchShare times what growing alone does.
class EndSearch {
 public:
  EndSearch(const std::vector<char32_t>& points, const std::vector<Span>& units,
            const std::vector<int>& unit_tokens, std::size_t first, int budget,
            const SpanCounter& tokens_in)
      : points_(points),
        units_(units),
        unit_tokens_(unit_tokens),
        first_(first),
        budget_(budget),
        tokens_in_(tokens_in),
        grown_(first),
        grown_tokens_(unit_tokens[first]) {}

  // Grows the piece to its end, which is right for any counter.
  std::size_t grow_to_the_end() {
    while (grow()) {
    }
    return grown_;
  }

  std::size_t last_that_fits() {
    const std::size_t start = guess();
    if (start - first_ < kGrownUnits) {
      // Twice as many, in case the units count for less together than alone.
      while (grown_ - first_ < 2 * kGrownUnits) {
        if (!grow()) return grown_;
      }
    }
    if (!search(start)) return grown_;
    return strips_whitespace() ? grow_to_the_end() : fits_;
  }

 private:
  Span span(std::size_t from, std::size_t last) const {
    return {units_[from].begin, units_[last].end};
  }

  // Adds one unit to the grown piece. False when it has reached its end.
  bool grow() {
    if (grown_ + 1 == units_.size()) return false;
    const Span next = span(first_, grown_ + 1);
    grown_cost_ += next.size();
    const int tokens = tokens_in_(next);
    if (tokens > budget_) return false;
    ++grown_;
    grown_tokens_ = tokens;
    return true;
  }

  // Counts the units from `from` to `last` for the search, after growing far
  // enough to pay for it. False when growing has found the end.
  bool count(std::size_t from, std::size_t last, int* tokens) {
    const Span wanted = span(from, last);
    searched_cost_ += wanted.size();
    while (searched_cost_ > kSearchShare * grown_cost_) {
      if (!grow()) return false;
    }
    *tokens = tokens_in_(wanted);
    return true;
  }

  // The unit where the counts of the units alone add up to the budget, at
  // most `budget` units on, which only units without tokens reach.
  std::size_t guess() const {
    const std::size_t end =
        std::min(units_.size(), first_ + 1 + static_cast<std::size_t>(budget_));
    std::size_t last = first_;
    long total = unit_tokens_[first_];
    while (last + 1 < end && total + unit_tokens_[last + 1] <= budget_) {
      total += unit_tokens_[++last];
    }
    return last;
  }

  // Sets fits_ to the end of the piece. False when growing found it first.
  bool search(std::size_t start) {
    fits_ = grown_;
    fits_tokens_ = grown_tokens_;
    over_ = units_.size();
    return bracket(start) && prove();
  }

  // Counts the piece that ends at `last` and moves fits_ or over_ there.
  bool probe(std::size_t last) {
    int tokens = 0;
    if (!count(first_, last, &tokens)) return false;
    if (tokens > budget_) {
      over_ = last;
    } else {
      fits_ = last;
      fits_tokens_ = tokens;
    }
    return true;
  }

  // Moves fits_ and over_ next to each other: doubling away from `start`,
  // then bisecting.
  bool bracket(std::size_t start) {
    if (start > fits_ && !probe(start)) return false;
    const bool up = start <= fits_;
    for (std::size_t step = 1; over_ - fits_ > 1; step *= 2) {
      const std::size_t next = up ? std::min(over_ - 1, fits_ + step)
                                  : over_ - std::min(step, over_ - fits_ - 1);
      if (!probe(next)) return false;
      if ((fits_ == next) != up) break;
    }
    while (over_ - fits_ > 1) {
      if (!probe(fits_ + (over_ - fits_) / 2)) return false;
    }
    return true;
  }

  // Walks back from fits_ to the grown piece. A piece that leaves n * 8
  // tokens of the budget proves that those up to n units shorter fit, so the
  // steps get longer as the count gets smaller. A piece found over the budget
  // on the way moves the end before it.
  bool prove() {
    std::size_t last = fits_;
    int tokens = fits_tokens_;
    while (last > grown_) {
      if (!skip_units_without_tokens(&last)) return false;
      if (tokens > budget_) fits_ = std::max(grown_, last - 1);
      const std::size_t proven =
          tokens > budget_ ? 0 : static_cast<std::size_t>((budget_ - tokens) / kCountDip);
      if (last <= grown_ + proven + 1) break;
      last -= proven + 1;
      if (!count(first_, last, &tokens)) return false;
    }
    return true;
  }

  // Moves `last` back over a run of units that count as nothing, each alone
  // and all together: the count is taken to be the same without them, and
  // without any part of them (pack_spans.h).
  bool skip_units_without_tokens(std::size_t* last) {
    std::size_t before = *last;
    while (before > grown_ && unit_tokens_[before] == 0) --before;
    if (*last - before < 2) return true;
    int tokens = 0;
    if (!count(before + 1, *last, &tokens)) return false;
    if (tokens == 0) *last = before;
    return true;
  }

  // True when a unit of the found piece takes back more tokens than the proof
  // allows for that the whitespace at the end of the unit before it counts
  // for. A special token that strips the whitespace on its left does that
  // ([MASK] in ModernBERT). When the piece should have ended sooner, such a
  // unit is among those after the first that does not fit.
  bool strips_whitespace() const {
    // A shorter run has at most kCountDip bytes of UTF-8, so no more tokens.
    constexpr std::size_t kCheckedRun = kCountDip / 3 + 1;
    // The whole piece can fall a little further than two of its units.
    constexpr int kAllowedFall = kCountDip / 2;
    for (std::size_t unit = grown_ + 1; unit < fits_; ++unit) {
      if (unit_tokens_[unit] <= kAllowedFall) continue;
      std::size_t text_end = units_[unit].end;
      while (text_end > units_[unit].begin && is_wordish_whitespace(points_[text_end - 1])) {
        --text_end;
      }
      if (units_[unit].end - text_end < kCheckedRun) continue;
      if (tokens_in_(span(unit, unit + 1)) < unit_tokens_[unit] - kAllowedFall) return true;
    }
    return false;
  }

  const std::vector<char32_t>& points_;
  const std::vector<Span>& units_;
  const std::vector<int>& unit_tokens_;
  std::size_t first_;
  int budget_;
  const SpanCounter& tokens_in_;

  // Every piece that ends at or before grown_ is known to fit.
  std::size_t grown_;
  int grown_tokens_;
  std::size_t grown_cost_ = 0;
  std::size_t searched_cost_ = 0;

  std::size_t fits_ = 0;
  int fits_tokens_ = 0;
  std::size_t over_ = 0;
};

// True for the separators a BERT normalizer deletes rather than turning into
// a space: the control characters other than tab, newline and return.
bool is_deleted_separator(char32_t point) {
  if (point == U'\t' || point == U'\n' || point == U'\r') return false;
  return point < 0x20 || point == 0x7F || point == 0x85;
}

// True when nothing but deleted separators stands between two words. Such a
// tokenizer reads them as one word, and a word over its length limit as one
// unknown token, so one more unit can lower a count by far more than
// kCountDip.
bool joins_words(const std::vector<char32_t>& points) {
  for (std::size_t index = 0; index < points.size(); ++index) {
    if (index == 0 || is_wordish_whitespace(points[index - 1]) ||
        !is_wordish_whitespace(points[index])) {
      continue;
    }
    // A run of separators after a word.
    while (index < points.size() && is_deleted_separator(points[index])) ++index;
    if (index < points.size() && !is_wordish_whitespace(points[index])) return true;
  }
  return false;
}

// Packs consecutive units, each of which fits the budget on its own.
class UnitPacker {
 public:
  // `grow` packs without the search, for a text it is not right for.
  UnitPacker(const std::vector<char32_t>& points, int budget, const SpanCounter& tokens_in,
             bool grow, std::vector<Span>* pieces)
      : points_(points), budget_(budget), tokens_in_(tokens_in), grow_(grow), pieces_(*pieces) {}

  // `tokens` is the count of the unit alone.
  void add(const Span& unit, int tokens) {
    units_.push_back(unit);
    unit_tokens_.push_back(tokens);
  }

  // Emits the pieces of the units added so far. The next unit starts a piece.
  void drain() {
    for (std::size_t first = 0; first < units_.size();) {
      EndSearch end(points_, units_, unit_tokens_, first, budget_, tokens_in_);
      const std::size_t last = grow_ ? end.grow_to_the_end() : end.last_that_fits();
      const Span piece = trim({units_[first].begin, units_[last].end});
      if (!piece.empty()) pieces_.push_back(piece);
      first = last + 1;
    }
    units_.clear();
    unit_tokens_.clear();
  }

 private:
  Span trim(Span span) const {
    while (span.begin < span.end && is_wordish_whitespace(points_[span.begin])) ++span.begin;
    while (span.end > span.begin && is_wordish_whitespace(points_[span.end - 1])) --span.end;
    return span;
  }

  const std::vector<char32_t>& points_;
  int budget_;
  const SpanCounter& tokens_in_;
  bool grow_;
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
  // wordish/1 counts a word the same whatever stands beside it.
  const bool grow = !codepoint_bounded && joins_words(points);
  UnitPacker packer(points, budget, tokens_in, grow, &pieces);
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
