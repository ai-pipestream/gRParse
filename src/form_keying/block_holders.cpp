#include <algorithm>
#include <map>
#include <set>
#include <tuple>

#include "form_keying/block_parts.h"
#include "form_keying/geometry.h"

namespace grparse::form_keying::blocks {
namespace {

// A picture over this share of the page is the page, not a picture.
constexpr double kWholePage = 0.90;
// Two kinds on one box: this share of their union, and the weaker kind
// stays only when it is surer by this much.
constexpr double kOneBox = 0.8;
constexpr double kClearlySurer = 0.1;
// A block lies in a holder that has this share of it.
constexpr double kHeld = 0.8;

double over_union(const Box& a, const Box& b) {
  const double shared = intersection_area(a, b);
  const double united = std::fabs(a.l - a.r) * std::fabs(a.t - a.b) +
                        std::fabs(b.l - b.r) * std::fabs(b.t - b.b) - shared;
  return shared / (united + 1e-6);
}

// The weaker blocks that share a box with a stronger one.
void drop_weaker(const std::vector<int>& weaker, const std::vector<int>& stronger,
                 const std::vector<Block>& blocks, std::set<int>* dropped) {
  for (const int loser : weaker) {
    const Block& block = blocks[static_cast<size_t>(loser)];
    for (const int winner : stronger) {
      const Block& other = blocks[static_cast<size_t>(winner)];
      if (over_union(block.box, other.box) <= kOneBox) continue;
      if (block.confidence - other.confidence < kClearlySurer) {
        dropped->insert(loser);
        break;
      }
    }
  }
}

std::vector<int> of_kind(const std::vector<int>& live, const std::vector<Block>& blocks,
                         bool (*kind)(Label)) {
  std::vector<int> found;
  for (const int at : live) {
    if (kind(blocks[static_cast<size_t>(at)].label)) found.push_back(at);
  }
  return found;
}

bool picture(Label label) { return label == Label::kPicture; }
bool plain_table(Label label) { return label == Label::kTable; }
bool index(Label label) { return label == Label::kDocumentIndex; }

// Gives `block` its children: their lines are its lines, and a form area's
// box closes around them.
void hold(std::span<const TextCell> cells, int at, std::vector<int> children,
          std::vector<Block>* blocks) {
  if (children.empty()) return;
  Block& block = (*blocks)[static_cast<size_t>(at)];
  if (form_area(block.label)) {
    std::vector<Box> boxes;
    for (const int child : children) boxes.push_back((*blocks)[static_cast<size_t>(child)].box);
    block.box = enclosing(boxes);
  }
  block.cells.clear();
  for (const int child : children) {
    const std::vector<int>& held = (*blocks)[static_cast<size_t>(child)].cells;
    block.cells.insert(block.cells.end(), held.begin(), held.end());
  }
  settle_cells(cells, &block.cells);
  block.children = std::move(children);
}

// The form area `block` lies in: the smallest, then the surest, then the
// first detected; -1 for none.
int area_around(const Block& block, const std::vector<int>& areas,
                const std::vector<Block>& blocks) {
  int found = -1;
  std::tuple<double, double, int> least;
  for (const int at : areas) {
    const Block& area = blocks[static_cast<size_t>(at)];
    if (!(intersection_over_self(block.box, area.box) > kHeld)) continue;
    const std::tuple<double, double, int> rank{area.box.area(), -area.confidence, area.id};
    if (found < 0 || rank < least) {
      found = at;
      least = rank;
    }
  }
  return found;
}

}  // namespace

std::vector<int> settle_holders(std::span<const TextCell> cells, const std::vector<int>& text,
                                double page_area, std::vector<Block>* blocks) {
  std::vector<int> live;
  for (size_t at = 0; at < blocks->size(); ++at) {
    const Block& block = (*blocks)[at];
    if (!block.detected.has_value() || !holder(block.label) ||
        !(block.confidence >= needed_confidence(block.label))) {
      continue;
    }
    if (page_area > 0 && block.label == Label::kPicture &&
        block.box.area() / page_area > kWholePage) {
      continue;
    }
    live.push_back(static_cast<int>(at));
  }
  std::vector<int> pictures =
      merge_overlapping(cells, of_kind(live, *blocks, picture), Family::kPicture, blocks);
  std::vector<int> tables =
      merge_overlapping(cells, of_kind(live, *blocks, table_like), Family::kWrapper, blocks);
  std::vector<int> areas =
      merge_overlapping(cells, of_kind(live, *blocks, form_area), Family::kWrapper, blocks);

  // Two kinds on one box.
  std::set<int> dropped;
  const std::vector<int> plain = of_kind(tables, *blocks, plain_table);
  const std::vector<int> indexes = of_kind(tables, *blocks, index);
  drop_weaker(plain, indexes, *blocks, &dropped);
  std::vector<int> structured = plain;
  structured.insert(structured.end(), indexes.begin(), indexes.end());
  drop_weaker(pictures, structured, *blocks, &dropped);
  structured.insert(structured.end(), pictures.begin(), pictures.end());
  std::erase_if(structured, [&](int at) { return dropped.contains(at); });
  drop_weaker(areas, structured, *blocks, &dropped);
  for (std::vector<int>* kind : {&pictures, &tables, &areas}) {
    std::erase_if(*kind, [&](int at) { return dropped.contains(at); });
  }

  // Tables and pictures hold the text in them.
  std::vector<int> nested = tables;
  nested.insert(nested.end(), pictures.begin(), pictures.end());
  std::set<int> held_text;
  for (const int at : nested) {
    std::vector<int> children;
    for (const int block : text) {
      if (intersection_over_self((*blocks)[static_cast<size_t>(block)].box,
                                 (*blocks)[static_cast<size_t>(at)].box) > kHeld) {
        children.push_back(block);
      }
    }
    held_text.insert(children.begin(), children.end());
    hold(cells, at, std::move(children), blocks);
  }
  // Form areas hold the rest: the text first, then the tables and pictures.
  std::map<int, std::vector<int>> children_of;
  for (const int block : text) {
    if (held_text.contains(block)) continue;
    const int area = area_around((*blocks)[static_cast<size_t>(block)], areas, *blocks);
    if (area >= 0) children_of[area].push_back(block);
  }
  for (const int block : nested) {
    const int area = area_around((*blocks)[static_cast<size_t>(block)], areas, *blocks);
    if (area >= 0) children_of[area].push_back(block);
  }
  for (const int area : areas) hold(cells, area, std::move(children_of[area]), blocks);

  std::vector<int> settled = std::move(pictures);
  settled.insert(settled.end(), tables.begin(), tables.end());
  settled.insert(settled.end(), areas.begin(), areas.end());
  return settled;
}

}  // namespace grparse::form_keying::blocks
