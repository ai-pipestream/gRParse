#pragma once

// Boxes of one page in a uniform grid, to find the ones near a box without
// comparing it with every one of them: a page's widgets, words and blocks
// are many and small, and each is near few of the others.

#include <span>
#include <vector>

#include "form_keying/types.h"

namespace grparse::pdf_form {

class BoxGrid {
 public:
  BoxGrid() = default;
  explicit BoxGrid(std::span<const form_keying::Box> boxes);

  // The indices, ascending, of every box that may share area with `box`
  // or touch it: each one that does, and some that do not. The caller
  // tests each.
  std::vector<int> near(const form_keying::Box& box) const;

 private:
  // The cell range a box covers, clamped to the grid.
  struct Span {
    int first_column, last_column, first_row, last_row;
  };
  Span span_of(const form_keying::Box& box) const;

  double left_ = 0.0;
  double top_ = 0.0;
  double cell_width_ = 1.0;
  double cell_height_ = 1.0;
  int columns_ = 0;
  int rows_ = 0;
  // Boxes in each cell, row by row; boxes spread over many cells are kept
  // apart in `wide_` and offered for every query, so that one large box
  // costs one entry and not one per cell.
  std::vector<std::vector<int>> cells_;
  std::vector<int> wide_;
};

}  // namespace grparse::pdf_form
