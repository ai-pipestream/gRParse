#pragma once

// The steps of page_blocks() (blocks.h).

#include <optional>
#include <span>
#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying::blocks {

struct Block {
  int id = 0;
  Label label = Label::kOther;
  double confidence = 0.0;
  Box box;
  // Where the detector saw the block, which is where the others look for it
  // however its box has moved since; none for the block of a loose line.
  std::optional<Box> detected;
  // Positions in the page's line list.
  std::vector<int> cells;
  // Positions in the block list.
  std::vector<int> children;
};

// The three families that are merged among their own.
enum class Family { kText, kPicture, kWrapper };

bool form_area(Label label);
bool table_like(Label label);
// Tables, indexes, form areas and pictures: everything that is not text.
bool holder(Label label);

// How sure a detection of `label` must be.
double needed_confidence(Label label);

// Each line once, the first mention kept, in the order of their index.
void settle_cells(std::span<const TextCell> cells, std::vector<int>* held);

// Merges the blocks of `live` (positions in `blocks`) that lie on each
// other; returns the positions left, a merged group at its first member's
// place.
std::vector<int> merge_overlapping(std::span<const TextCell> cells, const std::vector<int>& live,
                                   Family family, std::vector<Block>* blocks);

// Settles the pictures, tables and form areas among the detections and
// gives them the settled text blocks `text` to hold; returns their
// positions: pictures, then tables, then form areas.
std::vector<int> settle_holders(std::span<const TextCell> cells, const std::vector<int>& text,
                                double page_area, std::vector<Block>* blocks);

}  // namespace grparse::form_keying::blocks
