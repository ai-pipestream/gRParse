#include "heading_numbering_lexicon.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <set>
#include <utility>

#include "grparse/heading_hierarchy.h"
#include "option_rejection.h"

namespace grparse {

namespace parsev1 = ai::pipestream::parse::v1;

namespace {

constexpr std::array<std::string_view, 5> kBuiltinKeywordFamilies = {
    "part",
    "chapter",
    "division",
    "subdivision",
    "article",
};

constexpr std::array<std::string_view, 6> kReservedNumeralSchemes = {
    "roman_u",
    "arabic",
    "alpha_u",
    "alpha_l",
    "roman_l",
    "dotted",
};

struct BuiltinWordGroup {
  std::string_view family;
  std::initializer_list<std::string_view> words;
};

constexpr BuiltinWordGroup kBuiltinWords[] = {
    {"part", {"part", "title", "book"}},
    {"chapter", {"chapter"}},
    {"division", {"division"}},
    {"subdivision", {"subdivision"}},
    {"article", {"article", "section", "clause", "schedule", "annex", "appendix", "rule"}},
};

constexpr const char* kBuiltinNumberWords[] = {
    "one",       "two",        "three",      "four",       "five",      "six",
    "seven",     "eight",      "nine",       "ten",        "eleven",    "twelve",
    "thirteen",  "fourteen",   "fifteen",    "sixteen",    "seventeen", "eighteen",
    "nineteen",  "twenty",     "thirty",     "forty",      "fifty",     "sixty",
    "seventy",   "eighty",     "ninety",     "first",      "second",    "third",
    "fourth",    "fifth",      "sixth",      "seventh",    "eighth",    "ninth",
    "tenth",     "eleventh",   "twelfth",    "thirteenth", "fourteenth","fifteenth",
    "sixteenth", "seventeenth","eighteenth", "nineteenth", "twentieth",
};

bool is_ascii_space(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

std::string_view trim_ascii(std::string_view text) {
  while (!text.empty() && is_ascii_space(text.front())) text.remove_prefix(1);
  while (!text.empty() && is_ascii_space(text.back())) text.remove_suffix(1);
  return text;
}

uint32_t fold_latin_codepoint(uint32_t cp) {
  if (cp >= 'A' && cp <= 'Z') return cp + 0x20u;
  if ((cp >= 0xC0u && cp <= 0xD6u) || (cp >= 0xD8u && cp <= 0xDEu)) return cp + 0x20u;
  if (cp == 0x178u) return 0xFFu;     // Ÿ -> ÿ
  if (cp == 0x1E9Eu) return 0xDFu;    // ẞ -> ß
  if (cp >= 0x100u && cp <= 0x12Eu && (cp % 2u) == 0u) return cp + 1u;
  if (cp >= 0x132u && cp <= 0x136u && (cp % 2u) == 0u) return cp + 1u;
  if (cp >= 0x139u && cp <= 0x147u && (cp % 2u) == 1u) return cp + 1u;
  if (cp >= 0x14Au && cp <= 0x176u && (cp % 2u) == 0u) return cp + 1u;
  if (cp >= 0x179u && cp <= 0x17Du && (cp % 2u) == 1u) return cp + 1u;
  return cp;
}

void append_utf8(uint32_t cp, std::string* out) {
  if (cp < 0x80u) {
    out->push_back(static_cast<char>(cp));
  } else if (cp < 0x800u) {
    out->push_back(static_cast<char>(0xC0u | (cp >> 6)));
    out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp < 0x10000u) {
    out->push_back(static_cast<char>(0xE0u | (cp >> 12)));
    out->push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else {
    out->push_back(static_cast<char>(0xF0u | (cp >> 18)));
    out->push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    out->push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  }
}

// Collapses whitespace runs, trims outer spaces, and case-folds ASCII, Latin-1,
// and Latin Extended-A codepoints in one UTF-8 pass.
std::string fold_and_collapse(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  bool pending_space = false;
  size_t i = 0;
  while (i < input.size()) {
    const auto b0 = static_cast<unsigned char>(input[i]);
    if (b0 < 0x80u) {
      if (is_ascii_space(static_cast<char>(b0))) {
        if (!out.empty()) pending_space = true;
        ++i;
        continue;
      }
      if (pending_space) {
        out.push_back(' ');
        pending_space = false;
      }
      out.push_back(static_cast<char>(fold_latin_codepoint(b0)));
      ++i;
      continue;
    }
    if (pending_space) {
      out.push_back(' ');
      pending_space = false;
    }
    if ((b0 & 0xE0u) == 0xC0u && i + 1 < input.size() &&
        (static_cast<unsigned char>(input[i + 1]) & 0xC0u) == 0x80u) {
      const uint32_t cp =
          ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(input[i + 1]) & 0x3Fu);
      append_utf8(fold_latin_codepoint(cp), &out);
      i += 2;
    } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < input.size() &&
               (static_cast<unsigned char>(input[i + 1]) & 0xC0u) == 0x80u &&
               (static_cast<unsigned char>(input[i + 2]) & 0xC0u) == 0x80u) {
      const uint32_t cp = ((b0 & 0x0Fu) << 12) |
                          ((static_cast<unsigned char>(input[i + 1]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(input[i + 2]) & 0x3Fu);
      append_utf8(fold_latin_codepoint(cp), &out);
      i += 3;
    } else {
      out.push_back(input[i]);
      ++i;
    }
  }
  return out;
}

bool starts_with_dash_separator(std::string_view text) {
  if (text.empty()) return false;
  if (text.front() == '-') return text.size() == 1 || is_ascii_space(text[1]);
  return text.starts_with("\xE2\x80\x93") || text.starts_with("\xE2\x80\x94");
}

bool at_keyword_boundary(std::string_view rest) {
  if (rest.empty()) return true;
  const char c = rest.front();
  return is_ascii_space(c) || c == '.' || c == ':' || c == '-' ||
         rest.starts_with("\xE2\x80\x93") || rest.starts_with("\xE2\x80\x94");
}

bool is_token_delimiter(std::string_view rest) {
  if (rest.empty()) return true;
  const char c = rest.front();
  return is_ascii_space(c) || c == '.' || c == ',' || c == ':' || c == ';' ||
         c == ')' || c == ']' || c == '-' ||
         rest.starts_with("\xE2\x80\x93") || rest.starts_with("\xE2\x80\x94");
}

bool is_canonical_roman(std::string_view lower_token) {
  if (lower_token.empty()) return false;
  size_t pos = 0;
  auto take_repeat = [&](char ch, int max_count) {
    int count = 0;
    while (pos < lower_token.size() && lower_token[pos] == ch && count < max_count) {
      ++pos;
      ++count;
    }
  };
  auto take_pair = [&](std::string_view two) {
    if (lower_token.substr(pos).starts_with(two)) {
      pos += 2;
      return true;
    }
    return false;
  };
  take_repeat('m', 4);
  if (!take_pair("cm") && !take_pair("cd")) {
    if (pos < lower_token.size() && lower_token[pos] == 'd') ++pos;
    take_repeat('c', 3);
  }
  if (!take_pair("xc") && !take_pair("xl")) {
    if (pos < lower_token.size() && lower_token[pos] == 'l') ++pos;
    take_repeat('x', 3);
  }
  if (!take_pair("ix") && !take_pair("iv")) {
    if (pos < lower_token.size() && lower_token[pos] == 'v') ++pos;
    take_repeat('i', 3);
  }
  return pos == lower_token.size();
}

int take_dotted_subgroups(std::string_view* text) {
  int groups = 0;
  while (text->size() >= 2 && text->front() == '.' &&
         std::isdigit(static_cast<unsigned char>((*text)[1]))) {
    size_t end = 1;
    while (end < text->size() && std::isdigit(static_cast<unsigned char>((*text)[end]))) ++end;
    text->remove_prefix(end);
    ++groups;
  }
  return groups;
}

bool is_all_digits(std::string_view s) {
  return !s.empty() && std::ranges::all_of(s, [](char c) {
    return std::isdigit(static_cast<unsigned char>(c)) != 0;
  });
}

bool is_chapter_citation(std::string_view rest) {
  size_t i = 0;
  while (i < rest.size() && is_ascii_space(rest[i])) ++i;
  if (i == 0 || i + 2 >= rest.size()) return false;
  const char c = rest[i];
  const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  return alpha && rest[i + 1] == '-' && std::isdigit(static_cast<unsigned char>(rest[i + 2]));
}

}  // namespace

bool is_builtin_heading_keyword_family(std::string_view family) {
  return std::ranges::find(kBuiltinKeywordFamilies, family) != kBuiltinKeywordFamilies.end();
}

bool is_reserved_heading_numeral_scheme(std::string_view family) {
  return std::ranges::find(kReservedNumeralSchemes, family) != kReservedNumeralSchemes.end();
}

int default_keyword_family_rank(std::string_view family) {
  for (size_t i = 0; i < kBuiltinKeywordFamilies.size(); ++i) {
    if (kBuiltinKeywordFamilies[i] == family) return static_cast<int>(i);
  }
  return -1;
}

bool is_declared_custom_heading_family(const parsev1::HeadingHierarchyOptions& heading,
                                       std::string_view family) {
  const std::string_view clean = trim_ascii(family);
  if (clean.empty() || is_builtin_heading_keyword_family(clean) ||
      is_reserved_heading_numeral_scheme(clean)) {
    return false;
  }
  for (const auto& entry : heading.numbering_keywords()) {
    if (trim_ascii(entry.family()) == clean) return true;
  }
  return false;
}

grpc::Status validate_heading_numbering_keywords(const parsev1::HeadingHierarchyOptions& heading,
                                                 const std::string& surface) {
  constexpr const char* kKeywordsPath = "pdf_heading_hierarchy_options.numbering_keywords";
  constexpr const char* kNumberWordsPath =
      "pdf_heading_hierarchy_options.numbering_number_words";

  std::set<std::string> raw_schemes;
  for (const std::string& name : heading.numbering_schemes_raw()) {
    raw_schemes.insert(std::string(trim_ascii(name)));
  }

  std::set<std::string> seen_families;
  std::map<std::string, std::string> word_owners;

  for (const auto& entry : heading.numbering_keywords()) {
    const std::string family(trim_ascii(entry.family()));
    if (family.empty()) {
      return option_rejected(kKeywordsPath, parsev1::OPTION_REJECTION_REASON_INVALID,
                             entry.family(),
                             surface + ": numbering_keywords has an empty family name");
    }
    if (!seen_families.insert(family).second) {
      return option_rejected(kKeywordsPath, parsev1::OPTION_REJECTION_REASON_DUPLICATE, family,
                             surface + ": numbering_keywords lists family '" + family +
                                 "' more than once");
    }
    if (is_reserved_heading_numeral_scheme(family)) {
      return option_rejected(kKeywordsPath, parsev1::OPTION_REJECTION_REASON_INVALID, family,
                             surface + ": numbering_keywords cannot add words to numeral scheme '" +
                                 family + "'");
    }
    if (!is_builtin_heading_keyword_family(family) && !raw_schemes.contains(family)) {
      return option_rejected(kKeywordsPath, parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE, family,
                             surface + ": numbering_keywords family '" + family +
                                 "' must be part, chapter, division, subdivision, article, or "
                                 "listed in numbering_schemes_raw");
    }
    for (const std::string& word : entry.words()) {
      const std::string folded = fold_and_collapse(word);
      if (folded.empty()) {
        return option_rejected(kKeywordsPath, parsev1::OPTION_REJECTION_REASON_INVALID, word,
                               surface + ": numbering_keywords['" + family +
                                   "'] contains an empty word");
      }
      auto [it, inserted] = word_owners.emplace(folded, family);
      if (!inserted && it->second != family) {
        return option_rejected(kKeywordsPath, parsev1::OPTION_REJECTION_REASON_DUPLICATE, word,
                               surface + ": numbering_keywords lists '" + word +
                                   "' in both '" + it->second + "' and '" + family + "'");
      }
    }
  }

  for (const std::string& word : heading.numbering_number_words()) {
    if (fold_and_collapse(word).empty()) {
      return option_rejected(kNumberWordsPath, parsev1::OPTION_REJECTION_REASON_INVALID, word,
                             surface + ": numbering_number_words contains an empty word");
    }
  }
  return grpc::Status::OK;
}

grpc::Status resolve_custom_heading_scheme_names(const parsev1::HeadingHierarchyOptions& heading,
                                                 const std::string& surface,
                                                 std::vector<std::string>* ordered_names) {
  constexpr const char* kRawPath = "pdf_heading_hierarchy_options.numbering_schemes_raw";
  if (ordered_names != nullptr) ordered_names->clear();

  if (!heading.numbering_schemes().empty() && !heading.numbering_schemes_raw().empty()) {
    return option_rejected(
        kRawPath, parsev1::OPTION_REJECTION_REASON_CONFLICT, "",
        surface + ": pdf_heading_hierarchy_options.numbering_schemes and numbering_schemes_raw "
                  "are mutually exclusive");
  }

  std::set<std::string> seen;
  std::vector<std::string> resolved;
  resolved.reserve(static_cast<size_t>(heading.numbering_schemes_raw_size()));
  for (const std::string& raw : heading.numbering_schemes_raw()) {
    const std::string name(trim_ascii(raw));
    const bool known_builtin = heading_numbering_scheme_from_name(name).has_value();
    const bool declared_custom = is_declared_custom_heading_family(heading, name);
    if (!known_builtin && !declared_custom) {
      return option_rejected(kRawPath, parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE, raw,
                             surface + ": pdf_heading_hierarchy_options.numbering_schemes_raw "
                                       "value '" +
                                 raw + "' is not a Docling numbering scheme");
    }
    if (!seen.insert(name).second) {
      return option_rejected(
          "pdf_heading_hierarchy_options.numbering_schemes",
          parsev1::OPTION_REJECTION_REASON_DUPLICATE, raw,
          surface + ": pdf_heading_hierarchy_options.numbering_schemes lists '" + raw + "' twice");
    }
    resolved.push_back(name);
  }
  if (ordered_names != nullptr) *ordered_names = std::move(resolved);
  return grpc::Status::OK;
}

HeadingNumberingLexicon::HeadingNumberingLexicon(
    const std::map<std::string, std::vector<std::string>>& extra_keywords,
    const std::vector<std::string>& extra_number_words) {
  std::map<std::string, std::string> by_word;
  for (const auto& group : kBuiltinWords) {
    for (const std::string_view word : group.words) {
      by_word[std::string(word)] = std::string(group.family);
    }
  }
  for (const auto& [family, words] : extra_keywords) {
    for (const std::string& word : words) {
      std::string folded = fold_and_collapse(word);
      if (!folded.empty()) by_word[std::move(folded)] = family;
    }
  }
  entries_.reserve(by_word.size());
  for (auto& [word, family] : by_word) {
    const bool dot = !word.empty() && word.back() == '.';
    entries_.push_back(Entry{
        .folded_word = std::move(word),
        .family = std::move(family),
        .ends_with_dot = dot,
    });
  }
  std::ranges::stable_sort(entries_, [](const Entry& a, const Entry& b) {
    return a.folded_word.size() > b.folded_word.size();
  });

  std::set<std::string> nw;
  for (const char* w : kBuiltinNumberWords) nw.insert(w);
  for (const std::string& w : extra_number_words) {
    std::string folded = fold_and_collapse(w);
    if (!folded.empty()) nw.insert(std::move(folded));
  }
  number_words_.assign(nw.begin(), nw.end());
}

bool HeadingNumberingLexicon::is_number_word(std::string_view folded_token) const {
  return std::binary_search(number_words_.begin(), number_words_.end(), folded_token);
}

std::optional<HeadingKeywordMatch> HeadingNumberingLexicon::match(std::string_view text) const {
  const std::string folded = fold_and_collapse(text);
  if (folded.empty()) return std::nullopt;
  const std::string_view view(folded);

  for (const Entry& entry : entries_) {
    if (!view.starts_with(entry.folded_word)) continue;
    std::string_view rest = view.substr(entry.folded_word.size());
    if (!entry.ends_with_dot && !at_keyword_boundary(rest)) continue;

    const bool enum_only = (entry.family == "division" || entry.family == "subdivision");
    if (enum_only) {
      if (entry.ends_with_dot) {
        while (!rest.empty() && is_ascii_space(rest.front())) rest.remove_prefix(1);
      } else {
        if (rest.empty() || !is_ascii_space(rest.front())) return std::nullopt;
        while (!rest.empty() && is_ascii_space(rest.front())) rest.remove_prefix(1);
      }
      size_t end = 0;
      while (end < rest.size() && !is_token_delimiter(rest.substr(end))) ++end;
      if (end == 0) return std::nullopt;
      const std::string_view token = rest.substr(0, end);
      const std::string_view after_token = rest.substr(end);
      if (!after_token.empty() && after_token.front() == '\'') return std::nullopt;
      const bool valid_enum = is_all_digits(token) ||
                              (token.size() == 1 && token.front() >= 'a' && token.front() <= 'z') ||
                              is_canonical_roman(token);
      if (!valid_enum) return std::nullopt;
      std::string_view sub = after_token;
      const int sub_groups = take_dotted_subgroups(&sub);
      return HeadingKeywordMatch{.family = entry.family, .sub_groups = sub_groups};
    }

    if (entry.family == "chapter" && is_chapter_citation(rest)) return std::nullopt;

    // Check standalone keyword ("Annex:", "Załącznik", "Anhang.") before
    // requiring a trailing enumerator token.
    std::string_view trimmed_rest = rest;
    while (!trimmed_rest.empty() && is_ascii_space(trimmed_rest.front())) {
      trimmed_rest.remove_prefix(1);
    }
    const bool has_leading_space = !rest.empty() && is_ascii_space(rest.front());
    if (trimmed_rest.empty() || trimmed_rest.front() == '.' || trimmed_rest.front() == ':' ||
        starts_with_dash_separator(trimmed_rest)) {
      return HeadingKeywordMatch{.family = entry.family, .sub_groups = 0};
    }

    if (!entry.ends_with_dot && !has_leading_space) return std::nullopt;
    size_t end = 0;
    while (end < trimmed_rest.size() && !is_token_delimiter(trimmed_rest.substr(end))) ++end;
    if (end == 0) return std::nullopt;
    const std::string_view token = trimmed_rest.substr(0, end);
    const bool has_digit = std::ranges::any_of(
        token, [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; });
    const bool single_ascii = token.size() == 1 && token.front() >= 'a' && token.front() <= 'z';
    if (!has_digit && !single_ascii && !is_canonical_roman(token) && !is_number_word(token)) {
      return std::nullopt;
    }
    std::string_view sub = trimmed_rest.substr(end);
    const int sub_groups = take_dotted_subgroups(&sub);
    return HeadingKeywordMatch{.family = entry.family, .sub_groups = sub_groups};
  }
  return std::nullopt;
}

}  // namespace grparse
