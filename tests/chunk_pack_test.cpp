// Packing for the hybrid split (src/chunking/pack_spans.h): the pieces are
// the ones a packer that grows a piece one unit at a time gives, also for a
// counter that falls a little as a unit is added, and neither the packing nor the split around it costs the square
// of the text. Cost is counted in bytes allocated, which hold every string
// handed to the tokenizer and every copy of a chunk, so no case times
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
  const double cost = allocated_per_byte(repeated("hello world abc ", 1000), 512, "hf/1");
  require(cost < 80, std::format("a long line allocates {:.0f} times its length", cost));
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
       verify_words_without_tokens_cost_no_more_than_others,
       verify_a_long_line_is_not_tokenized_once_for_each_word,
       verify_the_parts_of_a_long_item_do_not_copy_its_text});
}
