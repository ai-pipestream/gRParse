#include "page_words.h"

#include <algorithm>
#include <numeric>
#include <utility>

#include "chunking/token_counter.h"
#include "page_letters.h"

namespace grparse {
namespace {

// How many letters two readings have to agree on, the words' own and those
// around them, for the words to be the same ones. Where texts end sooner, as
// many as there are.
constexpr size_t kSureLetters = 12;

// How many letters on each side are compared to tell equal words apart.
constexpr size_t kSurroundings = 48;

// How many letters the positions are sorted by, which narrows a search down to
// the places that begin like the words.
constexpr size_t kSortedLetters = 12;

// How many letters and boxes are compared for all links of a page. That takes
// some 100,000 on a page with many links. But a page can also be one word ten
// thousand times over, with a link on each.
constexpr size_t kMostCompared = 10'000'000;

// How much of the shorter of two sides they must share for two boxes to hold
// the same text. The boxes of neighbouring lines overlap a little.
constexpr double kSharedSide = 0.25;

bool share_side(double from, double to, double other_from, double other_to) {
  const double shared = std::min(to, other_to) - std::max(from, other_from);
  return shared > 0 && shared >= kSharedSide * std::min(to - from, other_to - other_from);
}

bool share_text(const TopDownBox& box, const TopDownBox& other) {
  return share_side(box.left, box.right, other.left, other.right) &&
         share_side(box.top, box.bottom, other.top, other.bottom);
}

// Which of `places` agrees best, as `agreement` says for each. None when no
// place agrees, or when two agree equally well.
template <typename Agreeing>
std::optional<size_t> best_of(std::span<const uint32_t> places, Agreeing agreement) {
  decltype(agreement(0)) best;
  std::optional<size_t> found;
  for (const uint32_t at : places) {
    const auto here = agreement(at);
    if (!here.has_value() || here < best) continue;
    found = here == best ? std::nullopt : std::optional<size_t>(at);
    best = here;
  }
  return found;
}

}  // namespace

// How well two readings agree around equal words: how many letters are the
// same on both sides, and then at how many places among them a text ends in
// both.
struct PageWords::Agreement {
  size_t letters = 0;
  int ends = 0;
  auto operator<=>(const Agreement&) const = default;
};

// The same on one side of the words.
struct PageWords::Side {
  size_t letters = 0;
  int ends = 0;
  // A text ends there before the readings differ.
  bool over = false;
  // How many letters were looked at.
  size_t compared = 0;
};

void PageWords::add(std::string_view text, std::vector<TopDownBox> boxes) {
  PageLetters read(text);
  const auto number = static_cast<uint32_t>(texts_.size());
  letters_ += read.letters;
  for (const size_t point : read.at) origins_.push_back({number, static_cast<uint32_t>(point)});
  sorted_.clear();

  const auto ink = [](char32_t point) { return !chunking::is_wordish_whitespace(point); };
  const auto first = std::ranges::find_if(read.points, ink);
  const auto last = std::ranges::find_last_if(read.points, ink).begin();
  Text& added = texts_.emplace_back();
  added.ink_start = static_cast<size_t>(first - read.points.begin());
  added.ink_end = last == read.points.end() ? added.ink_start
                                            : static_cast<size_t>(last - read.points.begin()) + 1;
  added.points = std::move(read.points);
  added.boxes = std::move(boxes);
  added.letters_end = letters_.size();
}

std::vector<TextPart> PageWords::find_in(PageWords& other, const TextPart& words) {
  const size_t first = letter_from(words.text, words.start);
  const size_t after = letter_from(words.text, words.end);
  if (first >= after || compared_ > kMostCompared) return {};
  const size_t size = after - first;
  const std::u32string_view letters = std::u32string_view(letters_).substr(first, size);
  const std::optional<size_t> found = best_of(
      other.starts_of(letters), [&](size_t at) { return agreement(first, other, at, size); });
  if (!found.has_value()) return {};
  const std::optional<size_t> theirs = best_of(
      starts_of(letters), [&](size_t at) { return agreement(at, other, *found, size); });
  // The words may be anywhere when not all places were looked at.
  if (theirs != first || compared_ > kMostCompared) return {};

  // The brackets and signs around the letters are part of the words where
  // both readings have them.
  std::vector<TextPart> parts = other.parts_of(*found, size);
  const std::vector<char32_t>& points = texts_[words.text].points;
  TextPart& head = parts.front();
  const std::vector<char32_t>& before = other.texts_[head.text].points;
  for (size_t point = origins_[first].point;
       point > words.start && head.start > 0 && before[head.start - 1] == points[point - 1];
       --point) {
    --head.start;
  }
  TextPart& tail = parts.back();
  const std::vector<char32_t>& behind = other.texts_[tail.text].points;
  for (size_t point = after_accents(points, size_t{origins_[after - 1].point} + 1);
       point < std::min(words.end, points.size()) && tail.end < behind.size() &&
       behind[tail.end] == points[point];
       ++point) {
    ++tail.end;
  }
  return parts;
}

bool PageWords::is_whole(const TextPart& part) const {
  const Text& text = texts_[part.text];
  return part.start <= text.ink_start && part.end >= text.ink_end;
}

// Where the letters begin like these.
std::span<const uint32_t> PageWords::starts_of(std::u32string_view letters) {
  const auto from = [this](size_t count) {
    return [this, count](uint32_t at) { return std::u32string_view(letters_).substr(at, count); };
  };
  if (sorted_.empty()) {
    sorted_.resize(letters_.size());
    std::iota(sorted_.begin(), sorted_.end(), uint32_t{0});
    std::ranges::sort(sorted_, {}, from(kSortedLetters));
  }
  const std::u32string_view beginning = letters.substr(0, kSortedLetters);
  return std::ranges::equal_range(sorted_, beginning, {}, from(beginning.size()));
}

// The first letter of a text that comes from `point` or a code point after
// it, or the first of the next text.
size_t PageWords::letter_from(size_t text, size_t point) const {
  const Origin origin{static_cast<uint32_t>(text), static_cast<uint32_t>(point)};
  return static_cast<size_t>(std::ranges::lower_bound(origins_, origin) - origins_.begin());
}

// Whether a letter is the last of its text in the direction of `step`.
bool PageWords::ends_text(size_t letter, int step) const {
  const size_t next = letter + step;
  return next >= origins_.size() || origins_[next].text != origins_[letter].text;
}

// Whether a word stands on both sides of the place before a letter.
bool PageWords::splits_word(size_t letter) const {
  return letter > 0 && letter < origins_.size() && !ends_text(letter, -1) &&
         are_joined(texts_[origins_[letter].text].points, origins_[letter - 1].point,
                    origins_[letter].point);
}

// The code points the letters come from, a part for each text.
std::vector<TextPart> PageWords::parts_of(size_t at, size_t size) const {
  std::vector<TextPart> parts;
  for (const size_t after = at + size; at < after;) {
    const size_t number = origins_[at].text;
    const Text& text = texts_[number];
    const size_t next = std::min(text.letters_end, after);
    parts.push_back({number, origins_[at].point,
                     after_accents(text.points, size_t{origins_[next - 1].point} + 1)});
    at = next;
  }
  return parts;
}

// Nothing when these are not the same words.
std::optional<PageWords::Agreement> PageWords::agreement(size_t at, const PageWords& other,
                                                         size_t other_at, size_t size) {
  if (compared_ > kMostCompared) return std::nullopt;
  compared_ += size;
  if (letters_.compare(at, size, other.letters_, other_at, size) != 0 ||
      !share_place(at, other, other_at, size)) {
    return std::nullopt;
  }
  const Side left = side(at, other, other_at, -1);
  const Side right = side(at + size - 1, other, other_at + size - 1, 1);
  compared_ += left.compared + right.compared;
  // The other word is longer, as "Table 23" is than "Table 2".
  const auto is_longer = [&](const Side& around, size_t start) {
    return around.letters == 0 && other.splits_word(other_at + start) && !splits_word(at + start);
  };
  if (is_longer(left, 0) || is_longer(right, size)) return std::nullopt;
  const Agreement around{left.letters + right.letters, left.ends + right.ends};
  if (size + around.letters < kSureLetters && !(left.over && right.over)) return std::nullopt;
  return around;
}

// Whether the letters stand in the same place, whichever texts they are in.
bool PageWords::share_place(size_t at, const PageWords& other, size_t other_at, size_t size) {
  for (size_t done = 0; done < size;) {
    const Text& text = texts_[origins_[at + done].text];
    const Text& there = other.texts_[other.origins_[other_at + done].text];
    compared_ += text.boxes.size() * there.boxes.size();
    const bool shared = std::ranges::any_of(text.boxes, [&](const TopDownBox& box) {
      return std::ranges::any_of(there.boxes,
                                 [&](const TopDownBox& place) { return share_text(box, place); });
    });
    if (!shared) return false;
    done = std::min(text.letters_end - at, there.letters_end - other_at);
  }
  return true;
}

// Follows both readings away from equal words, `step` by `step`, from their
// outermost letters.
PageWords::Side PageWords::side(size_t at, const PageWords& other, size_t other_at,
                                int step) const {
  Side side;
  // How many letters were the same when a text last ended.
  std::optional<size_t> text_end;
  while (side.letters < kSurroundings) {
    const bool ends = ends_text(at, step);
    const bool other_ends = other.ends_text(other_at, step);
    if (ends || other_ends) text_end = side.letters;
    if (ends && other_ends) ++side.ends;
    at += step;
    other_at += step;
    ++side.compared;
    if (at >= letters_.size() || other_at >= other.letters_.size() ||
        letters_[at] != other.letters_[other_at]) {
      // The text that comes next need not be the one that goes on there.
      side.over = text_end.has_value();
      side.letters = text_end.value_or(side.letters);
      return side;
    }
    ++side.letters;
  }
  return side;
}

}  // namespace grparse
