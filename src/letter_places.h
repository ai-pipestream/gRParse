#pragma once

#include <span>
#include <vector>

#include "grparse/document_geometry.h"

namespace grparse {

// A word this many times as high as a line goes over two of them.
inline constexpr double kTwoLines = 1.5;

// A piece of a text as it was read from a page: the code points `start` to
// `end`, and the box they stand in.
struct TextPiece {
  int start = 0;
  int end = 0;
  int page_no = 0;
  TopDownBox box;
};

// A word, a number, a wide letter or a sign of a text: the code points `start`
// to `end`, and where on which page their middle is. Hebrew and Latin letters
// side by side are two words.
struct TextUnit {
  int start = 0;
  int end = 0;
  int page_no = 0;
  double x = 0;
  double y = 0;
  // How high a word is that may be broken over lines or not; 0 for all else.
  double maybe_lines = 0;
};

// The units of a text in the order they stand. The boxes are as shares of
// their page's sides, and so are the middles.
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
// A word much higher than the other pieces is broken over two lines. It is one
// unit and comes twice, with the end of its first line and with the start of
// its second. Where a page has only one or two pieces of a text, nothing says
// how high a line is. There a word comes as one that may be broken, twice, and
// then as the units of one line. Two pieces that have the same letters
// contradict each other, and then the text has no units.
std::vector<TextUnit> units_on_pages(std::span<const char32_t> text, int marker,
                                     std::vector<TextPiece> pieces);

}  // namespace grparse
