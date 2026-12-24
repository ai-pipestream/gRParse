#include "table_text.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <vector>

#include "../render/renderer_base.h"
#include "work_chunk.h"

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;

using grparse::render::table_grid;
using grparse::render::trimmed;

namespace {

std::string escaped_cell(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (const char character : trimmed(text)) {
    if (character == '|') {
      out += "\\|";
      continue;
    }
    // A newline inside a cell would break the row; a space keeps the row
    // shape and the reading order.
    out.push_back(character == '\n' || character == '\r' ? ' ' : character);
  }
  return out;
}

// Every cell text in row-major order, each spanned cell counted once. This is
// the degradation the flattening falls back to.
std::vector<std::string> flattened_cells(
    const std::vector<std::vector<const docv1::TableCell*>>& grid) {
  std::vector<std::string> texts;
  std::set<const docv1::TableCell*> seen;
  for (const auto& row : grid) {
    for (const auto* cell : row) {
      if (cell == nullptr || !seen.insert(cell).second) continue;
      const std::string text = trimmed(cell->text());
      if (!text.empty()) texts.push_back(text);
    }
  }
  return texts;
}

}  // namespace

std::string serialize_table_triplets(const docv1::TableData& data,
                                     render::GridBudget& budget) {
  const auto grid = table_grid(data, budget);
  if (grid.empty()) return std::string();
  std::size_t columns = 0;
  for (const auto& row : grid) columns = std::max(columns, row.size());

  bool any_header = false;
  for (const auto& row : grid) {
    for (const auto* cell : row) {
      if (cell != nullptr && (cell->column_header() || cell->row_header())) {
        any_header = true;
      }
    }
  }

  // A column's label is the first column-header cell standing over it.
  std::vector<std::string> column_labels(columns);
  for (std::size_t column = 0; column < columns; ++column) {
    for (const auto& row : grid) {
      if (column >= row.size()) continue;
      const auto* cell = row[column];
      if (cell == nullptr || !cell->column_header()) continue;
      const std::string label = trimmed(cell->text());
      if (label.empty()) continue;
      column_labels[column] = label;
      break;
    }
  }

  std::vector<std::string> entries;
  for (const auto& row : grid) {
    bool header_row = true;
    for (const auto* cell : row) {
      if (cell != nullptr && !cell->column_header()) header_row = false;
    }
    if (header_row) continue;
    std::string row_label;
    for (const auto* cell : row) {
      if (cell == nullptr || !cell->row_header()) continue;
      row_label = trimmed(cell->text());
      if (!row_label.empty()) break;
    }
    std::set<const docv1::TableCell*> seen;
    for (std::size_t column = 0; column < row.size(); ++column) {
      const auto* cell = row[column];
      if (cell == nullptr || !seen.insert(cell).second) continue;
      if (cell->column_header() || cell->row_header()) continue;
      const std::string value = trimmed(cell->text());
      if (value.empty()) continue;
      std::vector<std::string> labels;
      if (!row_label.empty()) labels.push_back(row_label);
      if (!column_labels[column].empty()) labels.push_back(column_labels[column]);
      entries.push_back(labels.empty() ? value
                                       : join(labels, ", ") + " = " + value);
    }
  }

  // No headers to name a value by, one column to name it in, or nothing but
  // headers: the triplets would be noise, so the cells speak for themselves.
  if (!any_header || columns <= 1 || entries.empty()) {
    return join(flattened_cells(grid), ". ");
  }
  return join(entries, ". ");
}

std::string serialize_table_markdown(const docv1::TableData& data,
                                     render::GridBudget& budget) {
  const auto grid = table_grid(data, budget);
  if (grid.empty()) return std::string();
  std::size_t columns = 0;
  for (const auto& row : grid) columns = std::max(columns, row.size());
  if (columns == 0) return std::string();

  const auto row_text = [&](const std::vector<const docv1::TableCell*>& row) {
    std::vector<std::string> cells(columns);
    for (std::size_t column = 0; column < row.size(); ++column) {
      if (row[column] != nullptr) cells[column] = escaped_cell(row[column]->text());
    }
    return "| " + join(cells, " | ") + " |";
  };

  bool leading_header = false;
  for (const auto* cell : grid.front()) {
    if (cell != nullptr && cell->column_header()) leading_header = true;
  }

  std::vector<std::string> lines;
  if (leading_header) {
    lines.push_back(row_text(grid.front()));
  } else {
    // Markdown has no header-less table; an empty header row keeps the shape
    // readable without inventing labels.
    lines.push_back("| " + join(std::vector<std::string>(columns), " | ") + " |");
  }
  std::vector<std::string> rule(columns, "---");
  lines.push_back("| " + join(rule, " | ") + " |");
  for (std::size_t index = leading_header ? 1 : 0; index < grid.size(); ++index) {
    lines.push_back(row_text(grid[index]));
  }
  return join(lines, "\n");
}

}  // namespace grparse::chunking
