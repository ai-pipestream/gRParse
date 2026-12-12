#include "form_keying/blocks.h"

#include <algorithm>
#include <limits>
#include <map>
#include <set>

#include "form_keying/block_parts.h"
#include "form_keying/geometry.h"
#include "form_keying/text.h"

namespace grparse::form_keying {
namespace blocks {

bool form_area(Label label) {
  return label == Label::kForm || label == Label::kKeyValueRegion;
}

bool table_like(Label label) {
  return label == Label::kTable || label == Label::kDocumentIndex;
}

bool holder(Label label) {
  return form_area(label) || table_like(label) || label == Label::kPicture;
}

double needed_confidence(Label label) {
  switch (label) {
    case Label::kCaption:
    case Label::kFootnote:
    case Label::kFormula:
    case Label::kListItem:
    case Label::kPageFooter:
    case Label::kPageHeader:
    case Label::kPicture:
    case Label::kTable:
    case Label::kText:
      return 0.5;
    case Label::kSectionHeader:
    case Label::kTitle:
    case Label::kCode:
    case Label::kCheckboxSelected:
    case Label::kCheckboxUnselected:
    case Label::kForm:
    case Label::kKeyValueRegion:
    case Label::kDocumentIndex:
      return 0.45;
    case Label::kOther:
      break;
  }
  return std::numeric_limits<double>::infinity();
}

namespace {

// A line belongs to a block that has more than this share of it.
constexpr double kLineShare = 0.2;
// Rounds of closing boxes around lines and merging what then overlaps.
constexpr int kRounds = 3;

Box ordered(const Box& box) {
  return {std::min(box.l, box.r), std::min(box.t, box.b), std::max(box.l, box.r),
          std::max(box.t, box.b)};
}

bool blank(const TextCell& cell) { return strip(cell.text).empty(); }

// Every line to the block that covers most of it.
void assign_lines(std::span<const TextCell> cells, const std::vector<int>& live,
                  std::vector<Block>* blocks) {
  for (size_t at = 0; at < cells.size(); ++at) {
    const TextCell& cell = cells[at];
    if (blank(cell) || cell.box.area() <= 0) continue;
    double most = kLineShare;
    int best = -1;
    for (const int block : live) {
      const double share =
          intersection_over_self(cell.box, (*blocks)[static_cast<size_t>(block)].box);
      if (share > most) {
        most = share;
        best = block;
      }
    }
    if (best >= 0) (*blocks)[static_cast<size_t>(best)].cells.push_back(static_cast<int>(at));
  }
}

// A block's box around its lines.
void close_boxes(std::span<const TextCell> cells, const std::vector<int>& live,
                 std::vector<Block>* blocks) {
  for (const int at : live) {
    Block& block = (*blocks)[static_cast<size_t>(at)];
    if (block.cells.empty()) continue;
    std::vector<Box> boxes;
    for (const int cell : block.cells) boxes.push_back(cells[static_cast<size_t>(cell)].box);
    if (block.label == Label::kCheckboxSelected || block.label == Label::kCheckboxUnselected) {
      boxes.push_back(block.box);
    }
    block.box = enclosing(boxes);
  }
}

// The text blocks of the page, settled; positions in `blocks`.
std::vector<int> settle_text(std::span<const TextCell> cells, std::vector<Block>* blocks) {
  const size_t detections = blocks->size();
  std::vector<int> live;
  for (size_t at = 0; at < detections; ++at) {
    Block& block = (*blocks)[at];
    if (holder(block.label) || !(block.confidence >= needed_confidence(block.label))) continue;
    if (block.label == Label::kTitle) block.label = Label::kSectionHeader;
    live.push_back(static_cast<int>(at));
  }
  assign_lines(cells, live, blocks);
  std::set<int> taken;
  for (const int at : live) {
    // Each line once, should the page list one twice.
    std::vector<int>& held = (*blocks)[static_cast<size_t>(at)].cells;
    std::set<int> seen;
    std::vector<int> once;
    for (const int cell : held) {
      if (seen.insert(cells[static_cast<size_t>(cell)].index).second) once.push_back(cell);
    }
    held = std::move(once);
    taken.insert(seen.begin(), seen.end());
  }
  std::erase_if(live, [&](int at) {
    const Block& block = (*blocks)[static_cast<size_t>(at)];
    return block.cells.empty() && block.label != Label::kFormula;
  });
  // A line no block took is a block of its own.
  int next_id = detections == 0 ? 1 : static_cast<int>(detections);
  for (size_t at = 0; at < cells.size(); ++at) {
    if (taken.contains(cells[at].index) || blank(cells[at])) continue;
    Block loose;
    loose.id = next_id++;
    loose.label = Label::kText;
    loose.confidence = 1.0;
    loose.box = cells[at].box;
    loose.cells.push_back(static_cast<int>(at));
    live.push_back(static_cast<int>(blocks->size()));
    blocks->push_back(std::move(loose));
  }
  size_t before = live.size() + 1;
  for (int round = 0; round < kRounds && before != live.size(); ++round) {
    before = live.size();
    close_boxes(cells, live, blocks);
    live = merge_overlapping(cells, live, Family::kText, blocks);
  }
  return live;
}

}  // namespace
}  // namespace blocks

std::vector<Region> page_blocks(std::span<const Detection> detections,
                                std::span<const TextCell> cells, double page_width,
                                double page_height) {
  using blocks::Block;
  std::vector<Block> all;
  all.reserve(detections.size() + cells.size());
  for (size_t at = 0; at < detections.size(); ++at) {
    Block block;
    block.id = static_cast<int>(at);
    block.label = detections[at].label;
    block.confidence = detections[at].confidence;
    block.box = blocks::ordered(detections[at].box);
    block.detected = block.box;
    all.push_back(std::move(block));
  }
  const std::vector<int> text = blocks::settle_text(cells, &all);
  const std::vector<int> holders =
      blocks::settle_holders(cells, text, page_width * page_height, &all);

  std::map<int, int> parent;
  std::map<int, const Block*> by_id;
  for (const std::vector<int>* settled : {&text, &holders}) {
    for (const int at : *settled) {
      by_id.emplace(all[static_cast<size_t>(at)].id, &all[static_cast<size_t>(at)]);
    }
  }
  for (const auto& [id, block] : by_id) {
    for (const int child : block->children) parent[all[static_cast<size_t>(child)].id] = id;
  }
  std::vector<Region> regions;
  regions.reserve(by_id.size());
  for (const auto& [id, block] : by_id) {
    Region region;
    region.id = id;
    region.label = block->label;
    region.box = block->box;
    std::vector<int> held = block->cells;
    blocks::settle_cells(cells, &held);
    for (const int cell : held) region.cells.push_back(cells[static_cast<size_t>(cell)]);
    if (const auto found = parent.find(id); found != parent.end()) region.parent = found->second;
    regions.push_back(std::move(region));
  }
  return regions;
}

}  // namespace grparse::form_keying
