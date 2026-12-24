#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "grparse/document_geometry.h"

namespace grparse {

// Code points of one of a page's texts.
struct TextPart {
  size_t text = 0;
  size_t start = 0;
  size_t end = 0;
};

// The texts of a page as one reading of it has them, to find its words in
// another reading.
//
// Two readings divide a page into texts in their own ways, and each can have
// misread words, left them out, or have them more than once. So words are
// looked for in the texts that stand where theirs does, and what is around
// them has to agree as well. Of several places the one that agrees best is
// theirs, unless other words of their own reading agree better with it.
class PageWords {
 public:
  // Adds a text, in reading order, with its boxes as shares of the page.
  void add(std::string_view text, std::vector<TopDownBox> boxes);

  // Where words of this reading stand in the other one: a part for each of
  // its texts that has some of them. None when they are not there, when two
  // places agree equally well, or once equal words have taken too much time.
  std::vector<TextPart> find_in(PageWords& other, const TextPart& words);

  // Whether a text is nothing but this part of it and white space.
  bool is_whole(const TextPart& part) const;

 private:
  struct Text {
    std::vector<char32_t> points;
    // What is left of them without the white space at both ends.
    size_t ink_start = 0;
    size_t ink_end = 0;
    std::vector<TopDownBox> boxes;
    // One past the last of its letters in letters_.
    size_t letters_end = 0;
  };
  // Where a letter comes from.
  struct Origin {
    uint32_t text = 0;
    uint32_t point = 0;
    auto operator<=>(const Origin&) const = default;
  };
  struct Agreement;
  struct Side;

  std::span<const uint32_t> starts_of(std::u32string_view letters);
  size_t letter_from(size_t text, size_t point) const;
  bool ends_text(size_t letter, int step) const;
  bool splits_word(size_t letter) const;
  std::vector<TextPart> parts_of(size_t at, size_t size) const;

  // These compare letters of this reading, from `at` on, with letters of the
  // other one, from `other_at` on.
  std::optional<Agreement> agreement(size_t at, const PageWords& other, size_t other_at,
                                     size_t size);
  bool share_place(size_t at, const PageWords& other, size_t other_at, size_t size);
  Side side(size_t at, const PageWords& other, size_t other_at, int step) const;

  std::vector<Text> texts_;
  // The letters of all texts, one text after the other, and their origins.
  std::u32string letters_;
  std::vector<Origin> origins_;
  // Every letter's position, in the order of the letters that stand from it
  // on. Made when the first words are looked for.
  std::vector<uint32_t> sorted_;
  // How many letters and boxes were compared so far.
  size_t compared_ = 0;
};

}  // namespace grparse
