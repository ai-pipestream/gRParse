#pragma once

// The layout blocks of a page.
//
// A layout detector answers with boxes, each with a label and a confidence.
// They are not yet the blocks of a page: several boxes may cover the same
// text, some cover none, and text may lie outside all of them. page_blocks()
// settles them against the page's text lines into the flat list of regions
// the keying reads.
//
// Blocks of text:
// - a detection less sure than its label asks for is dropped, and a title
//   is a section header;
// - a line goes to the block that covers most of it, more than a fifth, the
//   earlier detection among equals; a block no line went to is dropped
//   unless it is a formula; a line no block took is a text block of its own,
//   as sure as a block can be;
// - a block's box closes around its lines (a check box block also keeps
//   what the detector saw, the drawn box);
// - blocks that lie on each other (their intersection more than 0.8 of
//   their union or of either one) are one block: the one no other of them
//   beats by being surer while not much smaller, the largest such unless a
//   surer one came first; it takes the others' lines. A block finds the
//   others where the detector first saw them, so two blocks made from loose
//   lines never merge. Up to three rounds, since the boxes move.
//
// Pictures, tables and form areas:
// - the same thresholds; a picture over nine tenths of the page is dropped;
//   each kind (pictures; tables and indexes; forms and key-value areas) is
//   merged among its own as above, with their own measures;
// - where two kinds sit on one box (more than 0.8 of their union) and the
//   weaker kind is not surer by 0.1, it goes: a table under an index, a
//   picture under a table or an index, a form area under any of those;
// - a table or a picture holds every text block lying in it (more than 0.8
//   of the block); a form area holds the tables, the pictures and the text
//   blocks no table or picture holds that lie in it, each going to the
//   smallest area that has it. A holder takes its blocks' lines, and a form
//   area's box closes around what it holds.

#include <span>
#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

// One answer of the layout detector, on the page in top-left points.
struct Detection {
  Label label = Label::kOther;
  double confidence = 0.0;
  Box box;
};

// The regions of the page, flat and ordered by id: a detection's id is its
// place in `detections`, the block of a loose line is numbered after the
// last detection (from 1 on a page without detections). Lines without
// text are not read; a region's cells are in the order of their index, and
// its parent is the holder with the greatest id. A detection labelled
// kOther is dropped.
std::vector<Region> page_blocks(std::span<const Detection> detections,
                                std::span<const TextCell> cells, double page_width,
                                double page_height);

}  // namespace grparse::form_keying
