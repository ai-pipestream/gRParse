#include "letter_places.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string_view>

#include "chunking/token_counter.h"
#include "form_keying/text.h"
#include "render/display_width.h"

namespace grparse {
namespace {

// How far inside a word broken over two lines its two ends are looked for, in
// shares of the page's width.
constexpr double kInside = 0.002;

enum class Kind { kSpace, kSign, kDigit, kLetter, kWideLetter };

// One code point of a text and what is known about its place.
struct Letter {
  Kind kind = Kind::kSpace;
  // Its usual width, in widths of a small letter.
  double width = 0;
  // Part of a word that is written from right to left.
  bool leftwards = false;
  // The first of a piece that does not go on in the line of the one before.
  bool starts_line = false;
  // The page it stands on; 0 when no piece has it.
  int page_no = 0;
  TopDownBox box;
};

double usual_width(char32_t code, int cells) {
  using namespace std::string_view_literals;
  if (code == U'\t') return 4;
  if (cells != 1) return std::max(cells, 0);
  if (U"iljtfrI.,:;'|!()[]{} "sv.contains(code)) return 0.55;
  if (U"mwMW@%"sv.contains(code)) return 1.5;
  return code >= U'A' && code <= U'Z' ? 1.25 : 1;
}

// The letters of Hebrew, Arabic and the scripts beside them, with the signs that
// go with a word. The numbers of Arabic and its comma stay where they stand.
bool is_written_leftwards(char32_t code) {
  if (code == 0x060C || (code >= 0x0660 && code <= 0x066C) || (code >= 0x06F0 && code <= 0x06F9)) {
    return false;
  }
  return (code >= 0x0590 && code <= 0x08FF) || (code >= 0xFB1D && code <= 0xFDFF) ||
         (code >= 0xFE70 && code <= 0xFEFF) || (code >= 0x10800 && code <= 0x10FFF) ||
         (code >= 0x1E800 && code <= 0x1EFFF);
}

// `after_leftwards`: the letter before it is written from right to left.
Letter letter_of(char32_t code, bool after_leftwards) {
  const int cells = render::code_point_width(code);
  Letter letter;
  letter.width = usual_width(code, cells);
  // What has no width, like the joiner in a Persian word, goes with the letter
  // before it.
  letter.leftwards = is_written_leftwards(code) || (cells == 0 && after_leftwards);
  if (chunking::is_wordish_whitespace(code)) {
    letter.kind = Kind::kSpace;
  } else if (code >= U'0' && code <= U'9') {
    letter.kind = Kind::kDigit;
  } else if (cells == 0) {
    // An accent or a vowel sign belongs to the letter it stands on.
    letter.kind = Kind::kLetter;
  } else if (!form_keying::is_letter(code)) {
    letter.kind = Kind::kSign;
  } else {
    letter.kind = cells == 2 ? Kind::kWideLetter : Kind::kLetter;
  }
  return letter;
}

bool is_box(const TopDownBox& box) {
  return std::isfinite(box.width()) && std::isfinite(box.height());
}

// How high the pieces usually are, if there are enough of them to say.
std::optional<double> usual_height(std::span<const TextPiece> pieces) {
  if (pieces.size() < 3) return std::nullopt;
  std::vector<double> heights;
  heights.reserve(pieces.size());
  for (const TextPiece& piece : pieces) heights.push_back(piece.box.height());
  const auto middle = heights.begin() + static_cast<std::ptrdiff_t>(heights.size() / 2);
  std::ranges::nth_element(heights, middle);
  return *middle;
}

bool goes_on_in_line(const TextPiece& piece, const TextPiece& next_piece) {
  const TopDownBox& box = piece.box;
  const TopDownBox& next = next_piece.box;
  const double shared = std::min(box.bottom, next.bottom) - std::max(box.top, next.top);
  return piece.page_no == next_piece.page_no &&
         shared >= std::min(box.height(), next.height()) / 2 &&
         next.left >= box.right - next.height() / 2;
}

class LetterPlaces {
 public:
  LetterPlaces(std::span<const char32_t> text, int marker) : marker_(marker) {
    letters_.reserve(text.size());
    for (const char32_t code : text) {
      letters_.push_back(letter_of(code, !letters_.empty() && letters_.back().leftwards));
    }
  }

  void add(const TextPiece& piece, std::optional<double> line_height) {
    if (before_ != nullptr && goes_on_in_line(*before_, piece)) {
      spread({before_->end,
              piece.start,
              piece.page_no,
              {before_->box.right, std::min(before_->box.top, piece.box.top),
               std::max(before_->box.right, piece.box.left),
               std::max(before_->box.bottom, piece.box.bottom)}});
    } else {
      letters_[piece.start].starts_line = true;
    }
    const double height = piece.box.height();
    const std::optional<TextUnit> word = only_word_of(piece);
    if (word.has_value() && height > kTwoLines * line_height.value_or(height)) {
      add_ends(*word, piece.box, *line_height, 0);
    } else {
      if (word.has_value() && !line_height.has_value()) {
        add_ends(*word, piece.box, height / 2, height);
      }
      spread(piece);
    }
    before_ = &piece;
  }

  std::vector<TextUnit> units() && {
    const int size = static_cast<int>(letters_.size());
    for (int start = marker_; start < size;) {
      const int end = end_of_unit(start);
      if (letters_[start].kind != Kind::kSpace) add_unit(start, end);
      start = end;
    }
    std::ranges::stable_sort(units_, {}, &TextUnit::start);
    for (TextUnit& unit : units_) {
      unit.start -= marker_;
      unit.end -= marker_;
    }
    return std::move(units_);
  }

 private:
  // Gives each letter of a piece its part of the box.
  void spread(const TextPiece& piece) {
    double whole = 0;
    for (int at = piece.start; at < piece.end; ++at) whole += letters_[at].width;
    const double scale = whole > 0 ? piece.box.width() / whole : 0;
    double before = 0;
    for (int at = piece.start; at < piece.end; ++at) {
      Letter& letter = letters_[at];
      letter.box = piece.box;
      letter.box.left = piece.box.left + before * scale;
      before += letter.width;
      letter.box.right = piece.box.left + before * scale;
      letter.page_no = piece.page_no;
    }
    for (int start = piece.start; start < piece.end;) {
      int end = start;
      while (end < piece.end && letters_[end].leftwards) ++end;
      if (start < end) turn_around(start, end);
      start = end + 1;
    }
  }

  // Lets the letters from `start` to `end` stand the other way round in the
  // place they have together.
  void turn_around(int start, int end) {
    const double ends = letters_[start].box.left + letters_[end - 1].box.right;
    for (int at = start; at < end; ++at) {
      TopDownBox& box = letters_[at].box;
      const double left = ends - box.right;
      box.right = ends - box.left;
      box.left = left;
    }
  }

  // The word that a piece is without a marker and spaces around it, if it is
  // only one.
  std::optional<TextUnit> only_word_of(const TextPiece& piece) const {
    const auto is_space = [this](int at) { return letters_[at].kind == Kind::kSpace; };
    TextUnit word{std::max(piece.start, marker_), piece.end, piece.page_no};
    while (word.start < word.end && is_space(word.start)) ++word.start;
    while (word.start < word.end && is_space(word.end - 1)) --word.end;
    for (int at = word.start; at < word.end; ++at) {
      if (is_space(at)) return std::nullopt;
    }
    return word.start < word.end ? std::optional(word) : std::nullopt;
  }

  // Adds a word over lines of this height at the end of its first line and at
  // the start of its last.
  void add_ends(TextUnit word, const TopDownBox& box, double line_height, double maybe_lines) {
    word.maybe_lines = maybe_lines;
    word.x = box.right - kInside;
    word.y = box.top + line_height / 2;
    units_.push_back(word);
    word.x = box.left + kInside;
    word.y = box.bottom - line_height / 2;
    units_.push_back(word);
  }

  int end_of_unit(int start) const {
    const Letter& first = letters_[start];
    int end = start + 1;
    if (first.kind != Kind::kLetter && first.kind != Kind::kDigit) return end;
    while (end < static_cast<int>(letters_.size()) && letters_[end].kind == first.kind &&
           letters_[end].leftwards == first.leftwards && !letters_[end].starts_line) {
      ++end;
    }
    return end;
  }

  void add_unit(int start, int end) {
    int page_no = 0;
    TopDownBox around;
    for (int at = start; at < end; ++at) {
      const Letter& letter = letters_[at];
      if (letter.page_no == 0) continue;
      if (page_no == 0) around = letter.box;
      page_no = letter.page_no;
      around.left = std::min(around.left, letter.box.left);
      around.right = std::max(around.right, letter.box.right);
      around.top = std::min(around.top, letter.box.top);
      around.bottom = std::max(around.bottom, letter.box.bottom);
    }
    if (page_no == 0) return;
    units_.push_back({start, end, page_no, (around.left + around.right) / 2,
                      (around.top + around.bottom) / 2});
  }

  std::vector<Letter> letters_;
  int marker_ = 0;
  std::vector<TextUnit> units_;
  const TextPiece* before_ = nullptr;
};

}  // namespace

std::vector<TextUnit> units_on_pages(std::span<const char32_t> text, int marker,
                                     std::vector<TextPiece> pieces) {
  for (TextPiece& piece : pieces) {
    piece.start = std::max(piece.start, 0);
    piece.end = std::min(piece.end, static_cast<int>(text.size()));
  }
  std::erase_if(pieces, [](const TextPiece& piece) {
    return piece.start >= piece.end || !is_box(piece.box);
  });
  std::ranges::sort(pieces, {}, &TextPiece::start);
  const auto have_the_same = [](const TextPiece& piece, const TextPiece& next) {
    return next.start < piece.end;
  };
  if (std::ranges::adjacent_find(pieces, have_the_same) != pieces.end()) return {};
  LetterPlaces places(text, marker);
  const std::span<const TextPiece> all = pieces;
  for (size_t first = 0; first < all.size();) {
    size_t last = first + 1;
    while (last < all.size() && all[last].page_no == all[first].page_no) ++last;
    const std::span<const TextPiece> on_page = all.subspan(first, last - first);
    const std::optional<double> line_height = usual_height(on_page);
    for (const TextPiece& piece : on_page) places.add(piece, line_height);
    first = last;
  }
  return std::move(places).units();
}

}  // namespace grparse
