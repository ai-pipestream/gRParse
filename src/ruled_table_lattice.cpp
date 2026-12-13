#include "ruled_table_lattice.h"

#include <algorithm>
#include <map>
#include <numeric>

namespace grparse::ruled_table {

Lattice::Lattice(size_t rows, size_t cols) : rows_(rows), cols_(cols), parent_(rows * cols) {
  std::iota(parent_.begin(), parent_.end(), size_t{0});
}

size_t Lattice::find(size_t box) {
  while (parent_[box] != box) {
    parent_[box] = parent_[parent_[box]];
    box = parent_[box];
  }
  return box;
}

void Lattice::join(size_t a, size_t b) {
  a = find(a);
  b = find(b);
  // The smaller index stays the root, so a cell is named by its first box.
  if (a != b) parent_[std::max(a, b)] = std::min(a, b);
}

void Lattice::open_right(size_t row, size_t col) {
  join(row * cols_ + col, row * cols_ + col + 1);
}

void Lattice::open_below(size_t row, size_t col) {
  join(row * cols_ + col, (row + 1) * cols_ + col);
}

std::optional<std::vector<Cell>> Lattice::cells() {
  struct Extent {
    size_t top = 0;
    size_t left = 0;
    size_t bottom = 0;
    size_t right = 0;
    size_t boxes = 0;
  };
  std::map<size_t, Extent> extents;
  for (size_t row = 0; row < rows_; ++row) {
    for (size_t col = 0; col < cols_; ++col) {
      const size_t root = find(row * cols_ + col);
      auto [found, added] = extents.try_emplace(root, Extent{row, col, row, col, 0});
      Extent& extent = found->second;
      extent.top = std::min(extent.top, row);
      extent.left = std::min(extent.left, col);
      extent.bottom = std::max(extent.bottom, row);
      extent.right = std::max(extent.right, col);
      ++extent.boxes;
    }
  }
  // Grid lines that still bound a cell; the others ran through joined
  // boxes only.
  std::vector<bool> x_kept(cols_ + 1, false);
  std::vector<bool> y_kept(rows_ + 1, false);
  for (const auto& [root, extent] : extents) {
    const size_t area = (extent.bottom - extent.top + 1) * (extent.right - extent.left + 1);
    if (area != extent.boxes) return std::nullopt;
    x_kept[extent.left] = true;
    x_kept[extent.right + 1] = true;
    y_kept[extent.top] = true;
    y_kept[extent.bottom + 1] = true;
  }
  // Band index of each kept line.
  std::vector<size_t> x_band(cols_ + 1, 0);
  std::vector<size_t> y_band(rows_ + 1, 0);
  size_t bands = 0;
  for (size_t line = 0; line <= cols_; ++line) {
    x_band[line] = bands;
    if (x_kept[line]) ++bands;
  }
  kept_cols_ = bands - 1;
  bands = 0;
  for (size_t line = 0; line <= rows_; ++line) {
    y_band[line] = bands;
    if (y_kept[line]) ++bands;
  }
  kept_rows_ = bands - 1;

  std::vector<Cell> cells;
  cells.reserve(extents.size());
  // The map is ordered by root, the cell's first box in row-major order.
  for (const auto& [root, extent] : extents) {
    Cell cell;
    cell.row = y_band[extent.top];
    cell.col = x_band[extent.left];
    cell.row_span = y_band[extent.bottom + 1] - cell.row;
    cell.col_span = x_band[extent.right + 1] - cell.col;
    cell.first_x = extent.left;
    cell.last_x = extent.right + 1;
    cell.first_y = extent.top;
    cell.last_y = extent.bottom + 1;
    cells.push_back(cell);
  }
  return cells;
}

}  // namespace grparse::ruled_table
