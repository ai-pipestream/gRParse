#include "form_keying/leaders.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <string_view>

#include "form_keying/geometry.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace {

// The dots of a leader piece: `text` is dots alone, or dots and then one
// word with a digit in it. 0 when it is anything else.
int leader_dots(std::string_view text) {
  const std::vector<std::string_view> words = split(text);
  int dots = 0;
  for (size_t i = 0; i < words.size(); ++i) {
    const std::string_view word = words[i];
    if (std::ranges::all_of(word, [](char c) { return c == '.'; })) {
      dots += static_cast<int>(word.size());
      continue;
    }
    const bool number = std::ranges::any_of(
        word, [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; });
    if (!number || i + 1 != words.size()) return 0;
  }
  return dots;
}

}  // namespace

Leaders::Leaders(const std::vector<KeyText>& key_texts, double h) : h_(h) {
  std::set<int> seen;
  for (const KeyText& key_text : key_texts) {
    if (key_text.atoms.size() != 1) continue;
    const int dots = leader_dots(key_text.text);
    if (dots == 0 || !seen.insert(key_text.atoms.sorted().front()).second) continue;
    pieces_.push_back({key_text.box, dots});
  }
  std::ranges::sort(pieces_, [](const Piece& a, const Piece& b) { return a.box.l < b.box.l; });
}

bool Leaders::ties(const Box& key_text, const Box& value) const {
  const double step = kLeaderStep * h_;
  double end = key_text.r;
  int dots = 0;
  for (const Piece& piece : pieces_) {
    if (piece.box.l < end || piece.box.r > value.l) continue;
    if (y_overlap(piece.box, value) < 0.5 * piece.box.height()) continue;
    if (piece.box.l - end > step) return false;
    end = piece.box.r;
    dots += piece.dots;
  }
  return dots >= 2 && value.l - end <= step;
}

}  // namespace grparse::form_keying
