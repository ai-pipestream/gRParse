#pragma once

#include <span>
#include <vector>

#include "grparse/document_geometry.h"

namespace grparse {

// A piece of a text as it was read from a page: the code points `start` to
// `end`, and the box they stand in.
struct TextPiece {
  int start = 0;
  int end = 0;
  int page_no = 0;
  TopDownBox box;
};

// A word, a number, a wide letter or a sign of a text: the code points `start`
// to `end`, and where on which page their middle is.
struct TextUnit {
  int start = 0;
  int end = 0;
  int page_no = 0;
  double x = 0;
  double y = 0;
};

// The units of a text in the order they stand. The boxes are as shares of
// their page's sides, and so are the middles.
//
// A piece says nothing about its letters one by one, so they are spread over
// its box by how wide such letters usually are. Letters that no piece has stand
// between the pieces around them. A piece much higher than the others is a word
// broken over two lines; it is one unit and comes twice, with the end of its
// first line and with the start of its second. Two pieces that have the same
// letters contradict each other, and then the text has no units.
std::vector<TextUnit> units_on_pages(std::span<const char32_t> text,
                                     std::vector<TextPiece> pieces);

}  // namespace grparse
