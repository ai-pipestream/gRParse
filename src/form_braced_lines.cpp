#include "form_braced_lines.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "form_area_lines.h"
#include "grparse/document_geometry.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace fk = form_keying;

// A block of the page with its printed lines.
struct Block {
  int item = 0;
  std::vector<PrintedLine> lines;
};

// The byte at code point `index` of `text`; 0 past its end.
char byte_at(const std::string& text, int index) {
  int seen = -1;
  for (const char c : text) {
    if ((static_cast<unsigned char>(c) & 0xC0U) != 0x80U && ++seen == index) return c;
  }
  return 0;
}

// The boxes of the pieces of `line` that are the one character `mark`, and
// through `others` the heights of the rest.
std::vector<fk::Box> marks(const PrintedLine& line, const docv1::TextItemBase& base, char mark,
                           const PageSpace& space, std::vector<double>* others) {
  std::vector<fk::Box> found;
  for (size_t at = 0; at < line.pieces.size() && at < line.spans.size(); ++at) {
    const fk::Box box = keying_box(base.prov(line.pieces[at]).bbox(), space);
    const auto [first, end] = line.spans[at];
    if (end - first == 1 && byte_at(line.text, first) == mark) {
      found.push_back(box);
    } else if (others != nullptr) {
      others->push_back(box.height());
    }
  }
  return found;
}

// The opening brace of a block that spans lines: taller than kBraceLines
// times the middle height of the other pieces of its line.
std::optional<fk::Box> opening_brace(const Block& block, const docv1::TextItemBase& base,
                                     const PageSpace& space) {
  for (const PrintedLine& line : block.lines) {
    std::vector<double> heights;
    const std::vector<fk::Box> braces = marks(line, base, '{', space, &heights);
    if (braces.empty() || heights.empty()) continue;
    std::ranges::sort(heights);
    const double middle = heights[heights.size() / 2];
    for (const fk::Box& brace : braces) {
      if (brace.height() >= kBraceLines * middle) return brace;
    }
  }
  return std::nullopt;
}

bool joins(const docv1::BaseTextItem& item, int page) {
  if (!is_block(item, page) || item.item_case() == docv1::BaseTextItem::kSectionHeader) {
    return false;
  }
  const docv1::DocItemLabel label = text_base_of(item)->label();
  return label != docv1::DOC_ITEM_LABEL_SECTION_HEADER &&
         label != docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED &&
         label != docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED;
}

}  // namespace

void join_braced_lines(docv1::Document* document, const PageItems& items, const PageSpace& space,
                       const PageWords& words, std::set<std::string>* emptied) {
  const int page = items.page();
  std::vector<Block> blocks;
  for (const int index : items.texts(*document)) {
    if (!joins(document->texts(index), page)) continue;
    const docv1::TextItemBase& base = *text_base_of(document->texts(index));
    Block block{index, printed_lines(base.prov(), base.orig(), base.text(), page, space, words)};
    if (!block.lines.empty()) blocks.push_back(std::move(block));
  }
  for (size_t at = 0; at < blocks.size(); ++at) {
    const docv1::BaseTextItem& item = document->texts(blocks[at].item);
    if (item.item_case() != docv1::BaseTextItem::kText || blocks[at].lines.empty()) continue;
    const docv1::TextItemBase whole = item.text().base();
    if (!whole.orig().empty() && whole.orig() != whole.text()) continue;
    const std::optional<fk::Box> brace = opening_brace(blocks[at], whole, space);
    if (!brace.has_value()) continue;
    // The closing brace of the row, where the list ends.
    double limit = std::numeric_limits<double>::infinity();
    for (const Block& other : blocks) {
      const docv1::TextItemBase& base = *text_base_of(document->texts(other.item));
      for (const PrintedLine& line : other.lines) {
        for (const fk::Box& close : marks(line, base, '}', space, nullptr)) {
          const double shared = std::min(close.b, brace->b) - std::max(close.t, brace->t);
          if (close.l > brace->r && shared > 0.5 * brace->height()) {
            limit = std::min(limit, close.l);
          }
        }
      }
    }
    const auto beside = [&](const PrintedLine& line) {
      const double middle = (line.box.t + line.box.b) / 2;
      return middle > brace->t && middle < brace->b && line.box.l > brace->r - 1 &&
             line.box.r < limit + 1;
    };
    // (top, left) of each line beside the brace, with its block.
    std::vector<std::pair<std::pair<double, double>, std::pair<size_t, size_t>>> order;
    for (size_t other = 0; other < blocks.size(); ++other) {
      if (other == at || blocks[other].lines.empty() ||
          !std::ranges::all_of(blocks[other].lines, beside)) {
        continue;
      }
      for (size_t line = 0; line < blocks[other].lines.size(); ++line) {
        const fk::Box& box = blocks[other].lines[line].box;
        order.push_back({{box.t, box.l}, {other, line}});
      }
    }
    if (order.empty()) continue;
    std::ranges::sort(order);
    docv1::TextItemBase* base = mutable_text_base_of(document->mutable_texts(blocks[at].item));
    for (const auto& [place, which] : order) {
      const Block& from = blocks[which.first];
      append_line(from.lines[which.second], *text_base_of(document->texts(from.item)), base);
    }
    for (const auto& [place, which] : order) {
      Block& from = blocks[which.first];
      if (from.lines.empty()) continue;
      from.lines.clear();
      docv1::TextItemBase* gone = mutable_text_base_of(document->mutable_texts(from.item));
      emptied->insert(gone->self_ref());
      gone->clear_text();
      gone->clear_orig();
      gone->clear_prov();
      gone->clear_spans();
    }
    blocks[at].lines = printed_lines(base->prov(), base->orig(), base->text(), page, space, words);
  }
}

}  // namespace grparse::pdf_form
