// Packing for the hybrid split (src/chunking/pack_spans.h): the pieces are
// the ones a packer that grows a piece one unit at a time gives, also for a
// counter that falls a little as a unit is added, and neither the packing nor
// the split around it costs the square of the text. Cost is counted in code
// points handed to the counter, or in bytes allocated, which hold every
// string handed to the tokenizer and every copy of a chunk, so no case times
// anything.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../src/chunking/chunker.h"
#include "../src/chunking/pack_spans.h"
#include "../src/chunking/sentence_rules.h"
#include "../src/chunking/token_counter.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "support/check.h"

namespace {
std::size_t allocated_bytes = 0;
}

// Never inlined: GCC would otherwise see free() take what operator new gave.
[[gnu::noinline]] void* operator new(std::size_t size) {
  allocated_bytes += size;
  if (void* block = std::malloc(size == 0 ? 1 : size)) return block;
  throw std::bad_alloc();
}
[[gnu::noinline]] void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  allocated_bytes += size;
  return std::malloc(size == 0 ? 1 : size);
}
[[gnu::noinline]] void* operator new(std::size_t size, std::align_val_t alignment) {
  allocated_bytes += size;
  const auto step = static_cast<std::size_t>(alignment);
  // aligned_alloc takes a multiple of the alignment.
  const std::size_t whole = (std::max<std::size_t>(size, 1) + step - 1) / step * step;
  if (void* block = std::aligned_alloc(step, whole)) return block;
  throw std::bad_alloc();
}
[[gnu::noinline]] void* operator new(std::size_t size, std::align_val_t alignment,
                                     const std::nothrow_t&) noexcept {
  try {
    return operator new(size, alignment);
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}
[[gnu::noinline]] void operator delete(void* block, std::align_val_t) noexcept {
  std::free(block);
}
[[gnu::noinline]] void operator delete(void* block, std::size_t, std::align_val_t) noexcept {
  std::free(block);
}
[[gnu::noinline]] void operator delete(void* block, std::align_val_t,
                                       const std::nothrow_t&) noexcept {
  std::free(block);
}
[[gnu::noinline]] void operator delete(void* block, const std::nothrow_t&) noexcept {
  std::free(block);
}
[[gnu::noinline]] void operator delete(void* block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete(void* block, std::size_t) noexcept { std::free(block); }

namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using grparse::chunking::is_wordish_whitespace;
using grparse::chunking::pack_spans;
using grparse::chunking::Span;
using grparse::chunking::SpanCounter;
using grparse::chunking::split_sentences;
using grparse::chunking::TokenCounter;
using grparse_test::require;

std::string tiny_tokenizer() {
  const char* data = std::getenv("GRPARSE_TEST_DATA_DIR");
  require(data != nullptr, "GRPARSE_TEST_DATA_DIR must point at tests/data");
  return std::string(data) + "/chunk_tokenizer_tiny.json";
}

// The reference: one count of the whole piece for every unit added.
std::vector<Span> pack_one_unit_at_a_time(const std::vector<char32_t>& points, int budget,
                                          const SpanCounter& tokens_in, bool codepoint_bounded) {
  const auto trim = [&points](Span span) {
    while (span.begin < span.end && is_wordish_whitespace(points[span.begin])) ++span.begin;
    while (span.end > span.begin && is_wordish_whitespace(points[span.end - 1])) --span.end;
    return span;
  };

  std::vector<Span> pieces;
  const auto flush = [&pieces, &trim](std::optional<Span>& pending) {
    if (!pending.has_value()) return;
    const Span span = trim(*pending);
    if (!span.empty()) pieces.push_back(span);
    pending.reset();
  };

  std::optional<Span> pending;
  for (const Span& sentence : split_sentences(points)) {
    if (tokens_in(sentence) <= budget) {
      if (!pending.has_value()) {
        pending = sentence;
        continue;
      }
      const Span candidate{pending->begin, sentence.end};
      if (tokens_in(candidate) <= budget) {
        pending = candidate;
        continue;
      }
      flush(pending);
      pending = sentence;
      continue;
    }
    // The sentence alone is over budget: fall to words, and to a hard cut
    // for a word that is still over budget on its own.
    flush(pending);
    std::size_t index = sentence.begin;
    while (index < sentence.end) {
      while (index < sentence.end && is_wordish_whitespace(points[index])) ++index;
      if (index >= sentence.end) break;
      std::size_t word_end = index;
      while (word_end < sentence.end && !is_wordish_whitespace(points[word_end])) ++word_end;
      const Span word{index, word_end};
      index = word_end;
      if (tokens_in(word) > budget) {
        flush(pending);
        if (codepoint_bounded) {
          for (std::size_t cut = word.begin; cut < word.end;
               cut += static_cast<std::size_t>(budget)) {
            pieces.push_back({cut, std::min(word.end, cut + static_cast<std::size_t>(budget))});
          }
        } else {
          // Measured cut: O(log P) counts of at most 2P code points per piece
          // of P, so a long unbroken run (a data URI, a minified blob) costs
          // about its own length times log P rather than its square.
          std::size_t cut = word.begin;
          while (cut < word.end) {
            std::size_t fits = cut + 1;
            std::size_t over = word.end + 1;
            for (std::size_t step = 1; fits < word.end; step *= 2) {
              const std::size_t probe = std::min(word.end, fits + step);
              if (tokens_in(Span{cut, probe}) > budget) {
                over = probe;
                break;
              }
              fits = probe;
            }
            while (over <= word.end && over - fits > 1) {
              const std::size_t middle = fits + (over - fits) / 2;
              if (tokens_in(Span{cut, middle}) <= budget) {
                fits = middle;
              } else {
                over = middle;
              }
            }
            pieces.push_back({cut, fits});
            cut = fits;
          }
        }
        continue;
      }
      if (!pending.has_value()) {
        pending = word;
        continue;
      }
      const Span candidate{pending->begin, word.end};
      if (tokens_in(candidate) <= budget) {
        pending = candidate;
        continue;
      }
      flush(pending);
      pending = word;
    }
  }
  flush(pending);
  return pieces;
}

// A fixed pseudo-random sequence.
class Sequence {
 public:
  explicit Sequence(std::uint64_t seed) : state_(seed) {}
  std::size_t below(std::size_t limit) {
    state_ = state_ * 6364136223846793005ULL + 1442695040888963407ULL;
    return static_cast<std::size_t>(state_ >> 33U) % limit;
  }

 private:
  std::uint64_t state_;
};

std::string repeated(std::string_view part, std::size_t times) {
  std::string out;
  for (std::size_t i = 0; i < times; ++i) out += part;
  return out;
}

// Short and long sentences, unbroken runs, CJK, table text and odd spacing,
// in an order the seed picks.
std::string mixed_text(std::uint64_t seed) {
  Sequence next(seed);
  const std::vector<std::string> parts = {
      "hello world. ",
      "abc! ",
      "Is it so?) ",
      repeated("hello abc world ", 40) + "end. ",
      repeated("abc,", 60) + " ",
      repeated("\u4e16\u754c", 30) + "\u3002 ",
      "\u4e16\u754c. ",
      "a | b | c\n",
      "row 1, amount = 12.50. row 2, amount = 7\n",
      "\t \u00a0 ",
      "...  ",
      "\n\n",
      "https://example.com/a/b/c?d=" + repeated("0f", 50) + " ",
      "caf\u00e9 na\u00efve \U0001F600 ",
      "x",
  };
  std::string text;
  const std::size_t count = 5 + next.below(40);
  for (std::size_t i = 0; i < count; ++i) text += parts[next.below(parts.size())];
  return text;
}

void require_same_pieces(const std::string& text, int budget, const SpanCounter& tokens_in,
                         bool codepoint_bounded, const std::vector<char32_t>& points,
                         std::string_view counter_name) {
  const auto expected = pack_one_unit_at_a_time(points, budget, tokens_in, codepoint_bounded);
  const auto actual = pack_spans(points, budget, tokens_in, codepoint_bounded);
  const auto same = [](const Span& a, const Span& b) {
    return a.begin == b.begin && a.end == b.end;
  };
  require(std::ranges::equal(expected, actual, same),
          std::format("{} at budget {}: {} pieces where {} are expected, over {:?}", counter_name,
                      budget, actual.size(), expected.size(), text));
}

void verify_pieces_are_those_of_growing_unit_by_unit() {
  const TokenCounter wordish;
  TokenCounter hf;
  require(TokenCounter::huggingface(tiny_tokenizer(), &hf).ok(), "the fixture tokenizer loads");
  for (std::uint64_t seed = 1; seed <= 25; ++seed) {
    const std::string text = mixed_text(seed);
    const std::vector<char32_t> points = grparse::chunking::decode_utf8(text);
    for (const TokenCounter* counter : {&wordish, static_cast<const TokenCounter*>(&hf)}) {
      const SpanCounter tokens_in = [&](const Span& span) {
        return counter->count(points.data() + span.begin, points.data() + span.end);
      };
      for (const int budget : {1, 3, 16, 64, 200}) {
        require_same_pieces(text, budget, tokens_in, counter->codepoint_bounded(), points,
                            counter->rules());
      }
    }
  }
}

// A counter that gives back up to five tokens when a span ends at some
// words, so a longer piece can fit where a shorter one does not. The piece
// still ends before the first unit that does not fit.
void verify_a_count_that_falls_does_not_move_a_cut() {
  for (std::uint64_t seed = 1; seed <= 25; ++seed) {
    const std::string text = mixed_text(seed) + repeated("hello world abc ", 60);
    const std::vector<char32_t> points = grparse::chunking::decode_utf8(text);
    const TokenCounter wordish;
    const SpanCounter tokens_in = [&](const Span& span) {
      const int plain = wordish.count(points.data() + span.begin, points.data() + span.end);
      const int back = static_cast<int>((span.end * 2654435761U + seed) % 6U);
      return std::max(1, plain - back);
    };
    for (const int budget : {4, 20, 64, 200}) {
      require_same_pieces(text, budget, tokens_in, false, points, "a falling count");
    }
  }
}

// A count that stays at the budget over many units hides one early unit that
// does not fit, however far back it is.
void verify_an_early_unit_over_budget_ends_the_piece() {
  constexpr int kBudget = 64;
  const std::string text = repeated("a. ", 100);
  const std::vector<char32_t> points = grparse::chunking::decode_utf8(text);
  const SpanCounter tokens_in = [](const Span& span) {
    const int units = static_cast<int>(span.size() / 3);
    if (units < 10) return units;
    return units == 10 || units == 65 ? kBudget + 1 : kBudget;
  };
  require_same_pieces(text, kBudget, tokens_in, false, points, "a flat count");
}

// "a. " once for each count after the first: `counts[n]` is the count of n
// units from the start of a piece.
void require_same_pieces_for_counts(const std::vector<int>& counts, int budget,
                                    std::string_view counter_name) {
  const std::string text = repeated("a. ", counts.size() - 1);
  const std::vector<char32_t> points = grparse::chunking::decode_utf8(text);
  const SpanCounter tokens_in = [&counts](const Span& span) { return counts[span.size() / 3]; };
  require_same_pieces(text, budget, tokens_in, false, points, counter_name);
}

// The counts 0 to `units`, then `rest`. A piece of few units is grown one by
// one, so a case for the search needs a long start that fits.
std::vector<int> after_units_of_one_token(int units, const std::vector<int>& rest) {
  std::vector<int> counts;
  for (int unit = 0; unit <= units; ++unit) counts.push_back(unit);
  counts.insert(counts.end(), rest.begin(), rest.end());
  return counts;
}

// Falls of up to eight tokens each add up: a prefix far under the budget can
// follow one that is over it.
void verify_falls_that_add_up_do_not_move_a_cut() {
  require_same_pieces_for_counts({0, 7, 14, 18, 24, 16, 17, 14, 7, 5}, 19, "falls that add up");
  require_same_pieces_for_counts(
      after_units_of_one_token(50, {58, 66, 58, 51, 43, 36, 28, 21, 13, 5}), 60,
      "falls that add up in a long piece");
  for (std::uint64_t seed = 1; seed <= 5000; ++seed) {
    Sequence next(seed);
    std::vector<int> counts = {0, 1};
    const std::size_t units = 2 + next.below(120);
    // Some counters mostly rise, some mostly fall.
    const std::size_t steps = 9 + next.below(12);
    while (counts.size() <= units) {
      counts.push_back(std::max(1, counts.back() + static_cast<int>(next.below(steps)) - 8));
    }
    require_same_pieces_for_counts(counts, 5 + static_cast<int>(next.below(120)),
                                   "random falls that add up");
  }
}

// A unit that counts as nothing alone can count next to others.
void verify_a_unit_without_tokens_alone_can_count_in_a_piece() {
  require_same_pieces_for_counts({0, 0, 11, 9}, 10, "a unit without tokens alone");
  // Two or more units count one less than there are, the 42nd takes the piece
  // over the budget, and the count then stays below it.
  std::vector<int> counts = {0};
  for (int units = 1; units <= 42; ++units) counts.push_back(units - 1);
  counts.resize(90, 37);
  require_same_pieces_for_counts(counts, 40, "many units without tokens alone");

  // One such unit at the cut: "z." counts as nothing alone, but takes the
  // piece over the budget, and the unit after it brings the count back.
  const std::string text = repeated("a. ", 50) + "z. " + repeated("b. ", 3) + repeated("a. ", 50);
  const std::vector<char32_t> points = grparse::chunking::decode_utf8(text);
  const SpanCounter tokens_in = [&points](const Span& span) {
    int tokens = 0;
    for (std::size_t index = span.begin; index < span.end; ++index) {
      if (points[index] == U'a') ++tokens;
      if (points[index] == U'z' && tokens > 0) tokens += 5;
      if (points[index] == U'b' && tokens > 3) tokens -= 2;
    }
    return std::max(tokens, points[span.begin] == U'z' ? 0 : 1);
  };
  require_same_pieces(text, 53, tokens_in, false, points, "one unit without tokens at the cut");
}

// A BERT tokenizer deletes control characters, so words that only those
// separate count as one word, and a word over 100 characters as one unknown
// token: the count can fall by dozens at once.
void verify_words_joined_by_control_characters_do_not_move_a_cut() {
  // One separator a text: any that joins words has the whole text grown.
  const std::vector<std::string> separators = {
      "\x01", "\x02\x02", "\x0B",   "\x0C",       "\x1C", "\x1F",
      "\x7F", "\u0085",   "\x7F\u0085", "\x0C\n", "\t"};
  for (std::uint64_t seed = 1; seed <= 600; ++seed) {
    Sequence next(seed);
    const std::string& separator = separators[seed % separators.size()];
    std::string text;
    // Runs of joined words that pass 100 characters, between plain words.
    while (text.size() < 1500) {
      const std::size_t words = 1 + next.below(60);
      const bool joined = next.below(2) == 0;
      for (std::size_t word = 0; word < words; ++word) {
        text += repeated("a", 1 + next.below(5)) + (joined ? separator : " ");
      }
    }
    const std::vector<char32_t> points = grparse::chunking::decode_utf8(text);
    const SpanCounter tokens_in = [&points](const Span& span) {
      int tokens = 0;
      std::size_t letters = 0;
      const auto end_word = [&tokens, &letters] {
        tokens += letters > 100 ? 1 : static_cast<int>((letters + 1) / 2);
        letters = 0;
      };
      for (std::size_t index = span.begin; index < span.end; ++index) {
        const char32_t point = points[index];
        if (point == U'a') {
          ++letters;
        } else if (point == U' ' || point == U'\n' || point == U'\t') {
          end_word();
        }
      }
      end_word();
      return tokens;
    };
    require_same_pieces(text, 60 + static_cast<int>(next.below(200)), tokens_in, false, points,
                        "words joined by control characters");
  }
}

// A special token can strip the whitespace before it, and so take back all
// the tokens a run of blank lines counted for, and a little more in a piece
// than next to one sentence.
void verify_a_token_that_strips_whitespace_does_not_move_a_cut() {
  struct Strip {
    std::string whitespace;
    int more_in_a_piece = 0;
  };
  std::vector<Strip> strips;
  for (const int more : {0, 4}) {
    // Three code points of whitespace can count for nine tokens.
    strips.push_back({repeated("\u3000", 3), more});
    for (std::size_t lines = 0; lines <= 20; ++lines) {
      strips.push_back({" " + repeated("\n", lines), more});
    }
  }
  // What follows M: sentences like those before it, or one that ends the piece.
  const std::vector<std::string> rests = {repeated("a a. ", 30), repeated("a ", 100) + ". "};
  for (std::size_t index = 0; index < strips.size() * rests.size(); ++index) {
    const Strip& strip = strips[index / rests.size()];
    for (std::size_t before = 34; before <= 64; ++before) {
      const std::string text = repeated("a a. ", before) + "a a." + strip.whitespace + "M a. " +
                               rests[index % rests.size()];
      const std::vector<char32_t> points = grparse::chunking::decode_utf8(text);
      // One token for a letter, for a full stop with a letter after it, and
      // for a newline unless M is what follows. A sentence counts less alone
      // than in a piece, so the search starts past the end and walks down.
      const SpanCounter tokens_in = [&points, &strip](const Span& span) {
        int tokens = 0;
        int stops = 0;
        int whitespace = 0;
        for (std::size_t at = span.begin; at < span.end; ++at) {
          const char32_t point = points[at];
          if (point == U'.') ++stops;
          if (point == U'\n') ++whitespace;
          if (point == U'\u3000') whitespace += 3;
          if (point != U'a' && point != U'M') continue;
          tokens += 1 + stops + (point == U'M' ? 0 : whitespace);
          if (point == U'M' && at - span.begin > 100) tokens -= strip.more_in_a_piece;
          stops = 0;
          whitespace = 0;
        }
        return tokens + whitespace;
      };
      require_same_pieces(text, 150, tokens_in, false, points, "a token that strips whitespace");
    }
  }
}

// The unit that strips the whitespace can stand two units after the end of
// the piece, where growing beside the search has just got to.
void verify_a_strip_right_after_the_cut_is_seen() {
  const std::string text = repeated("a. ", 33) + "a." + repeated("\n", 24) + "M. " +
                           repeated("b. ", 21) + repeated("c. ", 8) + repeated("b. ", 30);
  const std::vector<char32_t> points = grparse::chunking::decode_utf8(text);
  // "a" counts more in a piece than alone, "c" only alone, and a newline
  // unless M follows.
  const SpanCounter tokens_in = [&points](const Span& span) {
    const bool alone = std::ranges::count(points.data() + span.begin,
                                          points.data() + span.end, U'.') == 1;
    int tokens = 0;
    int newlines = 0;
    for (std::size_t index = span.begin; index < span.end; ++index) {
      const char32_t point = points[index];
      if (point == U'\n') ++newlines;
      if (point == U'M') newlines = 0;
      if (point == U'a') tokens += alone ? 1 : 3;
      if (point == U'b' || (point == U'c' && alone)) ++tokens;
    }
    return tokens + newlines;
  };
  require_same_pieces(text, 125, tokens_in, false, points, "a strip right after the cut");
}

// Runs of units without tokens among others whose counts rise and fall.
void verify_runs_of_units_without_tokens_do_not_move_a_cut() {
  for (std::uint64_t seed = 1; seed <= 3000; ++seed) {
    Sequence next(seed);
    const std::size_t units = 40 + next.below(120);
    // What each unit adds to a count; one that adds nothing has no tokens.
    std::vector<int> added;
    while (added.size() < units) {
      const std::size_t run = 1 + next.below(12);
      const bool empty = next.below(3) == 0;
      for (std::size_t unit = 0; unit < run; ++unit) {
        added.push_back(empty ? 0 : static_cast<int>(next.below(12)) - 4);
      }
    }
    const std::string text = repeated("a. ", added.size());
    const std::vector<char32_t> points = grparse::chunking::decode_utf8(text);
    const SpanCounter tokens_in = [&added](const Span& span) {
      int tokens = 0;
      bool counts = false;
      for (std::size_t unit = span.begin / 3; unit < (span.end + 2) / 3; ++unit) {
        tokens += added[unit];
        counts = counts || added[unit] != 0;
      }
      return counts ? std::max(1, tokens) : 0;
    };
    require_same_pieces(text, 33 + static_cast<int>(next.below(60)), tokens_in, false, points,
                        "runs of units without tokens");
  }
}

// Whatever the counter does, finding the ends costs no more than a few times
// what growing the pieces unit by unit does.
void verify_no_counter_makes_the_search_cost_more_than_growing() {
  constexpr int kBudget = 64;
  const std::vector<char32_t> points = grparse::chunking::decode_utf8(repeated("a. ", 2000));
  // One early unit over the budget, then a count that stays at the budget;
  // `alone` is what a unit counts by itself.
  for (const int alone : {0, 1}) {
    std::size_t counted = 0;
    const SpanCounter tokens_in = [&counted, alone](const Span& span) {
      counted += span.size();
      const int units = static_cast<int>(span.size() / 3);
      if (units == 1) return alone;
      if (units < 10) return units;
      return units == 10 ? kBudget + 1 : kBudget;
    };
    const auto expected = pack_one_unit_at_a_time(points, kBudget, tokens_in, false);
    const std::size_t growing = std::exchange(counted, 0);
    const auto actual = pack_spans(points, kBudget, tokens_in, false);
    require(actual.size() == expected.size(),
            std::format("{} pieces where {} are expected", actual.size(), expected.size()));
    require(counted <= 5 * growing,
            std::format("{} code points counted where growing counts {}", counted, growing));
  }
}

// Growing is the cheapest way to pack pieces of a few units, so those must
// cost no more than it.
void verify_short_pieces_cost_no_more_than_growing() {
  const std::vector<char32_t> points = grparse::chunking::decode_utf8(repeated("a. ", 2000));
  std::size_t counted = 0;
  const SpanCounter tokens_in = [&counted](const Span& span) {
    counted += span.size();
    return static_cast<int>(span.size() / 3);
  };
  for (const int budget : {2, 8, 32}) {
    counted = 0;
    const auto expected = pack_one_unit_at_a_time(points, budget, tokens_in, false);
    const std::size_t growing = std::exchange(counted, 0);
    const auto actual = pack_spans(points, budget, tokens_in, false);
    require(actual.size() == expected.size(),
            std::format("{} pieces where {} are expected", actual.size(), expected.size()));
    require(counted <= growing,
            std::format("{} code points counted at budget {} where growing counts {}", counted,
                        budget, growing));
  }
}

// Blank lines make every sentence one that a token could strip whitespace
// from. Looking for such a token must not make short pieces cost more than
// growing, nor long ones cost what growing does.
void verify_blank_lines_do_not_make_packing_cost_more() {
  const std::vector<char32_t> points =
      grparse::chunking::decode_utf8(repeated("a a a a.\n\n\n\n\n", 2000));
  std::size_t counted = 0;
  const SpanCounter tokens_in = [&counted, &points](const Span& span) {
    counted += span.size();
    return static_cast<int>(std::ranges::count_if(
        points.data() + span.begin, points.data() + span.end,
        [](char32_t point) { return point == U'a' || point == U'\n'; }));
  };
  const auto costs = [&](int budget) {
    counted = 0;
    const auto expected = pack_one_unit_at_a_time(points, budget, tokens_in, false);
    const std::size_t growing = std::exchange(counted, 0);
    const auto actual = pack_spans(points, budget, tokens_in, false);
    require(actual.size() == expected.size(),
            std::format("{} pieces where {} are expected", actual.size(), expected.size()));
    return std::pair{counted, growing};
  };
  for (const int budget : {9, 18, 64, 256}) {
    const auto [packing, growing] = costs(budget);
    require(packing <= growing,
            std::format("{} code points counted at budget {} where growing counts {}", packing,
                        budget, growing));
  }
  const auto [packing, growing] = costs(4096);
  require(packing < growing / 8,
          std::format("{} code points counted for long pieces where growing counts {}", packing,
                      growing));
}

// Words that count as nothing (a tokenizer may drop them) all fit one piece,
// and finding its end must not recount it for each of them.
void verify_words_without_tokens_cost_no_more_than_others() {
  const std::vector<char32_t> points =
      grparse::chunking::decode_utf8("a a " + repeated("z ", 1000));
  std::size_t counted = 0;
  const SpanCounter tokens_in = [&](const Span& span) {
    counted += span.size();
    return static_cast<int>(
        std::ranges::count(points.data() + span.begin, points.data() + span.end, U'a'));
  };
  const auto pieces = pack_spans(points, 1, tokens_in, false);
  require(pieces.size() == 2, std::format("{} pieces where 2 are expected", pieces.size()));
  require(counted < 100 * points.size(),
          std::format("{} code points counted for a text of {}", counted, points.size()));
}

docv1::Document one_paragraph(const std::string& text) {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  auto* base = document.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->set_text(text);
  base->set_orig(text);
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->mutable_parent()->set_ref("#/body");
  document.mutable_body()->add_children()->set_ref("#/texts/0");
  return document;
}

// The bytes chunk_hybrid allocates for each byte of `text`.
double allocated_per_byte(const std::string& text, int max_tokens, std::string_view tokenizer) {
  const docv1::Document document = one_paragraph(text);
  parsev1::HybridChunkerOptions options;
  options.set_max_tokens(max_tokens);
  options.set_tokenizer(std::string(tokenizer));
  std::vector<parsev1::Chunk> chunks;
  const std::size_t before = allocated_bytes;
  const grpc::Status status =
      grparse::chunking::chunk_hybrid(document, {}, options, "d.txt", &chunks);
  const std::size_t used = allocated_bytes - before;
  require(status.ok(), "chunk_hybrid failed: " + status.error_message());
  require(chunks.size() > 1, "the text is split");
  return static_cast<double>(used) / static_cast<double>(text.size());
}

void verify_a_long_line_is_not_tokenized_once_for_each_word() {
  setenv("GRPARSE_CHUNK_TOKENIZER", tiny_tokenizer().c_str(), 1);
  // Growing the pieces word by word allocates about 470 times the text here,
  // the search about 110.
  const double cost = allocated_per_byte(repeated("hello world abc ", 1000), 512, "hf/1");
  require(cost < 160, std::format("a long line allocates {:.0f} times its length", cost));
}

void verify_the_parts_of_a_long_item_do_not_copy_its_text() {
  const double cost = allocated_per_byte(repeated("hello world abc ", 4000), 64, "wordish/1");
  require(cost < 80, std::format("a split item allocates {:.0f} times its length", cost));
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "chunk-pack-test", "pieces unchanged, cost linear in the text",
      {verify_pieces_are_those_of_growing_unit_by_unit,
       verify_a_count_that_falls_does_not_move_a_cut,
       verify_an_early_unit_over_budget_ends_the_piece,
       verify_falls_that_add_up_do_not_move_a_cut,
       verify_a_unit_without_tokens_alone_can_count_in_a_piece,
       verify_words_joined_by_control_characters_do_not_move_a_cut,
       verify_a_token_that_strips_whitespace_does_not_move_a_cut,
       verify_a_strip_right_after_the_cut_is_seen,
       verify_runs_of_units_without_tokens_do_not_move_a_cut,
       verify_no_counter_makes_the_search_cost_more_than_growing,
       verify_short_pieces_cost_no_more_than_growing,
       verify_blank_lines_do_not_make_packing_cost_more,
       verify_words_without_tokens_cost_no_more_than_others,
       verify_a_long_line_is_not_tokenized_once_for_each_word,
       verify_the_parts_of_a_long_item_do_not_copy_its_text});
}
