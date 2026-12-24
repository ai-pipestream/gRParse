#include "letter_places.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string_view>

#include "chunking/token_counter.h"
#include "form_keying/text.h"
#include "render/display_width.h"

namespace grparse {
namespace {

// A piece this many times as high as the usual one goes over two lines.
constexpr double kTwoLines = 1.5;
// How far inside a word broken over two lines its two ends are looked for, in
// shares of the page's width.
constexpr double kInside = 0.002;

enum class Kind { kSpace, kSign, kDigit, kLetter, kWideLetter };

// One code point of a text and what is known about its place.
struct Letter {
  Kind kind = Kind::kSpace;
  // Its usual width, in widths of a small letter.
  double width = 0;
  // The first of a piece that does not go on in the line of the one before.
  bool starts_line = false;
  // The page it stands on; 0 when no piece has it.
  int page_no = 0;
  TopDownBox box;
};

double usual_width(char32_t code, int cells) {
  using namespace std::string_view_literals;
  if (cells != 1) return std::max(cells, 0);
  if (U"iljtfrI.,:;'|!()[]{} "sv.contains(code)) return 0.55;
  if (U"mwMW@%"sv.contains(code)) return 1.5;
  return code >= U'A' && code <= U'Z' ? 1.25 : 1;
}

Letter letter_of(char32_t code) {
  const int cells = render::code_point_width(code);
  Letter letter;
  letter.width = usual_width(code, cells);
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

// Hebrew, Arabic and the scripts beside them.
bool is_written_leftwards(char32_t code) {
  return (code >= 0x0590 && code <= 0x08FF) || (code >= 0xFB1D && code <= 0xFDFF) ||
         (code >= 0xFE70 && code <= 0xFEFF) || (code >= 0x10800 && code <= 0x10FFF) ||
         (code >= 0x1E800 && code <= 0x1EFFF);
}

bool is_box(const TopDownBox& box) {
  return std::isfinite(box.width()) && std::isfinite(box.height());
}

double usual_height(std::span<const TextPiece> pieces) {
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
  explicit LetterPlaces(std::span<const char32_t> text) : text_(text) {
    letters_.reserve(text.size());
    for (const char32_t code : text) letters_.push_back(letter_of(code));
  }

  void add(const TextPiece& piece, double line_height) {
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
    if (piece.box.height() > kTwoLines * line_height) {
      add_broken_word(piece, line_height);
    } else {
      spread(piece);
    }
    before_ = &piece;
  }

  std::vector<TextUnit> units() && {
    const int size = static_cast<int>(letters_.size());
    for (int start = 0; start < size;) {
      const int end = end_of_unit(start);
      if (letters_[start].kind != Kind::kSpace) add_unit(start, end);
      start = end;
    }
    std::ranges::stable_sort(units_, {}, &TextUnit::start);
    return std::move(units_);
  }

 private:
  // Gives each letter of a piece its part of the box.
  void spread(const TextPiece& piece) {
    double whole = 0;
    bool leftwards = false;
    bool lettered = false;
    for (int at = piece.start; at < piece.end; ++at) {
      whole += letters_[at].width;
      if (!lettered && letters_[at].kind == Kind::kLetter) {
        lettered = true;
        leftwards = is_written_leftwards(text_[at]);
      }
    }
    const double scale = whole > 0 ? piece.box.width() / whole : 0;
    double before = 0;
    for (int at = piece.start; at < piece.end; ++at) {
      Letter& letter = letters_[at];
      const double from = before * scale;
      const double to = (before + letter.width) * scale;
      before += letter.width;
      letter.box = piece.box;
      letter.box.left = leftwards ? piece.box.right - to : piece.box.left + from;
      letter.box.right = leftwards ? piece.box.right - from : piece.box.left + to;
      letter.page_no = piece.page_no;
    }
  }

  void add_broken_word(const TextPiece& piece, double line_height) {
    TextUnit word{piece.start, piece.end, piece.page_no};
    while (word.start < word.end && letters_[word.start].kind == Kind::kSpace) ++word.start;
    while (word.start < word.end && letters_[word.end - 1].kind == Kind::kSpace) --word.end;
    if (word.start == word.end) return;
    word.x = piece.box.right - kInside;
    word.y = piece.box.top + line_height / 2;
    units_.push_back(word);
    word.x = piece.box.left + kInside;
    word.y = piece.box.bottom - line_height / 2;
    units_.push_back(word);
  }

  int end_of_unit(int start) const {
    const Kind kind = letters_[start].kind;
    int end = start + 1;
    if (kind != Kind::kLetter && kind != Kind::kDigit) return end;
    while (end < static_cast<int>(letters_.size()) && letters_[end].kind == kind &&
           !letters_[end].starts_line) {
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

  std::span<const char32_t> text_;
  std::vector<Letter> letters_;
  std::vector<TextUnit> units_;
  const TextPiece* before_ = nullptr;
};

}  // namespace

std::vector<TextUnit> units_on_pages(std::span<const char32_t> text,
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
  LetterPlaces places(text);
  const std::span<const TextPiece> all = pieces;
  for (size_t first = 0; first < all.size();) {
    size_t last = first + 1;
    while (last < all.size() && all[last].page_no == all[first].page_no) ++last;
    const std::span<const TextPiece> on_page = all.subspan(first, last - first);
    const double line_height = usual_height(on_page);
    for (const TextPiece& piece : on_page) places.add(piece, line_height);
    first = last;
  }
  return std::move(places).units();
}

}  // namespace grparse
