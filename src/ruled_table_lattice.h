#pragma once

// The cells of a ruled lattice: elementary boxes between neighbouring grid
// lines, joined wherever no rule separates them.

#include <cstddef>
#include <optional>
#include <vector>

namespace grparse::ruled_table {

// One drawn cell. `row`, `col` and the spans count the grid lines that
// bound at least one cell; `first_*` and `last_*` index the lattice's own
// lines, for the cell's box.
struct Cell {
  size_t row = 0;
  size_t col = 0;
  size_t row_span = 1;
  size_t col_span = 1;
  size_t first_x = 0;
  size_t last_x = 0;
  size_t first_y = 0;
  size_t last_y = 0;
};

class Lattice {
 public:
  // rows x cols elementary boxes, every side ruled until opened.
  Lattice(size_t rows, size_t cols);

  // No rule between the box and its right or lower neighbour.
  void open_right(size_t row, size_t col);
  void open_below(size_t row, size_t col);

  // The drawn cells in row-major order of their first box, or nullopt when
  // some joined area is not a rectangle. Sets rows() and cols() to the
  // number of grid bands left once lines that bound no cell are dropped.
  std::optional<std::vector<Cell>> cells();

  size_t rows() const { return kept_rows_; }
  size_t cols() const { return kept_cols_; }

 private:
  size_t find(size_t box);
  void join(size_t a, size_t b);

  size_t rows_;
  size_t cols_;
  size_t kept_rows_ = 0;
  size_t kept_cols_ = 0;
  std::vector<size_t> parent_;
};

}  // namespace grparse::ruled_table
