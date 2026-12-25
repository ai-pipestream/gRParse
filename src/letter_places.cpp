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

// A word this many times as high as a line goes over two of them.
constexpr double kTwoLines = 1.5;
// How far inside its box the ends of the lines of a unit are looked for, in
// shares of the page's width.
constexpr double kInside = 0.002;
// How many small letters stand side by side in a square as high as a line.
constexpr double kLettersInHeight = 2.4;
// A word that seems to have more lines than this has several. A long line can
// seem to have more, because its box is higher when the page was fed in a little
// askew.
constexpr double kLineOfWord = 1.25;
constexpr double kLineOfWords = 1.44;

// An own letter is one of a script that puts no spaces between its words.
enum class Kind { kSpace, kSign, kDigit, kLetter, kOwnLetter };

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
  UnitKind unit = UnitKind::kInLine;
  double line_height = 0;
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

// Chinese, Japanese and Korean letters are wide. Thai, Lao, Tibetan, Burmese and
// Khmer ones are not.
bool is_own_letter(char32_t code, int cells) {
  return cells == 2 || (code >= 0x0E00 && code <= 0x109F) || (code >= 0x1780 && code <= 0x17FF);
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
    letter.kind = is_own_letter(code, cells) ? Kind::kOwnLetter : Kind::kLetter;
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
               std::max(before_->box.bottom, piece.box.bottom)}},
             UnitKind::kInLine);
    } else {
      letters_[piece.start].starts_line = true;
    }
    before_ = &piece;
    const double height = piece.box.height();
    const double lines = lines_of(piece);
    const TextUnit all = without_ends(piece);
    if (is_word(all)) {
      if (height > kTwoLines * line_height.value_or(height)) {
        return add_lines(all, UnitKind::kBrokenWord, piece, *line_height);
      }
      if (!line_height.has_value() && lines > kLineOfWord) {
        return add_rows(all, piece, lines);
      }
      return spread(piece, UnitKind::kInLine);
    }
    if (all.start < all.end && lines > kLineOfWords) {
      return add_lines(all, UnitKind::kWordsOnLines, piece,
                       height / std::max(2.0, std::round(lines)));
    }
    spread(piece, piece.is_cell ? UnitKind::kInCell : UnitKind::kInLine);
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
  // How wide the letters of a piece are together.
  double width_of(const TextPiece& piece) const {
    double width = 0;
    for (int at = piece.start; at < piece.end; ++at) width += letters_[at].width;
    return width;
  }

  // About how many lines a piece has. Twice as many letters in a box as wide need
  // twice as many lines, and the box is twice as high then: its height times the
  // letters goes with the square of the lines.
  double lines_of(const TextPiece& piece) const {
    return std::sqrt(piece.box.height() * piece.page_shape * width_of(piece) /
                     (kLettersInHeight * piece.box.width()));
  }

  // Gives each letter of a piece its part of the box.
  void spread(const TextPiece& piece, UnitKind kind) {
    const double whole = width_of(piece);
    const double scale = whole > 0 ? piece.box.width() / whole : 0;
    const bool one_line = kind == UnitKind::kInLine && lines_of(piece) <= kLineOfWord;
    double before = 0;
    for (int at = piece.start; at < piece.end; ++at) {
      Letter& letter = letters_[at];
      letter.box = piece.box;
      letter.box.left = piece.box.left + before * scale;
      before += letter.width;
      letter.box.right = piece.box.left + before * scale;
      letter.page_no = piece.page_no;
      letter.unit = kind;
      letter.line_height = one_line ? piece.box.height() : 0;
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

  // A piece without a marker and without the spaces around it.
  TextUnit without_ends(const TextPiece& piece) const {
    const auto is_space = [this](int at) { return letters_[at].kind == Kind::kSpace; };
    TextUnit all{std::max(piece.start, marker_), piece.end, piece.page_no};
    while (all.start < all.end && is_space(all.start)) ++all.start;
    while (all.start < all.end && is_space(all.end - 1)) --all.end;
    return all;
  }

  // Whether it is a single word. Letters of a script without spaces may be more.
  bool is_word(const TextUnit& all) const {
    for (int at = all.start; at < all.end; ++at) {
      const Kind kind = letters_[at].kind;
      if (kind == Kind::kSpace || kind == Kind::kOwnLetter) return false;
    }
    return all.start < all.end;
  }

  // Adds a unit over lines of this height: at the end of the first and at the
  // start of the last. A cell can be wider than its words, so those are in the
  // middle of both as well.
  void add_lines(TextUnit unit, UnitKind kind, const TextPiece& piece, double line_height) {
    const double middle = (piece.box.left + piece.box.right) / 2;
    unit.kind = kind;
    const auto add = [&](double x, double y) {
      unit.x = x;
      unit.y = y;
      units_.push_back(unit);
    };
    const double first = piece.box.top + line_height / 2;
    const double last = piece.box.bottom - line_height / 2;
    add(piece.box.right - kInside, first);
    if (piece.is_cell) add(middle, first);
    add(piece.box.left + kInside, last);
    if (piece.is_cell) add(middle, last);
  }

  // Adds a word by itself over about so many lines, but not more than half as many
  // as it has letters. Each line can be of any length and at any place, so its
  // rows go from side to side.
  void add_rows(TextUnit unit, const TextPiece& piece, double about) {
    const double most = (unit.end - unit.start) / 2;
    const int lines = static_cast<int>(std::max(2.0, std::min(most, std::round(about))));
    const double half_line = piece.box.height() / lines / 2;
    unit.kind = UnitKind::kWordOverLines;
    unit.x = (piece.box.left + piece.box.right) / 2;
    unit.reach = piece.box.width() / 2;
    for (int row = 1; row < 2 * lines; ++row) {
      unit.y = piece.box.top + row * half_line;
      units_.push_back(unit);
    }
  }

  int end_of_unit(int start) const {
    const Letter& first = letters_[start];
    const auto goes_with_it = [&first](const Letter& letter) {
      switch (first.kind) {
        case Kind::kLetter:
        case Kind::kDigit:
          return letter.kind == first.kind && letter.leftwards == first.leftwards;
        case Kind::kOwnLetter:
          return letter.kind == Kind::kLetter && letter.width == 0;
        default:
          return false;
      }
    };
    int end = start + 1;
    while (end < static_cast<int>(letters_.size()) && goes_with_it(letters_[end]) &&
           !letters_[end].starts_line) {
      ++end;
    }
    return end;
  }

  void add_unit(int start, int end) {
    int page_no = 0;
    TopDownBox around;
    UnitKind kind = UnitKind::kInLine;
    double line_height = 0;
    for (int at = start; at < end; ++at) {
      const Letter& letter = letters_[at];
      if (letter.page_no == 0) continue;
      if (page_no == 0) around = letter.box;
      kind = letter.unit;
      line_height = letter.line_height;
      page_no = letter.page_no;
      around.left = std::min(around.left, letter.box.left);
      around.right = std::max(around.right, letter.box.right);
      around.top = std::min(around.top, letter.box.top);
      around.bottom = std::max(around.bottom, letter.box.bottom);
    }
    if (page_no == 0) return;
    units_.push_back({start, end, page_no, (around.left + around.right) / 2,
                      (around.top + around.bottom) / 2, kind, line_height});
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
