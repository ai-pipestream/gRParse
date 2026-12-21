#include "grparse/table_grid_shape.h"

#include <string>

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

std::optional<std::string> table_grid_shape_error(const docv1::Document& document) {
  for (int index = 0; index < document.tables_size(); ++index) {
    const docv1::TableData& data = document.tables(index).data();
    if (data.grid_size() == 0) continue;
    const std::string path = "tables[" + std::to_string(index) + "].data.grid";
    if (data.grid_size() != data.num_rows()) {
      return path + " has " + std::to_string(data.grid_size()) + " rows, num_rows is " +
             std::to_string(data.num_rows());
    }
    for (int row = 0; row < data.grid_size(); ++row) {
      const int cells = data.grid(row).cells_size();
      if (cells != data.num_cols()) {
        return path + "[" + std::to_string(row) + "] has " + std::to_string(cells) +
               " cells, num_cols is " + std::to_string(data.num_cols());
      }
    }
  }
  return std::nullopt;
}

}  // namespace grparse
