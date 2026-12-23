// Repair 2: hyphenation.

#include "grparse/document_repair.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "repair_items.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

using namespace repair;

namespace {

constexpr std::string_view kSoftHyphen = "\xC2\xAD";

// The prefixes that stay hyphenated when a line break falls on their
// hyphen. Some only when a vowel follows: "re-enter" and "co-operate" keep
// the hyphen, "re-\nmain" and "co-\nlumn" do not.
struct HyphenatedPrefix {
  std::string_view prefix;
  bool only_before_vowel;
};

constexpr std::array<HyphenatedPrefix, 7> kHyphenatedPrefixes = {{
    {"self", false},
    {"well", false},
    {"non", false},
    {"pre", true},
    {"post", true},
    {"co", true},
    {"re", true},
}};

bool starts_with_vowel(std::string_view word) {
  return !word.empty() && std::string_view("aeiou").contains(ascii_lower(word.front()));
}

bool is_known_compound(std::string_view head, std::string_view tail) {
  std::string folded(head);
  std::ranges::transform(folded, folded.begin(), ascii_lower);
  return std::ranges::any_of(kHyphenatedPrefixes, [&](const HyphenatedPrefix& entry) {
    return folded == entry.prefix && (!entry.only_before_vowel || starts_with_vowel(tail));
  });
}

// The line break a hyphen may be followed by: a newline (either flavour),
// or, when `space_is_break`, the single space a line join left behind.
// Zero when none.
size_t break_after(std::string_view text, size_t position, bool space_is_break) {
  if (position >= text.size()) return 0;
  if (text[position] == '\n' || (space_is_break && text[position] == ' ')) return 1;
  if (text[position] == '\r' && position + 1 < text.size() && text[position + 1] == '\n') return 2;
  return 0;
}

// The run of non-space characters that starts `text`.
std::string_view first_token(std::string_view text) {
  size_t end = 0;
  while (end < text.size() && !is_ascii_space(text[end])) ++end;
  return text.substr(0, end);
}

// The tail's first token must be a word: two letters or more, letters only
// up to any trailing punctuation. A lone letter ("t" from a subscript line
// folded into the paragraph) or a token with a digit or symbol in it
// ("x2", "t-1") is not the rest of a hyphenated word.
constexpr size_t kMinimumTailWord = 2;
constexpr std::string_view kTokenPunctuation = ".,;:!?)]}'\"";

bool tail_token_is_word(std::string_view after_break) {
  std::string_view token = first_token(after_break);
  while (!token.empty() && kTokenPunctuation.contains(token.back())) token.remove_suffix(1);
  return token.size() >= kMinimumTailWord && std::ranges::all_of(token, is_ascii_alpha);
}

// A suspended hyphen ("short- and long-term", "pre- or post-war", "Vor- und
// Nachteile") is not a broken word: the tail token is a conjunction and the
// word after it finishes the pair, hyphenated itself or, after a German
// conjunction, a capitalized noun. A word split whose second half happens
// to spell a conjunction ("tick-\net office", "thous-\nand people") has
// neither and rejoins.
struct SuspendingConjunction {
  std::string_view word;
  bool german = false;
};

constexpr std::array<SuspendingConjunction, 9> kSuspendingConjunctions = {{
    {"and"}, {"or"}, {"nor"}, {"to"}, {"et"}, {"ou"},
    {"und", true}, {"oder", true}, {"bis", true},
}};

}  // namespace

bool repair::suspended_hyphen(std::string_view after_break) {
  const std::string_view token = first_token(after_break);
  std::string folded(token);
  std::ranges::transform(folded, folded.begin(), ascii_lower);
  const auto conjunction =
      std::ranges::find(kSuspendingConjunctions, folded, &SuspendingConjunction::word);
  if (conjunction == kSuspendingConjunctions.end()) return false;
  const std::string_view next = first_token(trim_left(after_break.substr(token.size())));
  if (next.empty()) return false;
  if (next.find('-', 1) != std::string_view::npos) return true;
  return conjunction->german && std::isupper(static_cast<unsigned char>(next.front())) != 0;
}

namespace {

// Code-point positions of byte offsets that only ever move forward: each
// byte is counted once however many positions are asked for.
class CodePointCursor {
 public:
  explicit CodePointCursor(std::string_view text) : text_(text) {}

  size_t at(size_t byte) {
    for (; byte_ < byte && byte_ < text_.size(); ++byte_) {
      if ((static_cast<unsigned char>(text_[byte_]) & 0xC0U) != 0x80U) ++code_points_;
    }
    return code_points_;
  }

 private:
  std::string_view text_;
  size_t byte_ = 0;
  size_t code_points_ = 0;
};

// Moves code-point positions of the original text past every removed run
// before them; a position inside a run lands where the run was. The runs
// are in order and disjoint, so a prefix sum of their lengths and a binary
// search place each position in O(log runs).
class PositionRemap {
 public:
  explicit PositionRemap(const std::vector<RemovedRun>& removed) : removed_(removed) {
    removed_before_.reserve(removed.size());
    int64_t total = 0;
    for (const RemovedRun& run : removed) {
      removed_before_.push_back(total);
      total += static_cast<int64_t>(run.end - run.start);
    }
  }

  int32_t operator()(int32_t position) const {
    const auto next = std::ranges::lower_bound(
        removed_, static_cast<int64_t>(position), {},
        [](const RemovedRun& run) { return static_cast<int64_t>(run.start); });
    if (next == removed_.begin()) return position;
    const auto index = static_cast<size_t>(std::distance(removed_.begin(), next) - 1);
    const RemovedRun& run = removed_[index];
    const int64_t shift = removed_before_[index] +
                          std::min<int64_t>(position, static_cast<int64_t>(run.end)) -
                          static_cast<int64_t>(run.start);
    return static_cast<int32_t>(position - shift);
  }

 private:
  const std::vector<RemovedRun>& removed_;
  std::vector<int64_t> removed_before_;
};

bool from_collectors(const docv1::TextItemBase& base, const std::vector<std::string>& collectors) {
  if (base.source().empty()) return false;
  return std::ranges::all_of(base.source(), [&collectors](const docv1::SourceType& source) {
    return source.has_collector() &&
           std::ranges::find(collectors, source.collector().collector()) != collectors.end();
  });
}

}  // namespace

std::string join_hyphenated_fragments(std::string_view head, std::string_view tail) {
  std::string joined(head);
  if (is_known_compound(head, tail)) joined.push_back('-');
  joined += tail;
  return joined;
}

std::string rejoin_hyphenated_words(std::string_view text, HyphenationCounts* counts,
                                    bool space_is_break, std::vector<RemovedRun>* removed) {
  std::string out;
  out.reserve(text.size());
  // Removed runs are recorded in code points as they happen; they only
  // move forward, so one cursor counts the text once.
  CodePointCursor code_points(text);
  const auto record = [&](size_t first, size_t last) {
    if (removed != nullptr) removed->push_back({code_points.at(first), code_points.at(last)});
  };
  size_t i = 0;
  while (i < text.size()) {
    const bool soft = text.substr(i).starts_with(kSoftHyphen);
    const bool hard = text[i] == '-';
    if (!soft && !hard) {
      out.push_back(text[i++]);
      continue;
    }
    const size_t after = i + (soft ? kSoftHyphen.size() : 1);
    const size_t gap = break_after(text, after, space_is_break);
    const std::string_view tail = leading_word(text.substr(after + gap));
    if (soft) {
      // A discretionary hyphen is never text: it goes, and the break it
      // sat on goes with it when a word continues past it.
      if (counts != nullptr) ++counts->soft_hyphens_removed;
      const size_t next = tail.empty() ? after : after + gap;
      record(i, next);
      i = next;
      continue;
    }
    const std::string_view head = trailing_word(out);
    const bool joinable = gap > 0 && !head.empty() && !tail.empty() &&
                          is_ascii_lower(head.back()) && is_ascii_lower(tail.front()) &&
                          tail_token_is_word(text.substr(after + gap)) &&
                          !suspended_hyphen(text.substr(after + gap));
    if (!joinable) {
      out.push_back('-');
      ++i;
      continue;
    }
    const std::string head_word(head);
    const std::string joined = join_hyphenated_fragments(head_word, tail);
    // A known compound keeps its hyphen and loses only the break.
    record(joined.size() > head_word.size() + tail.size() ? after : i, after + gap);
    out.erase(out.size() - head_word.size());
    out += joined;
    i = after + gap + tail.size();
    if (counts != nullptr) ++counts->rejoined;
  }
  return out;
}

HyphenationCounts rejoin_hyphenation(docv1::Document* document,
                                     const std::vector<std::string>& line_joined_collectors) {
  HyphenationCounts counts;
  for (auto& item : *document->mutable_texts()) {
    if (!is_prose(item)) continue;
    auto* base = item.mutable_text()->mutable_base();
    if (base->text().find('-') == std::string::npos &&
        base->text().find(kSoftHyphen) == std::string::npos) {
      continue;
    }
    HyphenationCounts before = counts;
    std::vector<RemovedRun> removed;
    std::string repaired = rejoin_hyphenated_words(
        base->text(), &counts, from_collectors(*base, line_joined_collectors), &removed);
    if (counts.rejoined == before.rejoined &&
        counts.soft_hyphens_removed == before.soft_hyphens_removed) {
      continue;
    }
    base->set_text(std::move(repaired));
    // Spans and charspans count code points of the text; they follow it
    // past every run the rejoin removed.
    const PositionRemap remap(removed);
    for (auto& span : *base->mutable_spans()) {
      auto* range = span.mutable_range();
      range->set_start(remap(range->start()));
      range->set_end(remap(range->end()));
    }
    for (auto& entry : *base->mutable_prov()) {
      if (!entry.has_charspan()) continue;
      auto* charspan = entry.mutable_charspan();
      charspan->set_start(remap(charspan->start()));
      charspan->set_end(remap(charspan->end()));
    }
  }
  return counts;
}

}  // namespace grparse
