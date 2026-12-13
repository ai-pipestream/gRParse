#include "ruled_table_guards.h"

#include <algorithm>
#include <map>
#include <set>

#include "grparse/table_structure.h"
#include "grparse/text_geometry.h"

namespace grparse::ruled_table {
namespace {

// A gutter is at least this many median line heights wide, and counts when
// this many cells of the column have text on both sides of it.
constexpr double kGutterHeights = 1.5;
constexpr size_t kGutterCells = 3;

struct Span {
  double start = 0.0;
  double end = 0.0;
};

// Median height of the lines, or 0 without any.
double median_height(std::span<const OcrLine> lines, const std::vector<size_t>& chosen) {
  std::vector<double> heights;
  heights.reserve(chosen.size());
  for (const size_t index : chosen) {
    heights.push_back(static_cast<double>(bounding_box(lines[index]).height()));
  }
  if (heights.empty()) return 0.0;
  std::nth_element(heights.begin(), heights.begin() + static_cast<long>(heights.size() / 2),
                   heights.end());
  return heights[heights.size() / 2];
}

// Whether a ruled column's own cells keep a gutter clear between text on
// both sides: the rules there separate groups of columns.
bool column_has_gutter(const std::vector<std::vector<size_t>>& cell_lines,
                       std::span<const OcrLine> lines) {
  std::vector<size_t> all;
  for (const auto& members : cell_lines) all.insert(all.end(), members.begin(), members.end());
  const double height = median_height(lines, all);
  if (height <= 0.0) return false;
  std::vector<Span> spans;
  for (const size_t index : all) {
    const AxisAlignedBox box = bounding_box(lines[index]);
    spans.push_back({static_cast<double>(box.left), static_cast<double>(box.right)});
  }
  std::sort(spans.begin(), spans.end(),
            [](const Span& a, const Span& b) { return a.start < b.start; });
  size_t filled = 0;
  for (const auto& members : cell_lines) filled += members.empty() ? 0 : 1;
  double reach = spans.front().end;
  for (const Span& span : spans) {
    if (span.start - reach >= kGutterHeights * height) {
      // Clear between `reach` and `span.start` in every cell of the column.
      size_t both_sides = 0;
      for (const auto& members : cell_lines) {
        bool before = false;
        bool after = false;
        for (const size_t index : members) {
          const AxisAlignedBox box = bounding_box(lines[index]);
          before = before || static_cast<double>(box.right) <= reach;
          after = after || static_cast<double>(box.left) >= span.start;
        }
        both_sides += before && after ? 1 : 0;
      }
      if (both_sides >= kGutterCells && both_sides * 2 >= filled) return true;
    }
    reach = std::max(reach, span.end);
  }
  return false;
}

// The ruled band (row or column index) each grid position starts, by the
// low edge of the cells that start there.
std::map<int, int> band_edges(const std::vector<StructuredCell>& cells, bool rows) {
  std::map<int, int> edges;
  for (const StructuredCell& cell : cells) {
    edges.emplace(rows ? cell.top : cell.left, rows ? cell.row : cell.col);
  }
  return edges;
}

// The band holding `at`, or -1 before the first.
int band_of(const std::map<int, int>& edges, int at) {
  auto after = edges.upper_bound(at);
  if (after == edges.begin()) return -1;
  return std::prev(after)->second;
}

}  // namespace

bool text_keeps_own_columns(const std::vector<StructuredCell>& cells, int cols,
                            std::span<const OcrLine> lines) {
  // Words by their centre, as the table path places them.
  std::vector<std::vector<size_t>> members(cells.size());
  for (size_t index = 0; index < lines.size(); ++index) {
    const cv::Point centre = bounding_box(lines[index]).center();
    for (size_t at = 0; at < cells.size(); ++at) {
      const StructuredCell& cell = cells[at];
      if (centre.x >= cell.left && centre.x < cell.right && centre.y >= cell.top &&
          centre.y < cell.bottom) {
        members[at].push_back(index);
        break;
      }
    }
  }
  for (int col = 0; col < cols; ++col) {
    std::vector<std::vector<size_t>> column;
    for (size_t at = 0; at < cells.size(); ++at) {
      const StructuredCell& cell = cells[at];
      if (cell.col == col && cell.col_span == 1 && !cell.header) column.push_back(members[at]);
    }
    if (column_has_gutter(column, lines)) return true;
  }
  return false;
}

bool model_sees_finer_grid(const std::vector<StructuredCell>& cells, const OcrPage& page,
                           const LayoutRegion& table) {
  if (table.structured_cells.empty()) return false;
  // Lines bind to the regions of the page they are asked on; the table is
  // asked alone, as when its model grid is extended.
  OcrPage alone;
  alone.lines = page.lines;
  alone.regions = {table};
  const TableLineAssignment assigned = assign_table_lines(alone, alone.regions[0]);
  std::vector<bool> has_text(table.structured_cells.size(), false);
  for (const int cell : assigned.cell_of_line) {
    if (cell >= 0) has_text[static_cast<size_t>(cell)] = true;
  }
  const std::map<int, int> row_edges = band_edges(cells, true);
  const std::map<int, int> col_edges = band_edges(cells, false);
  // Per ruled band, per model row (or column) in it: the model columns (or
  // rows) that hold text there.
  std::map<int, std::map<int, std::set<int>>> rows_seen;
  std::map<int, std::map<int, std::set<int>>> cols_seen;
  for (size_t at = 0; at < table.structured_cells.size(); ++at) {
    if (!has_text[at]) continue;
    const StructuredCell& seen = table.structured_cells[at];
    const int row_band = band_of(row_edges, (seen.top + seen.bottom) / 2);
    const int col_band = band_of(col_edges, (seen.left + seen.right) / 2);
    if (row_band >= 0 && seen.row_span == 1) rows_seen[row_band][seen.row].insert(seen.col);
    if (col_band >= 0 && seen.col_span == 1) cols_seen[col_band][seen.col].insert(seen.row);
  }
  const auto finer = [](const std::map<int, std::map<int, std::set<int>>>& seen) {
    for (const auto& [band, lines_of] : seen) {
      size_t full = 0;
      for (const auto& [line, across] : lines_of) full += across.size() >= 2 ? 1 : 0;
      if (full >= 2) return true;
    }
    return false;
  };
  return finer(rows_seen) || finer(cols_seen);
}

}  // namespace grparse::ruled_table
