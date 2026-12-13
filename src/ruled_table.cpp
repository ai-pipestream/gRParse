#include "grparse/ruled_table.h"

#include <algorithm>
#include <cmath>
#include <span>

#include "grparse/text_geometry.h"
#include "ruled_table_guards.h"
#include "ruled_table_lattice.h"

namespace grparse {
namespace {

using ruled_table::Lattice;

// All in points; multiplied by the page's scale where they are used.
//
// A rule this far outside the region's box still belongs to the table, and
// one this close to the box's edge is that edge: the layout box is a
// detection, a few points off the printed frame either way.
constexpr double kEdge = 6.0;
// Rules this close together are one grid line (a double rule, a border
// drawn twice by neighbouring cells).
constexpr double kSameLine = 3.5;
// A rule shorter than this inside the table is a tick or a glyph part.
constexpr double kMinRule = 5.0;
// The share of a cell side a rule must run along to bound the cell there.
constexpr double kCovered = 0.75;

struct Span {
  double start = 0.0;
  double end = 0.0;
};

// Sorted grid positions from the rules' own, joined within `same`.
std::vector<double> positions(std::vector<double> at, double same) {
  std::sort(at.begin(), at.end());
  std::vector<double> lines;
  double sum = 0.0;
  size_t count = 0;
  for (const double value : at) {
    if (count != 0 && value - lines.back() > same) {
      lines.back() = sum / static_cast<double>(count);
      sum = 0.0;
      count = 0;
    }
    if (count == 0) lines.push_back(value);
    sum += value;
    ++count;
  }
  if (count != 0) lines.back() = sum / static_cast<double>(count);
  return lines;
}

// Closes one side of the table: the outermost rule when it lies within
// `edge` of the region's side, or when the strip between them shows nothing
// (`empty(from, to)`: the layout box only runs past a printed frame there),
// else the region's side itself.
template <typename Empty>
void close_side(std::vector<double>* lines, double side, double edge, bool low,
                const Empty& empty) {
  if (!lines->empty()) {
    double& outer = low ? lines->front() : lines->back();
    if (std::fabs(outer - side) <= edge) return;
    if (low ? outer < side : outer > side) {
      outer = side;
      return;
    }
    if (empty(std::min(outer, side), std::max(outer, side))) return;
  }
  lines->insert(low ? lines->begin() : lines->end(), side);
}

// Whether a strip of the table's box holds no text and no rule runs into
// it: `horizontal` strips lie across the top or bottom, [from, to] in y;
// the others down a side, [from, to] in x. `across` is the strip's extent
// along the other axis.
bool strip_is_empty(const std::vector<const PrintedRule*>& own, std::span<const OcrLine> lines,
                    bool horizontal, double from, double to, Span across, double min_rule) {
  for (const PrintedRule* rule : own) {
    // Only a rule across the strip's length divides it.
    if (rule->horizontal == horizontal) continue;
    if (std::min(rule->end, to) - std::max(rule->start, from) >= min_rule) return false;
  }
  for (const OcrLine& line : lines) {
    const cv::Point centre = bounding_box(line).center();
    const double along = horizontal ? centre.y : centre.x;
    const double other = horizontal ? centre.x : centre.y;
    if (along >= from && along <= to && other >= across.start && other <= across.end) return false;
  }
  return true;
}

size_t nearest(const std::vector<double>& lines, double at) {
  size_t best = 0;
  for (size_t index = 1; index < lines.size(); ++index) {
    if (std::fabs(lines[index] - at) < std::fabs(lines[best] - at)) best = index;
  }
  return best;
}

// Whether the pieces of one grid line run along [from, to].
bool covers(const std::vector<Span>& pieces, double from, double to) {
  double along = 0.0;
  for (const Span& piece : pieces) {
    along += std::max(0.0, std::min(piece.end, to) - std::max(piece.start, from));
  }
  return along >= kCovered * (to - from);
}

}  // namespace

std::optional<std::vector<StructuredCell>> ruled_table_cells(const OcrPage& page,
                                                             const LayoutRegion& table) {
  const PrintedRules& printed = page.printed_rules;
  const double unit = printed.pixels_per_point > 0.0 ? printed.pixels_per_point : 1.0;
  const double edge = kEdge * unit;
  const double left = table.left;
  const double top = table.top;
  const double right = table.right;
  const double bottom = table.bottom;
  if (right - left <= 2 * edge || bottom - top <= 2 * edge) return std::nullopt;

  // The table's rules: on or inside its box, and running through it.
  std::vector<const PrintedRule*> own;
  std::vector<double> xs_at;
  std::vector<double> ys_at;
  for (const PrintedRule& rule : printed.rules) {
    const double low = rule.horizontal ? top : left;
    const double high = rule.horizontal ? bottom : right;
    const double from = rule.horizontal ? left : top;
    const double to = rule.horizontal ? right : bottom;
    if (rule.at < low - edge || rule.at > high + edge) continue;
    if (std::min(rule.end, to + edge) - std::max(rule.start, from - edge) < kMinRule * unit) {
      continue;
    }
    own.push_back(&rule);
    (rule.horizontal ? ys_at : xs_at).push_back(rule.at);
  }
  if (xs_at.empty() || ys_at.empty()) return std::nullopt;
  std::vector<double> xs = positions(std::move(xs_at), kSameLine * unit);
  std::vector<double> ys = positions(std::move(ys_at), kSameLine * unit);
  const auto empty_column = [&](double from, double to) {
    return strip_is_empty(own, page.lines, false, from, to, {top, bottom}, kMinRule * unit);
  };
  const auto empty_row = [&](double from, double to) {
    return strip_is_empty(own, page.lines, true, from, to, {xs.front(), xs.back()},
                          kMinRule * unit);
  };
  close_side(&xs, left, edge, true, empty_column);
  close_side(&xs, right, edge, false, empty_column);
  close_side(&ys, top, edge, true, empty_row);
  close_side(&ys, bottom, edge, false, empty_row);
  if (xs.size() < 3 || ys.size() < 3) return std::nullopt;

  // Each rule goes to its grid line, cut to the table's frame.
  std::vector<std::vector<Span>> across(ys.size());
  std::vector<std::vector<Span>> down(xs.size());
  for (const PrintedRule* rule : own) {
    if (rule->horizontal) {
      across[nearest(ys, rule->at)].push_back(
          {std::max(rule->start, xs.front()), std::min(rule->end, xs.back())});
    } else {
      down[nearest(xs, rule->at)].push_back(
          {std::max(rule->start, ys.front()), std::min(rule->end, ys.back())});
    }
  }
  const size_t cols = xs.size() - 1;
  const size_t rows = ys.size() - 1;
  Lattice lattice(rows, cols);
  for (size_t row = 0; row < rows; ++row) {
    for (size_t col = 0; col < cols; ++col) {
      if (col + 1 < cols && !covers(down[col + 1], ys[row], ys[row + 1])) {
        lattice.open_right(row, col);
      }
      if (row + 1 < rows && !covers(across[row + 1], xs[col], xs[col + 1])) {
        lattice.open_below(row, col);
      }
    }
  }
  std::optional<std::vector<ruled_table::Cell>> drawn = lattice.cells();
  if (!drawn.has_value()) return std::nullopt;
  if (lattice.rows() < 2 || lattice.cols() < 2) return std::nullopt;

  std::vector<StructuredCell> cells;
  cells.reserve(drawn->size());
  for (const ruled_table::Cell& cell : *drawn) {
    cells.push_back({static_cast<int>(cell.row), static_cast<int>(cell.col),
                     static_cast<int>(cell.row_span), static_cast<int>(cell.col_span), false,
                     static_cast<int>(std::lround(xs[cell.first_x])),
                     static_cast<int>(std::lround(ys[cell.first_y])),
                     static_cast<int>(std::lround(xs[cell.last_x])),
                     static_cast<int>(std::lround(ys[cell.last_y]))});
  }

  // The header: the rows above the first row boundary no cell crosses.
  int header_rows = static_cast<int>(lattice.rows());
  for (int boundary = 1; boundary < static_cast<int>(lattice.rows()); ++boundary) {
    const bool crossed = std::any_of(cells.begin(), cells.end(), [&](const StructuredCell& cell) {
      return cell.row < boundary && cell.row + cell.row_span > boundary;
    });
    if (!crossed) {
      header_rows = boundary;
      break;
    }
  }
  if (header_rows == static_cast<int>(lattice.rows())) return std::nullopt;
  for (StructuredCell& cell : cells) cell.header = cell.row < header_rows;

  if (ruled_table::text_keeps_own_columns(cells, static_cast<int>(lattice.cols()), page.lines) ||
      ruled_table::model_sees_finer_grid(cells, page, table)) {
    return std::nullopt;
  }
  return cells;
}

}  // namespace grparse
