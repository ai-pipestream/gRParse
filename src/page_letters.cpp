#include "page_letters.h"

#include <algorithm>
#include <array>
#include <functional>
#include <iterator>
#include <optional>

#include "chunking/token_counter.h"
#include "form_keying/text.h"

namespace grparse {
namespace {

using namespace std::string_view_literals;

struct Stretch {
  char32_t first;
  std::u32string_view letters;
};

struct Several {
  char32_t code;
  std::u32string_view letters;
};

struct Range {
  char32_t first;
  char32_t last;
};

#include "page_letters_table.h"

// The last entry of `table` that starts at `code` or before it.
template <typename Entry, size_t kSize, typename Start>
const Entry* entry_before(const Entry (&table)[kSize], char32_t code, Start start) {
  const Entry* found = std::ranges::upper_bound(table, code, {}, start);
  return found == std::begin(table) ? nullptr : std::prev(found);
}

template <size_t kSize>
bool is_in(const Range (&table)[kSize], char32_t code) {
  const Range* range = entry_before(table, code, &Range::first);
  return range != nullptr && code <= range->last;
}

void append_letters_of(char32_t code, std::u32string* letters) {
  if (code < 0x80) {
    if (code >= U'A' && code <= U'Z') {
      letters->push_back(code - U'A' + U'a');
    } else if ((code >= U'a' && code <= U'z') || (code >= U'0' && code <= U'9')) {
      letters->push_back(code);
    }
    return;
  }
  const Stretch* stretch = entry_before(kStretches, code, &Stretch::first);
  if (stretch == nullptr || code - stretch->first >= stretch->letters.size()) {
    if (form_keying::is_letter(code) || is_in(kDigitsAndMarks, code)) letters->push_back(code);
    return;
  }
  const char32_t letter = stretch->letters[code - stretch->first];
  if (letter == U'\1') {
    letters->append(std::ranges::lower_bound(kSeveral, code, {}, &Several::code)->letters);
  } else if (letter != U'\0') {
    letters->push_back(letter);
  }
}

}  // namespace

PageLetters::PageLetters(std::string_view text) : points(chunking::decode_utf8(text)) {
  for (size_t point = 0; point < points.size(); ++point) {
    append_letters_of(points[point], &letters);
    at.resize(letters.size(), point);
  }
}

bool are_joined(std::span<const char32_t> points, size_t before, size_t after) {
  return before >= after || after_accents(points, before + 1) >= after;
}

size_t after_accents(std::span<const char32_t> points, size_t end) {
  while (end < points.size() && is_in(kAccents, points[end])) ++end;
  return end;
}

}  // namespace grparse
