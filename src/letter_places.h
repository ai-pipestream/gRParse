#pragma once

#include <span>
#include <vector>

#include "grparse/document_geometry.h"

namespace grparse {

// A piece of a text as it was read from a page: the code points `start` to
// `end`, and the box they stand in, in shares of the page's sides.
struct TextPiece {
  int start = 0;
  int end = 0;
  int page_no = 0;
  TopDownBox box;
  // How many times as high as wide the page is.
  double page_shape = 1;
  // The box is that of a table cell, which may be wider than its text.
  bool is_cell = false;
};

// What a unit is. The first two have one place, their middle. The others go over
// lines and have several, those on the first line before those on the last.
enum class UnitKind {
  // A word, a number or a sign, or a letter of a script that has no spaces.
  // Hebrew and Latin letters side by side are two words.
  kInLine,
  // The same in a table cell. Its place is right if the cell has one line.
  kInCell,
  // A word that is much higher than the other pieces of the text. Half of its
  // places are on its first line, half on its last.
  kBrokenWord,
  // A word that does not fit in one line of its box. No other pieces are there
  // to say how high a line is. Its places are rows from side to side of the box,
  // half a line apart, from the middle of its first line to the middle of its last.
  kWordOverLines,
  // Some words that do not fit in one line of their box, with places like those
  // of a broken word.
  kWordsOnLines,
};

// The code points `start` to `end` of a text and a place they have on a page, in
// shares of its sides. A unit comes once for each of its places.
struct TextUnit {
  int start = 0;
  int end = 0;
  int page_no = 0;
  double x = 0;
  double y = 0;
  UnitKind kind = UnitKind::kInLine;
  // How high the line around it is, or 0 when its box may have more lines.
  double line_height = 0;
  // How far a row goes to both sides of `x`.
  double reach = 0;
};

// The units of a text in the order they stand.
//
// The first `marker` letters are those of a list item's bullet or number. They
// take their room in the line, but are none of the text, which the units begin
// to count behind them.
//
// A piece says nothing about its letters one by one, so they are spread over
// its box by how wide such letters usually are. The words of a line are read as
// they stand, from left to right, in every writing. Only the letters of a
// Hebrew or Arabic word go the other way. Letters that no piece has stand
// between the pieces around them.
//
// A piece with more letters than fit in one line of its box has several lines.
// Nothing says which letters stand on which of them, so it is one unit. Two
// pieces that have the same letters contradict each other, and then the text has
// no units.
std::vector<TextUnit> units_on_pages(std::span<const char32_t> text, int marker,
                                     std::vector<TextPiece> pieces);

}  // namespace grparse
