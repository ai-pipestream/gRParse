#pragma once

// The leaders of a page: dots printed along a line from the end of a text
// to the field that text asks for (AssignOptions::leader_labels).
//
//   48  Total other expenses. Enter here and on line 27b . . . . . 48 [    ]

#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

// How far apart two pieces of one leader stand at most, and how far its
// first piece from the text before it and its last from the field after
// it, in line heights. The dots of a leader are set about two line heights
// apart.
inline constexpr double kLeaderStep = 3.0;

class Leaders {
 public:
  Leaders() = default;
  // The pieces of leaders among `key_texts`: a text of one block that is
  // dots alone, or dots and then one word with a digit in it (the number
  // of the line, printed again before its box). `h` is the page's line
  // height.
  Leaders(const std::vector<KeyText>& key_texts, double h);

  // Whether a leader runs from the end of a text at `key_text` to the
  // field at `value`: pieces on the field's line that start after the text
  // and end before the field, two dots or more in all, the first no
  // farther than kLeaderStep line heights after the text, each no farther
  // after the one before it, and the field no farther after the last.
  bool ties(const Box& key_text, const Box& value) const;

 private:
  struct Piece {
    Box box;
    int dots = 0;
  };
  // In reading order along the line.
  std::vector<Piece> pieces_;
  double h_ = 0.0;
};

}  // namespace grparse::form_keying
