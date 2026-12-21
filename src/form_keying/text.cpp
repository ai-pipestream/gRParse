#include "form_keying/text.h"

#include <algorithm>
#include <cstdint>
#include <iterator>

namespace grparse::form_keying {
namespace {

struct Range {
  char32_t first;
  char32_t last;
};

constexpr Range kLetters[] = {
#include "form_keying/unicode_letters_table.h"
};

bool is_letter(char32_t code) {
  const auto* found = std::upper_bound(
      std::begin(kLetters), std::end(kLetters), code,
      [](char32_t value, const Range& range) { return value < range.first; });
  return found != std::begin(kLetters) && code <= std::prev(found)->last;
}

// str.isspace(): bidirectional type WS, B or S, or category Zs.
bool is_space(char32_t code) {
  return (code >= 0x09 && code <= 0x0D) || (code >= 0x1C && code <= 0x20) || code == 0x85 ||
         code == 0xA0 || code == 0x1680 || (code >= 0x2000 && code <= 0x200A) ||
         code == 0x2028 || code == 0x2029 || code == 0x202F || code == 0x205F || code == 0x3000;
}

constexpr char32_t kInvalid = 0xFFFFFFFF;

// The code point starting at `at` and its length in bytes.
struct Decoded {
  char32_t code;
  size_t length;
};

Decoded decode(std::string_view text, size_t at) {
  const auto byte = [&](size_t i) { return static_cast<unsigned char>(text[i]); };
  const unsigned char lead = byte(at);
  if (lead < 0x80) return {lead, 1};
  size_t length = 0;
  char32_t code = 0;
  if ((lead & 0xE0) == 0xC0) {
    length = 2;
    code = lead & 0x1F;
  } else if ((lead & 0xF0) == 0xE0) {
    length = 3;
    code = lead & 0x0F;
  } else if ((lead & 0xF8) == 0xF0) {
    length = 4;
    code = lead & 0x07;
  } else {
    return {kInvalid, 1};
  }
  if (at + length > text.size()) return {kInvalid, 1};
  for (size_t i = 1; i < length; ++i) {
    if ((byte(at + i) & 0xC0) != 0x80) return {kInvalid, 1};
    code = (code << 6) | (byte(at + i) & 0x3F);
  }
  return {code, length};
}

}  // namespace

bool lettered(std::string_view text) {
  for (size_t at = 0; at < text.size();) {
    const Decoded next = decode(text, at);
    if (next.code != kInvalid && is_letter(next.code)) return true;
    at += next.length;
  }
  return false;
}

std::string_view strip(std::string_view text) {
  size_t begin = 0;
  while (begin < text.size()) {
    const Decoded next = decode(text, begin);
    if (next.code == kInvalid || !is_space(next.code)) break;
    begin += next.length;
  }
  size_t end = begin;
  for (size_t at = begin; at < text.size();) {
    const Decoded next = decode(text, at);
    at += next.length;
    if (next.code == kInvalid || !is_space(next.code)) end = at;
  }
  return text.substr(begin, end - begin);
}

std::vector<std::string_view> split(std::string_view text) {
  std::vector<std::string_view> words;
  size_t start = std::string_view::npos;
  for (size_t at = 0; at < text.size();) {
    const Decoded next = decode(text, at);
    const bool space = next.code != kInvalid && is_space(next.code);
    if (space && start != std::string_view::npos) {
      words.push_back(text.substr(start, at - start));
      start = std::string_view::npos;
    } else if (!space && start == std::string_view::npos) {
      start = at;
    }
    at += next.length;
  }
  if (start != std::string_view::npos) words.push_back(text.substr(start));
  return words;
}

std::string without_whitespace(std::string_view text) {
  std::string joined;
  for (const std::string_view word : split(text)) joined += word;
  return joined;
}

std::string single_spaced(std::string_view text) {
  std::string joined;
  for (const std::string_view word : split(text)) {
    if (!joined.empty()) joined += ' ';
    joined += word;
  }
  return joined;
}

size_t code_points(std::string_view text) {
  size_t count = 0;
  for (size_t at = 0; at < text.size(); at += decode(text, at).length) ++count;
  return count;
}

}  // namespace grparse::form_keying
