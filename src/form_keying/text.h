#pragma once

// Python's str operations the keying leans on, over UTF-8: what counts as
// a letter (str.isalpha) and as whitespace (str.isspace), strip, split and
// length in code points. Bytes that are not UTF-8 count as one character
// each that is neither a letter nor whitespace.

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace grparse::form_keying {

// chr(code).isalpha()
bool is_letter(char32_t code);
// any(c.isalpha() for c in text)
bool lettered(std::string_view text);
// text.strip()
std::string_view strip(std::string_view text);
// text.split()
std::vector<std::string_view> split(std::string_view text);
// "".join(text.split())
std::string without_whitespace(std::string_view text);
// " ".join(text.split())
std::string single_spaced(std::string_view text);
// len(text)
size_t code_points(std::string_view text);

}  // namespace grparse::form_keying
