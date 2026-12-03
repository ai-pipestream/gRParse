#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <grpcpp/support/status.h>

#include "ai/pipestream/parse/v1/parse_types.pb.h"

namespace grparse {

struct HeadingKeywordMatch {
  std::string family;
  int sub_groups = 0;
};

// Built-in keyword families ("part", "chapter", "division", "subdivision",
// "article").
bool is_builtin_heading_keyword_family(std::string_view family);

// Numeral scheme names that cannot be redefined as keyword families
// ("roman_u", "arabic", "alpha_u", "alpha_l", "roman_l", "dotted").
bool is_reserved_heading_numeral_scheme(std::string_view family);

// Default hierarchy rank (0-based) for built-in keyword families; -1 if unknown.
int default_keyword_family_rank(std::string_view family);

// True when `family` is declared in `heading.numbering_keywords()` and is not empty
// or a reserved numeral scheme name.
bool is_declared_custom_heading_family(
    const ai::pipestream::parse::v1::HeadingHierarchyOptions& heading,
    std::string_view family);

// Validates `numbering_keywords` and `numbering_number_words` on
// HeadingHierarchyOptions: non-empty family names, no reserved numeral scheme
// names, no duplicate families or duplicate words across families, non-empty
// words, and every custom family must appear in `numbering_schemes_raw`.
grpc::Status validate_heading_numbering_keywords(
    const ai::pipestream::parse::v1::HeadingHierarchyOptions& heading,
    const std::string& surface);

// Validates `numbering_schemes` / `numbering_schemes_raw` when any custom
// keyword family is declared in `heading`, populating `ordered_names` in
// precedence order when `numbering_schemes_raw` is non-empty.
grpc::Status resolve_custom_heading_scheme_names(
    const ai::pipestream::parse::v1::HeadingHierarchyOptions& heading,
    const std::string& surface,
    std::vector<std::string>* ordered_names);

// Keyword lexicon for matching leading heading numbering markers across
// built-in English words and request-configured non-English keywords and
// number words. Case-insensitive over ASCII, Latin-1, and Latin Extended-A.
class HeadingNumberingLexicon {
 public:
  HeadingNumberingLexicon(
      const std::map<std::string, std::vector<std::string>>& extra_keywords,
      const std::vector<std::string>& extra_number_words);

  std::optional<HeadingKeywordMatch> match(std::string_view text) const;

 private:
  struct Entry {
    std::string folded_word;
    std::string family;
    bool ends_with_dot = false;
  };

  bool is_number_word(std::string_view folded_token) const;

  std::vector<Entry> entries_;
  std::vector<std::string> number_words_;
};

}  // namespace grparse
