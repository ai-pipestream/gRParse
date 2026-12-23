// What a heading's own text says of its level: the numbering it opens with,
// a section word, or that it is a sentence and no heading.

#include "grparse/heading_hierarchy.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../heading_numbering_lexicon.h"
#include "heading_common.h"
#include "heading_numbering.h"

namespace grparse {

namespace parsev1 = ai::pipestream::parse::v1;

using namespace headings;

namespace {

bool is_digit(char c) { return c >= '0' && c <= '9'; }

bool has_letter(std::string_view text) { return std::ranges::any_of(text, is_letter); }

int word_count(std::string_view text) {
  int words = 0;
  bool in_word = false;
  for (const char c : text) {
    if (!is_space(c) && !in_word) ++words;
    in_word = !is_space(c);
  }
  return words;
}

// The first numbering group of a heading; longer runs are years or ids.
constexpr size_t kMaximumNumberDigits = 3;
constexpr int kMaximumRomanValue = 40;

// A letter or roman enumerator only numbers a short heading; "F. Scott
// Fitzgerald (1925). Public domain text ..." is an initial, not "F.".
constexpr int kMaximumEnumeratedHeadingWords = 8;

constexpr size_t kMaximumSectionWords = 3;
constexpr size_t kMinimumSectionLetters = 4;

// A "heading" longer than this is a paragraph.
constexpr int kMaximumHeadingWords = 30;
constexpr std::string_view kSentenceEnd = ".!?,;";
constexpr std::string_view kOpeningQuotes[] = {"\"", "'", "\xE2\x80\x9C", "\xE2\x80\x98",
                                                "\xC2\xAB"};
constexpr std::string_view kClosingQuotes[] = {"\"", "'", "\xE2\x80\x9D", "\xE2\x80\x99",
                                                "\xC2\xBB"};

// The number of ".digits" groups following a first numbering group,
// advancing `text` past them.
int take_dotted_groups(std::string_view* text) {
  int groups = 0;
  while (text->size() >= 2 && text->front() == '.' && is_digit((*text)[1])) {
    size_t end = 1;
    while (end < text->size() && is_digit((*text)[end])) ++end;
    text->remove_prefix(end);
    ++groups;
  }
  return groups;
}

// A closing mark ("." or ")") after a numbering, when present.
void take_closer(std::string_view* text) {
  if (!text->empty() && (text->front() == '.' || text->front() == ')')) text->remove_prefix(1);
}

// The numbering must be followed by whitespace and then some text with a
// letter in it; "3" alone or "3 4" is not a heading number.
bool followed_by_words(std::string_view rest) {
  if (rest.empty() || !is_space(rest.front())) return false;
  return has_letter(trim_left(rest));
}

std::optional<int> roman_value(std::string_view token) {
  if (token.empty() || token.size() > 6) return std::nullopt;
  const auto value_of = [](char c) {
    switch (c) {
      case 'I': return 1;
      case 'V': return 5;
      case 'X': return 10;
      case 'L': return 50;
      default: return 0;
    }
  };
  int total = 0;
  for (size_t i = 0; i < token.size(); ++i) {
    const int value = value_of(token[i]);
    if (value == 0) return std::nullopt;
    const int next = i + 1 < token.size() ? value_of(token[i + 1]) : 0;
    total += value < next ? -value : value;
  }
  return total;
}

// "1", "1.2", "1.2.3", with an optional closing mark.
std::optional<int> decimal_depth(std::string_view text) {
  size_t digits = 0;
  while (digits < text.size() && is_digit(text[digits])) ++digits;
  if (digits == 0 || digits > kMaximumNumberDigits) return std::nullopt;
  std::string_view rest = text.substr(digits);
  const int depth = 1 + take_dotted_groups(&rest);
  take_closer(&rest);
  return followed_by_words(rest) ? std::optional<int>(depth) : std::nullopt;
}

// "A", "A.", "A)", "A.1": one uppercase letter, never a word.
std::optional<int> letter_depth(std::string_view text) {
  if (text.size() < 2 || !is_upper(text.front())) return std::nullopt;
  std::string_view rest = text.substr(1);
  if (is_letter(rest.front())) return std::nullopt;
  const int depth = 1 + take_dotted_groups(&rest);
  const bool closed = !rest.empty() && (rest.front() == '.' || rest.front() == ')');
  take_closer(&rest);
  // A bare letter and a space ("A short heading") reads as a word; the
  // closing mark or a sub-number is what makes it numbering.
  if (!closed && depth == 1) return std::nullopt;
  return followed_by_words(rest) ? std::optional<int>(depth) : std::nullopt;
}

// "IV", "IV.", "IV)" followed by a capitalized word.
std::optional<int> roman_depth(std::string_view text) {
  size_t end = 0;
  while (end < text.size() && is_upper(text[end])) ++end;
  const auto value = roman_value(text.substr(0, end));
  if (!value.has_value() || *value <= 0 || *value > kMaximumRomanValue) return std::nullopt;
  std::string_view rest = text.substr(end);
  const int depth = 1 + take_dotted_groups(&rest);
  const bool closed = !rest.empty() && (rest.front() == '.' || rest.front() == ')');
  take_closer(&rest);
  if (!followed_by_words(rest)) return std::nullopt;
  if (closed || depth > 1) return depth;
  // "I INTRODUCTION" numbers; "I think" does not.
  return is_upper(trim_left(rest).front()) ? std::optional<int>(depth) : std::nullopt;
}

bool starts_with_word(std::string_view text, std::string_view word) {
  if (text.size() <= word.size()) return false;
  for (size_t i = 0; i < word.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(text[i])) != word[i]) return false;
  }
  return is_space(text[word.size()]) || text[word.size()] == ':';
}

// "Appendix A", "APPENDIX B.2", "Appendix: proofs": depth 1 plus the
// sub-groups.
std::optional<int> appendix_depth(std::string_view text) {
  if (!starts_with_word(text, "appendix")) return std::nullopt;
  std::string_view rest = text.substr(std::string_view("appendix").size());
  if (rest.starts_with(':')) rest.remove_prefix(1);
  rest = trim_left(rest);
  if (rest.empty()) return std::nullopt;
  if (is_upper(rest.front()) && (rest.size() == 1 || !is_letter(rest[1]))) {
    rest.remove_prefix(1);
  } else if (is_digit(rest.front())) {
    size_t digits = 0;
    while (digits < rest.size() && is_digit(rest[digits])) ++digits;
    rest.remove_prefix(digits);
  } else {
    // "Appendix" followed by words is a heading, at depth 1, without a
    // label to sub-number.
    return has_letter(rest) ? std::optional<int>(1) : std::nullopt;
  }
  const int depth = 1 + take_dotted_groups(&rest);
  take_closer(&rest);
  return rest.empty() || followed_by_words(rest) ? std::optional<int>(depth) : std::nullopt;
}

bool is_roman_lower(char c) {
  return c == 'i' || c == 'v' || c == 'x' || c == 'l';
}

// A bracketed or bare enumerator token at the start of `text`: "(a)",
// "a.", "a)", "IV.", "12.3". On a match `token` is the enumerator itself
// and `rest` what follows its closing mark.
struct Enumerator {
  std::string_view token;
  std::string_view rest;
  bool closed = false;
  bool bracketed = false;
};

std::optional<Enumerator> leading_enumerator(std::string_view text) {
  Enumerator found;
  if (text.starts_with('(')) {
    const size_t close = text.find(')');
    if (close == std::string_view::npos || close < 2 || close > 8) return std::nullopt;
    found.token = text.substr(1, close - 1);
    found.rest = text.substr(close + 1);
    found.closed = true;
    found.bracketed = true;
    return found;
  }
  size_t end = 0;
  while (end < text.size() && (is_letter(text[end]) || is_digit(text[end]))) ++end;
  if (end == 0) return std::nullopt;
  found.token = text.substr(0, end);
  found.rest = text.substr(end);
  return found;
}

bool all_of_class(std::string_view token, bool (*predicate)(char)) {
  return !token.empty() && std::ranges::all_of(token, predicate);
}

bool roman_lower_token(std::string_view token) {
  if (!all_of_class(token, is_roman_lower)) return false;
  std::string upper(token);
  for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  const auto value = roman_value(upper);
  return value.has_value() && *value > 0 && *value <= kMaximumRomanValue;
}

bool roman_upper_token(std::string_view token) {
  const auto value = roman_value(token);
  return value.has_value() && *value > 0 && *value <= kMaximumRomanValue;
}

int position_of(parsev1::HeadingNumberingScheme scheme,
                const std::vector<parsev1::HeadingNumberingScheme>& allowed) {
  const auto found = std::ranges::find(allowed, scheme);
  return found == allowed.end() ? -1 : static_cast<int>(found - allowed.begin());
}

// The keyword schemes: the word, then an arabic, roman or letter label.
std::optional<SchemeNumbering> keyword_numbering(std::string_view text) {
  struct Keyword {
    std::string_view word;
    parsev1::HeadingNumberingScheme scheme;
  };
  // SUBDIVISION before DIVISION: the longer word is matched whole.
  static constexpr Keyword kKeywords[] = {
      {"subdivision", parsev1::HEADING_NUMBERING_SCHEME_SUBDIVISION},
      {"division", parsev1::HEADING_NUMBERING_SCHEME_DIVISION},
      {"chapter", parsev1::HEADING_NUMBERING_SCHEME_CHAPTER},
      {"article", parsev1::HEADING_NUMBERING_SCHEME_ARTICLE},
      {"part", parsev1::HEADING_NUMBERING_SCHEME_PART},
  };
  for (const Keyword& keyword : kKeywords) {
    if (!starts_with_word(text, keyword.word)) continue;
    std::string_view rest = trim_left(text.substr(keyword.word.size()));
    size_t end = 0;
    while (end < rest.size() && (is_letter(rest[end]) || is_digit(rest[end]))) ++end;
    if (end == 0 || end > 6) return std::nullopt;
    const std::string_view label = rest.substr(0, end);
    const bool numeric = all_of_class(label, is_digit);
    const bool roman = roman_upper_token(label);
    const bool letter = label.size() == 1 && is_letter(label.front());
    if (!numeric && !roman && !letter) return std::nullopt;
    rest = rest.substr(end);
    SchemeNumbering numbering;
    numbering.scheme = keyword.scheme;
    numbering.sub_groups = take_dotted_groups(&rest);
    return numbering;
  }
  return std::nullopt;
}

}  // namespace

std::optional<int> headings::custom_heading_depth(std::string_view text,
                                                  const HeadingOptions& options,
                                                  const HeadingNumberingLexicon& lexicon) {
  const std::string_view trimmed = trim_left(text);
  if (trimmed.empty()) return std::nullopt;
  if (const auto match = lexicon.match(trimmed)) {
    if (!options.numbering_scheme_names.empty()) {
      const auto it = std::ranges::find(options.numbering_scheme_names, match->family);
      if (it == options.numbering_scheme_names.end()) return std::nullopt;
      return static_cast<int>(it - options.numbering_scheme_names.begin()) + 1 + match->sub_groups;
    }
    if (!options.numbering_schemes.empty()) {
      const auto scheme = heading_numbering_scheme_from_name(match->family);
      if (!scheme.has_value()) return std::nullopt;
      const int pos = position_of(*scheme, options.numbering_schemes);
      return pos >= 0 ? std::optional<int>(pos + 1 + match->sub_groups) : std::nullopt;
    }
    const int rank = default_keyword_family_rank(match->family);
    return rank >= 0 ? std::optional<int>(rank + 1 + match->sub_groups) : std::nullopt;
  }
  if (!options.numbering_scheme_names.empty()) {
    std::vector<parsev1::HeadingNumberingScheme> numerals;
    for (const std::string& name : options.numbering_scheme_names) {
      if (const auto s = heading_numbering_scheme_from_name(name)) numerals.push_back(*s);
    }
    const auto numbering = heading_scheme_numbering(trimmed, numerals);
    if (!numbering.has_value()) return std::nullopt;
    const std::string_view name = heading_numbering_scheme_name(numbering->scheme);
    const auto it = std::ranges::find(options.numbering_scheme_names, name);
    if (it == options.numbering_scheme_names.end()) return std::nullopt;
    return static_cast<int>(it - options.numbering_scheme_names.begin()) + 1 + numbering->sub_groups;
  }
  return options.numbering_schemes.empty()
             ? heading_numbering_depth(trimmed)
             : heading_scheme_depth(trimmed, options.numbering_schemes);
}

bool headings::uses_custom_lexicon(const HeadingOptions& options) {
  return !options.numbering_keywords.empty() || !options.numbering_number_words.empty() ||
         !options.numbering_scheme_names.empty();
}

std::string_view heading_numbering_scheme_name(parsev1::HeadingNumberingScheme scheme) {
  switch (scheme) {
    case parsev1::HEADING_NUMBERING_SCHEME_PART: return "part";
    case parsev1::HEADING_NUMBERING_SCHEME_CHAPTER: return "chapter";
    case parsev1::HEADING_NUMBERING_SCHEME_DIVISION: return "division";
    case parsev1::HEADING_NUMBERING_SCHEME_SUBDIVISION: return "subdivision";
    case parsev1::HEADING_NUMBERING_SCHEME_ARTICLE: return "article";
    case parsev1::HEADING_NUMBERING_SCHEME_ROMAN_U: return "roman_u";
    case parsev1::HEADING_NUMBERING_SCHEME_ARABIC: return "arabic";
    case parsev1::HEADING_NUMBERING_SCHEME_ALPHA_U: return "alpha_u";
    case parsev1::HEADING_NUMBERING_SCHEME_ALPHA_L: return "alpha_l";
    case parsev1::HEADING_NUMBERING_SCHEME_ROMAN_L: return "roman_l";
    default: return "";
  }
}

std::optional<parsev1::HeadingNumberingScheme> heading_numbering_scheme_from_name(
    std::string_view name) {
  for (int value = parsev1::HeadingNumberingScheme_MIN + 1;
       value <= parsev1::HeadingNumberingScheme_MAX; ++value) {
    const auto scheme = static_cast<parsev1::HeadingNumberingScheme>(value);
    if (!parsev1::HeadingNumberingScheme_IsValid(value)) continue;
    if (heading_numbering_scheme_name(scheme) == name) return scheme;
  }
  return std::nullopt;
}

std::optional<SchemeNumbering> heading_scheme_numbering(
    std::string_view text, const std::vector<parsev1::HeadingNumberingScheme>& allowed) {
  const std::string_view trimmed = trim_left(text);
  if (trimmed.empty() || allowed.empty()) return std::nullopt;
  if (const auto keyword = keyword_numbering(trimmed)) {
    return position_of(keyword->scheme, allowed) >= 0 ? keyword : std::nullopt;
  }
  const auto enumerator = leading_enumerator(trimmed);
  if (!enumerator.has_value()) return std::nullopt;
  std::string_view rest = enumerator->rest;
  int sub_groups = 0;
  bool closed = enumerator->closed;
  if (!enumerator->bracketed) {
    sub_groups = take_dotted_groups(&rest);
    closed = !rest.empty() && (rest.front() == '.' || rest.front() == ')');
    take_closer(&rest);
  }
  if (!followed_by_words(rest)) return std::nullopt;
  const std::string_view token = enumerator->token;
  // The schemes this token can be, most specific reading first.
  std::vector<parsev1::HeadingNumberingScheme> readings;
  if (all_of_class(token, is_digit) && token.size() <= kMaximumNumberDigits) {
    readings.push_back(parsev1::HEADING_NUMBERING_SCHEME_ARABIC);
  }
  if (word_count(trimmed) <= kMaximumEnumeratedHeadingWords) {
    if (roman_upper_token(token) && (closed || sub_groups > 0 ||
                                     is_upper(trim_left(rest).front()))) {
      readings.push_back(parsev1::HEADING_NUMBERING_SCHEME_ROMAN_U);
    }
    if (token.size() == 1 && is_upper(token.front()) && (closed || sub_groups > 0)) {
      readings.push_back(parsev1::HEADING_NUMBERING_SCHEME_ALPHA_U);
    }
    if (roman_lower_token(token) && closed) {
      readings.push_back(parsev1::HEADING_NUMBERING_SCHEME_ROMAN_L);
    }
    if (token.size() == 1 && is_lower(token.front()) && closed) {
      readings.push_back(parsev1::HEADING_NUMBERING_SCHEME_ALPHA_L);
    }
  }
  int best = -1;
  for (const auto scheme : readings) {
    const int position = position_of(scheme, allowed);
    if (position >= 0 && (best < 0 || position < best)) best = position;
  }
  if (best < 0) return std::nullopt;
  SchemeNumbering numbering;
  numbering.scheme = allowed[best];
  numbering.sub_groups = sub_groups;
  return numbering;
}

std::optional<int> heading_scheme_depth(
    std::string_view text, const std::vector<parsev1::HeadingNumberingScheme>& schemes) {
  const auto numbering = heading_scheme_numbering(text, schemes);
  if (!numbering.has_value()) return std::nullopt;
  return position_of(numbering->scheme, schemes) + 1 + numbering->sub_groups;
}

std::optional<int> heading_numbering_depth(std::string_view text) {
  const std::string_view trimmed = trim_left(text);
  if (trimmed.empty()) return std::nullopt;
  if (const auto depth = appendix_depth(trimmed)) return depth;
  if (const auto depth = decimal_depth(trimmed)) return depth;
  if (word_count(trimmed) > kMaximumEnumeratedHeadingWords) return std::nullopt;
  if (const auto depth = roman_depth(trimmed)) return depth;
  if (const auto depth = letter_depth(trimmed)) return depth;
  return std::nullopt;
}

bool is_section_word_heading(std::string_view text) {
  const std::string_view trimmed = trim_right(trim_left(text));
  if (trimmed.empty() || heading_numbering_depth(trimmed).has_value()) return false;
  size_t words = 0;
  size_t letters = 0;
  bool in_word = false;
  for (const char c : trimmed) {
    if (is_space(c)) {
      in_word = false;
      continue;
    }
    if (!is_upper(c)) return false;
    ++letters;
    if (!in_word) ++words;
    in_word = true;
  }
  return words >= 1 && words <= kMaximumSectionWords && letters >= kMinimumSectionLetters;
}

bool heading_reads_as_prose(std::string_view text) {
  const std::string_view body = trim_right(trim_left(text));
  if (body.empty()) return false;
  for (const std::string_view quote : kOpeningQuotes) {
    if (body.starts_with(quote)) return true;
  }
  for (const std::string_view quote : kClosingQuotes) {
    if (body.ends_with(quote)) return true;
  }
  if (kSentenceEnd.contains(body.back())) return true;
  return word_count(body) > kMaximumHeadingWords;
}

}  // namespace grparse
