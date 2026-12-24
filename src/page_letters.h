#pragma once

// A text as the letters and digits two readings of one page agree on. Each
// reading spaces, hyphenates and punctuates a page its own way, and takes
// capitals, accents and the forms fonts draw letters in (ligatures, raised
// digits, wide letters) for one another. What is left without all of that is
// the same in both. The vowel signs of the scripts that write vowels as marks
// count as letters.

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace grparse {

struct PageLetters {
  explicit PageLetters(std::string_view text);

  // The text itself, in code points.
  std::vector<char32_t> points;
  // Its letters and digits, and for each the code point it comes from. A
  // ligature is several letters of one code point.
  std::u32string letters;
  std::vector<size_t> at;
};

// Whether nothing but accents stands between two code points of a text.
bool are_joined(std::span<const char32_t> points, size_t before, size_t after);

// One past the accents that follow the code point before `end`.
size_t after_accents(std::span<const char32_t> points, size_t end);

}  // namespace grparse
