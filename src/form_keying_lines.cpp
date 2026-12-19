#include "form_keying_lines.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <string_view>
#include <utility>

#include "form_keying/geometry.h"
#include "form_keying/text.h"
#include "grparse/document_geometry.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;
namespace fk = form_keying;

// Two pieces are on one line when they share this much of the lower one's
// height, and the space between them is at most this many advances.
constexpr double kSharedHeight = 0.5;
constexpr double kMaxAdvances = 4.0;
// A measured box is a placed word's when they share this much of their union.
constexpr double kSameWord = 0.5;

// The byte offset of every code point of `text`, and of its end.
std::vector<size_t> code_point_offsets(std::string_view text) {
  std::vector<size_t> offsets;
  for (size_t at = 0; at < text.size(); ++at) {
    if ((static_cast<unsigned char>(text[at]) & 0xC0U) != 0x80U) offsets.push_back(at);
  }
  offsets.push_back(text.size());
  return offsets;
}

int code_points(std::string_view text) {
  return static_cast<int>(code_point_offsets(text).size()) - 1;
}

// Whether what is set at `box` (`chars` characters) continues the line of
// what was set at `before`.
bool continues(const fk::Box& before, int before_chars, const fk::Box& box, int chars) {
  const double shared = std::min(before.b, box.b) - std::max(before.t, box.t);
  if (shared < kSharedHeight * std::min(before.height(), box.height())) return false;
  const double advance = std::max(before.width() / before_chars, box.width() / chars);
  const double space = box.l - before.r;
  return -advance <= space && space <= kMaxAdvances * advance;
}

struct Piece {
  int entry = 0;
  std::string_view text;
  fk::Box box;
  int chars = 0;
  // The backend's word for the piece, when it sent one.
  const PageWords::Word* word = nullptr;
};

std::optional<fk::Box> entry_box(const docv1::ProvenanceItem& entry, const PageSpace& space) {
  if (!entry.has_bbox()) return std::nullopt;
  const fk::Box box = keying_box(entry.bbox(), space);
  if (!std::isfinite(box.l + box.t + box.r + box.b) || !(box.area() > 0)) return std::nullopt;
  return box;
}

// The pieces of the item on the page, cut from `source`; nullopt when an
// entry's span does not fit it.
std::optional<std::vector<Piece>> cut(
    const google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>& prov,
    std::string_view source, int page, const PageSpace& space, const PageWords& words) {
  const std::vector<size_t> offsets = code_point_offsets(source);
  const auto count = static_cast<int64_t>(offsets.size()) - 1;
  std::vector<Piece> pieces;
  for (int index = 0; index < prov.size(); ++index) {
    const docv1::ProvenanceItem& entry = prov.Get(index);
    if (entry.page_no() != page) continue;
    const auto box = entry_box(entry, space);
    if (!box.has_value()) continue;
    if (!entry.has_charspan()) return std::nullopt;
    const int64_t start = entry.charspan().start();
    const int64_t end = entry.charspan().end();
    if (start < 0 || end <= start || end > count) return std::nullopt;
    const size_t from = offsets[static_cast<size_t>(start)];
    const size_t to = offsets[static_cast<size_t>(end)];
    const std::string_view text = fk::strip(source.substr(from, to - from));
    if (text.empty()) continue;
    const PageWords::Word* word = words.find(text, *box);
    pieces.push_back({index, text, word == nullptr ? *box : word->box, code_points(text), word});
  }
  return pieces;
}

// The pieces of each line, lines in the order their first pieces come.
std::vector<std::vector<const Piece*>> grouped(const std::vector<Piece>& pieces) {
  std::vector<std::vector<const Piece*>> lines;
  std::map<int, size_t> of_line;
  const Piece* before = nullptr;
  size_t current = 0;
  for (const Piece& piece : pieces) {
    if (piece.word != nullptr) {
      const auto [found, opened] = of_line.try_emplace(piece.word->line, lines.size());
      if (opened) lines.emplace_back();
      current = found->second;
    } else if (before == nullptr || before->word != nullptr ||
               !continues(before->box, before->chars, piece.box, piece.chars)) {
      current = lines.size();
      lines.emplace_back();
    }
    lines[current].push_back(&piece);
    before = &piece;
  }
  std::vector<std::vector<const Piece*>> runs;
  for (auto& line : lines) {
    if (line.front()->word == nullptr) {
      runs.push_back(std::move(line));
      continue;
    }
    // The page's order within a line of the page's words; where the line
    // has words between two of the item's (another block's), it is cut.
    std::ranges::stable_sort(line, {}, [](const Piece* piece) { return piece->word->order; });
    const Piece* last = nullptr;
    for (const Piece* piece : line) {
      if (last == nullptr || piece->word->order > last->word->order + 1) runs.emplace_back();
      runs.back().push_back(piece);
      last = piece;
    }
  }
  return runs;
}

}  // namespace

bool has_font_measures(const pdfv1::TextCell& cell) {
  return cell.has_baseline() && cell.has_ascent() && cell.has_descent() &&
         cell.has_cap_height() && cell.ascent() > 0 && cell.cap_height() > 0 &&
         !(cell.descent() > 0);
}

namespace {

// The cell's box as the keying measures a line: from the height of the
// font's capitals above the baseline down to the same share of its descent
// below. The cell's own box where the backend sent no measures of the font.
pdfv1::BoundingBox measured(const pdfv1::TextCell& cell) {
  pdfv1::BoundingBox box = cell.bbox();
  if (!has_font_measures(cell)) return box;
  const double share = cell.cap_height() / cell.ascent();
  const bool up = box.y1() >= box.y0();
  const double top = cell.baseline() + cell.cap_height();
  const double bottom = cell.baseline() + share * cell.descent();
  box.set_y0(up ? bottom : top);
  box.set_y1(up ? top : bottom);
  return box;
}

}  // namespace

PageWords::PageWords(const std::vector<pdfv1::TextCell>& cells, const PageSpace& space) {
  const pdfv1::TextCell* before = nullptr;
  fk::Box before_box;
  int before_chars = 0;
  int line = -1;
  int order = 0;
  const auto placed = [&space](const pdfv1::BoundingBox& box) {
    const auto [left, top, right, bottom] = space.frame.place(box);
    return fk::Box{left, top, right, bottom};
  };
  const auto usable = [](const fk::Box& box) {
    return std::isfinite(box.l + box.t + box.r + box.b) && box.area() > 0;
  };
  for (const pdfv1::TextCell& cell : cells) {
    const std::string_view text = fk::strip(cell.text());
    if (text.empty()) continue;
    const fk::Box own = placed(cell.bbox());
    if (!usable(own)) continue;
    fk::Box box = placed(measured(cell));
    if (!usable(box)) box = own;
    const int chars = code_points(text);
    // The backend's own lines where it formed them. A word it left without
    // a number (text not set upright, a glyph it could not measure) goes by
    // the space before it, where the contract would end the line: the
    // rotated "Form" beside a form's large number reads "Form 1040" so, and
    // as a line of its own it came after the number.
    const bool same_line = before != nullptr &&
                           (before->has_line() && cell.has_line()
                                ? before->line() == cell.line()
                                : continues(before_box, before_chars, box, chars));
    if (!same_line) ++line;
    by_text_[std::string(text)].push_back({box, own, line, order++});
    before = &cell;
    before_box = box;
    before_chars = chars;
  }
  std::vector<fk::Box> boxes;
  for (const auto& [text, words] : by_text_) {
    if (!fk::lettered(text)) continue;
    for (const Word& word : words) {
      lettered_.push_back({text, word.box, word.order});
      boxes.push_back(word.box);
    }
  }
  lettered_grid_ = BoxGrid(boxes);
}

const PageWords::Word* PageWords::find(std::string_view text, const fk::Box& box) const {
  const auto found = by_text_.find(text);
  if (found == by_text_.end()) return nullptr;
  const Word* best = nullptr;
  double best_share = 0.0;
  for (const Word& word : found->second) {
    const double shared = fk::intersection_area(word.placed, box);
    const double share = shared / (word.placed.area() + box.area() - shared);
    if (share >= kSameWord && share > best_share) {
      best = &word;
      best_share = share;
    }
  }
  return best;
}

std::vector<fk::Box> PageWords::lettered_inside(const fk::Box& box,
                                                std::string_view value) const {
  std::vector<std::pair<int, fk::Box>> found;
  for (const int i : lettered_grid_.near(box)) {
    const Lettered& word = lettered_[static_cast<size_t>(i)];
    if (value.find(word.text) != std::string_view::npos) continue;
    if (fk::intersection_area(word.box, box) >= 0.5 * word.box.area()) {
      found.emplace_back(word.order, word.box);
    }
  }
  std::ranges::sort(found, {}, &std::pair<int, fk::Box>::first);
  std::vector<fk::Box> boxes;
  for (const auto& [order, word] : found) boxes.push_back(word);
  return boxes;
}

fk::Box keying_box(const docv1::BoundingBox& box, const PageSpace& space) {
  const double page_height = space.frame.display_height() * space.scale_y;
  const TopDownBox top_down = top_down_box(box, page_height);
  return {std::min(top_down.left, top_down.right) / space.scale_x,
          std::min(top_down.top, top_down.bottom) / space.scale_y,
          std::max(top_down.left, top_down.right) / space.scale_x,
          std::max(top_down.top, top_down.bottom) / space.scale_y};
}

docv1::BoundingBox document_box(const fk::Box& box, const PageSpace& space) {
  return page_box(std::array<double, 4>{box.l, box.t, box.r, box.b}, space);
}

bool box_on_page(const google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>& prov, int page,
                 const PageSpace& space, fk::Box* box) {
  std::vector<fk::Box> boxes;
  for (const docv1::ProvenanceItem& entry : prov) {
    if (entry.page_no() != page) continue;
    if (const auto found = entry_box(entry, space)) boxes.push_back(*found);
  }
  if (boxes.empty()) return false;
  *box = fk::enclosing(boxes);
  return true;
}

std::vector<PrintedLine> printed_lines(
    const google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>& prov,
    const std::string& orig, const std::string& text, int page, const PageSpace& space,
    const PageWords& words) {
  std::optional<std::vector<Piece>> pieces;
  if (!orig.empty()) pieces = cut(prov, orig, page, space, words);
  if (!pieces.has_value()) pieces = cut(prov, text, page, space, words);
  std::vector<PrintedLine> lines;
  if (!pieces.has_value()) {
    PrintedLine whole;
    if (!box_on_page(prov, page, space, &whole.box)) return lines;
    whole.text = std::string(fk::strip(orig.empty() ? text : orig));
    for (int index = 0; index < prov.size(); ++index) {
      if (prov.Get(index).page_no() == page && entry_box(prov.Get(index), space).has_value()) {
        whole.pieces.push_back(index);
      }
    }
    if (!whole.text.empty()) lines.push_back(std::move(whole));
    return lines;
  }
  for (const std::vector<const Piece*>& group : grouped(*pieces)) {
    PrintedLine line;
    std::vector<fk::Box> boxes;
    int start = 0;
    for (const Piece* piece : group) {
      if (!line.text.empty()) line.text += ' ';
      line.text += piece->text;
      boxes.push_back(piece->box);
      line.pieces.push_back(piece->entry);
      line.spans.emplace_back(start, start + piece->chars);
      start += piece->chars + 1;
    }
    line.box = fk::enclosing(boxes);
    if (group.front()->word != nullptr) {
      line.page_line = group.front()->word->line;
      line.first_word = group.front()->word->order;
      line.last_word = group.back()->word->order;
    }
    lines.push_back(std::move(line));
  }
  return lines;
}

}  // namespace grparse::pdf_form
