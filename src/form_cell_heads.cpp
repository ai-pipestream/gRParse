#include "form_cell_heads.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <tuple>
#include <vector>

#include "form_area_lines.h"
#include "form_keying/rules.h"
#include "grparse/document_assembly.h"
#include "grparse/document_geometry.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace fk = form_keying;

// A plain block of the page with its printed lines.
struct Block {
  int item = 0;
  std::vector<PrintedLine> lines;
  // The printed cell around its first line; nullopt when rules do not
  // close around it.
  std::optional<fk::Box> cell;
};

// A paragraph without a marker: not a heading, and not a check box label,
// which names its check box.
bool plain(const docv1::BaseTextItem& item, int page) {
  if (item.item_case() != docv1::BaseTextItem::kText || !is_block(item, page)) return false;
  const docv1::TextItemBase& base = item.text().base();
  return base.label() != docv1::DOC_ITEM_LABEL_SECTION_HEADER &&
         base.label() != docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED &&
         base.label() != docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED && base.children().empty() &&
         (base.orig().empty() || base.orig() == base.text());
}

bool inside(const fk::Box& box, const fk::Box& cell) {
  const double x = (box.l + box.r) / 2;
  const double y = (box.t + box.b) / 2;
  return cell.l <= x && x <= cell.r && cell.t <= y && y <= cell.b;
}

bool same_edge(double a, double b) { return std::fabs(a - b) <= kCellEdge; }

// Shorter marks are ticks, dots or glyph parts, not cell borders.
constexpr double kMinLength = 5.0;

// The thin boxes of `boxes` as rules: pieces within kCellEdge of one line
// that touch or overlap along it, or are apart by no more than a crossing
// rule's width, are one rule. (form_keying::rules_of joins the pieces of a
// line wherever they are, which suits a table's grid and not a page of
// separate boxes.)
std::vector<fk::Rule> cell_rules(std::span<const fk::Box> boxes) {
  std::vector<fk::Rule> pieces;
  for (const fk::Box& box : boxes) {
    if (box.height() <= fk::kThin && box.width() >= kMinLength) {
      pieces.push_back({true, (box.t + box.b) / 2, box.l, box.r});
    } else if (box.width() <= fk::kThin && box.height() >= kMinLength) {
      pieces.push_back({false, (box.l + box.r) / 2, box.t, box.b});
    }
  }
  std::ranges::sort(pieces, [](const fk::Rule& a, const fk::Rule& b) {
    return std::tie(a.horizontal, a.at, a.start, a.end) <
           std::tie(b.horizontal, b.at, b.start, b.end);
  });
  std::vector<fk::Rule> rules;
  for (size_t first = 0; first < pieces.size();) {
    // The pieces of one line, in the order they start.
    size_t last = first;
    while (last < pieces.size() && pieces[last].horizontal == pieces[first].horizontal &&
           pieces[last].at - pieces[first].at <= kCellEdge) {
      ++last;
    }
    std::sort(pieces.begin() + static_cast<std::ptrdiff_t>(first),
              pieces.begin() + static_cast<std::ptrdiff_t>(last),
              [](const fk::Rule& a, const fk::Rule& b) { return a.start < b.start; });
    for (size_t at = first; at < last; ++at) {
      if (at > first && pieces[at].start <= rules.back().end + fk::kThin) {
        rules.back().end = std::max(rules.back().end, pieces[at].end);
      } else {
        rules.push_back(pieces[at]);
      }
    }
    first = last;
  }
  return rules;
}

int32_t code_points(const std::string& text) {
  return static_cast<int32_t>(utf8_codepoint_count(text));
}

// Puts `head`, the one line of `from`, before the lines of `base`.
void put_before(const PrintedLine& head, const docv1::TextItemBase& from,
                const std::vector<PrintedLine>& lines, docv1::TextItemBase* base) {
  const docv1::TextItemBase whole = *base;
  const PrintedLine* const first[] = {&head};
  keep_lines(first, from, base);
  for (const PrintedLine& line : lines) append_line(line, whole, base);
  // Runs count the text they were set in: kept where the lines are it.
  if (head.text == from.text()) {
    for (const docv1::InlineSpan& run : from.spans()) *base->add_spans() = run;
  }
  const int32_t shift = code_points(head.text) + 1;
  if (!base->text().ends_with(" " + whole.text())) return;
  for (docv1::InlineSpan run : whole.spans()) {
    run.mutable_range()->set_start(run.range().start() + shift);
    run.mutable_range()->set_end(run.range().end() + shift);
    *base->add_spans() = std::move(run);
  }
}

}  // namespace

void join_cell_heads(docv1::Document* document, int page, const PageSpace& space,
                     const PageWords& words, std::span<const fk::Box> fields,
                     std::span<const fk::Box> rule_boxes, std::set<std::string>* emptied) {
  const std::vector<fk::Rule> rules = cell_rules(rule_boxes);
  if (rules.empty()) return;
  fk::Box frame;
  bool any = false;
  for (const fk::Rule& rule : rules) {
    const fk::Box box = rule.horizontal ? fk::Box{rule.start, rule.at, rule.end, rule.at}
                                        : fk::Box{rule.at, rule.start, rule.at, rule.end};
    frame = any ? fk::Box{std::min(frame.l, box.l), std::min(frame.t, box.t),
                          std::max(frame.r, box.r), std::max(frame.b, box.b)}
                : box;
    any = true;
  }

  std::vector<Block> blocks;
  for (int index = 0; index < document->texts_size(); ++index) {
    if (!is_block(document->texts(index), page)) continue;
    const docv1::TextItemBase& base = *text_base_of(document->texts(index));
    Block block{index,
                printed_lines(base.prov(), base.orig(), base.text(), page, space, words), {}};
    if (block.lines.empty()) continue;
    block.cell = fk::printed_cell(block.lines.front().box, rules, frame);
    blocks.push_back(std::move(block));
  }
  const auto holds_a_field = [&](const fk::Box& cell) {
    return std::ranges::any_of(fields, [&](const fk::Box& field) { return inside(field, cell); });
  };
  // The blocks with a line in `cell`; `all` says whether every line of
  // each of them is in it.
  const auto blocks_in = [&](const fk::Box& cell, bool* all) {
    std::vector<size_t> found;
    *all = true;
    for (size_t at = 0; at < blocks.size(); ++at) {
      const auto in = [&](const PrintedLine& line) { return inside(line.box, cell); };
      if (std::ranges::none_of(blocks[at].lines, in)) continue;
      found.push_back(at);
      if (!std::ranges::all_of(blocks[at].lines, in)) *all = false;
    }
    return found;
  };

  for (size_t at = 0; at < blocks.size(); ++at) {
    const Block& head = blocks[at];
    if (head.lines.size() != 1 || !head.cell.has_value() ||
        !plain(document->texts(head.item), page)) {
      continue;
    }
    const docv1::TextItemBase& from = document->texts(head.item).text().base();
    const fk::Box& upper = *head.cell;
    bool whole = true;
    if (holds_a_field(upper) || blocks_in(upper, &whole).size() != 1 || !whole) continue;
    // The cell right under the head's.
    const PrintedLine& line = head.lines.front();
    const fk::Box probe{line.box.l, upper.b + kCellEdge, line.box.r,
                        upper.b + kCellEdge + line.box.height()};
    const std::optional<fk::Box> lower = fk::printed_cell(probe, rules, frame);
    if (!lower.has_value() || !same_edge(lower->t, upper.b) || !same_edge(lower->l, upper.l) ||
        !same_edge(lower->r, upper.r) || !holds_a_field(*lower)) {
      continue;
    }
    const std::vector<size_t> under = blocks_in(*lower, &whole);
    if (under.size() != 1 || !whole || !plain(document->texts(blocks[under.front()].item), page)) {
      continue;
    }
    Block& label = blocks[under.front()];
    // The label starts the lower cell, as the head's next line would.
    if (label.lines.front().box.t - upper.b > kHeadReach * line.box.height()) continue;
    docv1::TextItemBase* base = document->mutable_texts(label.item)->mutable_text()->mutable_base();
    put_before(line, from, label.lines, base);
    docv1::TextItemBase* gone = document->mutable_texts(head.item)->mutable_text()->mutable_base();
    emptied->insert(gone->self_ref());
    gone->clear_text();
    gone->clear_orig();
    gone->clear_prov();
    gone->clear_spans();
    // The label is read anew where another head stands over it.
    label.lines = printed_lines(base->prov(), base->orig(), base->text(), page, space, words);
    blocks[at].lines.clear();
  }
}

}  // namespace grparse::pdf_form
