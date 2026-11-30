#include "legacy_tables.h"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../confluence/storage_node.h"
#include "../confluence/storage_parser.h"
#include "cell_format.h"
#include "grparse/office_fold/grid_cells.h"

namespace docv1 = ai::pipestream::document::v1;

namespace grparse::iwork {
namespace {

using confluence::Node;

bool is_sf(const Node& node, std::string_view local) {
  return !node.text_node && node.prefix == "sf" && node.name == local;
}

bool is_key(const Node& node, std::string_view local) {
  return !node.text_node && node.prefix == "key" && node.name == local;
}

const std::string* sf_or_bare_attr(const Node& node, std::string_view prefix,
                                   std::string_view local) {
  return confluence::attribute(node, prefix, local);
}

std::optional<int> parse_int_attr(const Node& node, std::string_view prefix,
                                  std::string_view local) {
  const std::string* raw = sf_or_bare_attr(node, prefix, local);
  if (raw == nullptr || raw->empty()) return std::nullopt;
  int value = 0;
  const auto [end, ec] = std::from_chars(raw->data(), raw->data() + raw->size(), value);
  if (ec != std::errc() || end != raw->data() + raw->size()) return std::nullopt;
  return value;
}

std::optional<double> parse_double_attr(const Node& node, std::string_view prefix,
                                        std::string_view local) {
  const std::string* raw = sf_or_bare_attr(node, prefix, local);
  if (raw == nullptr || raw->empty()) return std::nullopt;
  char* end = nullptr;
  const double value = std::strtod(raw->c_str(), &end);
  if (end == raw->c_str() || *end != '\0' || !std::isfinite(value)) return std::nullopt;
  return value;
}

std::string trim_clean(std::string_view raw) {
  std::string cleaned = strip_object_replacement(raw);
  std::string_view sv(cleaned);
  while (!sv.empty() &&
         (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\n' || sv.front() == '\r')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() &&
         (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\n' || sv.back() == '\r')) {
    sv.remove_suffix(1);
  }
  return std::string(sv);
}

// Collects inline text while pruning iWork '09 template placeholder elements
// (sf:ghost-text and sf:ghost-text-ref).
void collect_visible_text(const Node& root, std::string* out) {
  std::vector<const Node*> stack{&root};
  while (!stack.empty()) {
    const Node* node = stack.back();
    stack.pop_back();
    if (node->text_node) {
      *out += node->text;
      continue;
    }
    if (is_sf(*node, "ghost-text") || is_sf(*node, "ghost-text-ref")) continue;
    for (auto it = node->children.rbegin(); it != node->children.rend(); ++it) {
      stack.push_back(&(*it));
    }
  }
}

std::optional<std::string> legacy_text_cell_string(const Node& cell) {
  const Node* ct = confluence::find_child(cell, "sf", "ct");
  if (ct == nullptr) return std::nullopt;
  if (const std::string* attr_s = sf_or_bare_attr(*ct, "sfa", "s"); attr_s != nullptr) {
    std::string trimmed = trim_clean(*attr_s);
    if (trimmed.empty()) return std::nullopt;
    return trimmed;
  }
  std::string gathered;
  collect_visible_text(*ct, &gathered);
  std::string trimmed = trim_clean(gathered);
  if (trimmed.empty()) return std::nullopt;
  return trimmed;
}

const Node* find_first_descendant(const Node& root, std::string_view prefix,
                                  std::string_view local) {
  std::vector<const Node*> stack;
  for (auto it = root.children.rbegin(); it != root.children.rend(); ++it) stack.push_back(&(*it));
  while (!stack.empty()) {
    const Node* node = stack.back();
    stack.pop_back();
    if (!node->text_node && node->prefix == prefix && node->name == local) return node;
    for (auto it = node->children.rbegin(); it != node->children.rend(); ++it) {
      stack.push_back(&(*it));
    }
  }
  return nullptr;
}

bool populate_legacy_cell_element(const Node& cell, docv1::TableCell* out, bool allow_popup) {
  out->Clear();
  if (cell.text_node || cell.prefix != "sf") return false;

  if (cell.name == "t") {
    auto text = legacy_text_cell_string(cell);
    if (!text.has_value()) return false;
    out->set_text(std::move(*text));
    return true;
  }
  if (cell.name == "n") {
    const auto num = parse_double_attr(cell, "sf", "v");
    return num.has_value() && populate_double_cell(*num, out);
  }
  if (cell.name == "cb" || cell.name == "b") {
    const auto flag = parse_double_attr(cell, "sf", "v");
    if (!flag.has_value()) return false;
    populate_apple_bool_cell(*flag > 0.0, out);
    return true;
  }
  if (cell.name == "d") {
    const auto secs = parse_double_attr(cell, "sf", "cell-date");
    return secs.has_value() && populate_apple_date_cell(*secs, out);
  }
  if (cell.name == "pm" && allow_popup) {
    const Node* ref = confluence::find_child(cell, "sf", "proxied-cell-ref");
    if (ref == nullptr) return false;
    const std::string* chosen = sf_or_bare_attr(*ref, "sfa", "idref");
    if (chosen == nullptr || chosen->empty()) return false;
    std::vector<const Node*> stack;
    for (auto it = cell.children.rbegin(); it != cell.children.rend(); ++it) {
      stack.push_back(&(*it));
    }
    while (!stack.empty()) {
      const Node* candidate = stack.back();
      stack.pop_back();
      if (!candidate->text_node) {
        const std::string* cid = sf_or_bare_attr(*candidate, "sfa", "id");
        if (!is_sf(*candidate, "pm") && cid != nullptr && *cid == *chosen) {
          return populate_legacy_cell_element(*candidate, out, false);
        }
        for (auto it = candidate->children.rbegin(); it != candidate->children.rend(); ++it) {
          stack.push_back(&(*it));
        }
      }
    }
    return false;
  }
  if (cell.name == "f") {
    const Node* result = confluence::find_child(cell, "sf", "r");
    if (result == nullptr) return false;
    for (const Node& val : result->children) {
      if (val.text_node || val.prefix != "sf") continue;
      if (val.name == "rn") {
        const auto num = parse_double_attr(val, "sf", "v");
        return num.has_value() && populate_double_cell(*num, out);
      }
      if (val.name == "rt") {
        auto text = legacy_text_cell_string(val);
        if (!text.has_value()) return false;
        out->set_text(std::move(*text));
        return true;
      }
      if (val.name == "rd") {
        const auto secs = parse_double_attr(val, "sf", "cell-date");
        return secs.has_value() && populate_apple_date_cell(*secs, out);
      }
      if (val.name == "rb") {
        const auto flag = parse_double_attr(val, "sf", "v");
        if (!flag.has_value()) return false;
        populate_apple_bool_cell(*flag > 0.0, out);
        return true;
      }
    }
    return false;
  }
  // sf:g (empty), sf:s (spanned), or any unknown cell tag: holds no typed
  // value and is never forced into number, date, or boolean.
  return false;
}

std::optional<docv1::TableData> build_legacy_table(const Node& model) {
  const Node* grid = find_first_descendant(model, "sf", "grid");
  if (grid == nullptr) return std::nullopt;
  const int num_cols = parse_int_attr(*grid, "sf", "numcols").value_or(0);
  const int num_rows = parse_int_attr(*grid, "sf", "numrows").value_or(0);
  const int header_rows = parse_int_attr(model, "sf", "num-header-rows").value_or(0);
  if (num_cols <= 0 || num_rows <= 0 || num_cols > 65535 || num_rows > 65535) return std::nullopt;

  const Node* datasource = find_first_descendant(*grid, "sf", "datasource");
  if (datasource == nullptr) return std::nullopt;

  const size_t max_slots = static_cast<size_t>(num_cols) * static_cast<size_t>(num_rows);
  std::vector<docv1::TableCell> decoded_cells;
  bool any_non_empty = false;
  for (const Node& child : datasource->children) {
    if (child.text_node) continue;
    if (decoded_cells.size() >= max_slots) break;
    docv1::TableCell cell;
    if (populate_legacy_cell_element(child, &cell, true)) {
      cell.set_text(trim_clean(cell.text()));
      if (!cell.text().empty() || cell.has_value()) any_non_empty = true;
    } else {
      cell.Clear();
      cell.set_text("");
    }
    decoded_cells.push_back(std::move(cell));
  }
  if (!any_non_empty) return std::nullopt;

  docv1::TableData table;
  table.set_num_rows(num_rows);
  table.set_num_cols(num_cols);
  for (size_t index = 0; index < decoded_cells.size(); ++index) {
    const int row = static_cast<int>(index / static_cast<size_t>(num_cols));
    const int col = static_cast<int>(index % static_cast<size_t>(num_cols));
    docv1::TableCell* out = table.add_table_cells();
    *out = std::move(decoded_cells[index]);
    out->set_start_row_offset_idx(row);
    out->set_end_row_offset_idx(row + 1);
    out->set_start_col_offset_idx(col);
    out->set_end_col_offset_idx(col + 1);
    out->set_row_span(1);
    out->set_col_span(1);
    out->set_column_header(row < header_rows);
  }
  office_fold::fill_grid_from_cells(&table);
  return table;
}

bool is_pages_furniture(const Node& node) {
  return is_sf(node, "header") || is_sf(node, "footer") || is_sf(node, "footnotes") ||
         is_sf(node, "annotations");
}

}  // namespace

ReadResult extract_pages_legacy_xml_tables(std::string_view xml_bytes) {
  ReadResult result;
  std::vector<Warning> warnings;
  confluence::StorageParser parser(xml_bytes, &warnings);
  const Node root = parser.parse();
  if (!parser.saw_element()) {
    result.error = "Pages legacy index.xml contains no XML elements";
    return result;
  }

  std::vector<const Node*> stack{&root};
  while (!stack.empty()) {
    const Node* node = stack.back();
    stack.pop_back();
    if (is_sf(*node, "tabular-model")) {
      if (auto table = build_legacy_table(*node); table.has_value()) {
        result.tables.push_back(std::move(*table));
      }
      continue;
    }
    if (is_sf(*node, "p") || is_sf(*node, "media") || is_sf(*node, "image")) continue;
    for (auto it = node->children.rbegin(); it != node->children.rend(); ++it) {
      if (!is_pages_furniture(*it)) stack.push_back(&(*it));
    }
  }
  result.ok = true;
  return result;
}

ReadResult extract_keynote_legacy_xml_tables(std::string_view xml_bytes) {
  ReadResult result;
  std::vector<Warning> warnings;
  confluence::StorageParser parser(xml_bytes, &warnings);
  const Node root = parser.parse();
  if (!parser.saw_element()) {
    result.error = "Keynote legacy index.apxl contains no XML elements";
    return result;
  }

  // Only key:slide-list holds presentation slides; master slides sit outside
  // it under the theme and are intentionally skipped.
  for (const Node& top : root.children) {
    if (top.text_node) continue;
    for (const Node& section : top.children) {
      if (!is_key(section, "slide-list")) continue;
      for (const Node& slide : section.children) {
        if (!is_key(slide, "slide")) continue;
        for (const Node& page : slide.children) {
          if (!is_key(page, "page")) continue;
          for (const Node& layers : page.children) {
            if (!is_sf(layers, "layers")) continue;
            for (const Node& layer : layers.children) {
              // Skip sf:proxy-master-layer; only read the slide's own sf:layer.
              if (!is_sf(layer, "layer")) continue;
              for (const Node& drawables : layer.children) {
                if (!is_sf(drawables, "drawables")) continue;
                for (const Node& drawable : drawables.children) {
                  if (!is_sf(drawable, "tabular-info")) continue;
                  const Node* model = find_first_descendant(drawable, "sf", "tabular-model");
                  if (model == nullptr) continue;
                  if (auto table = build_legacy_table(*model); table.has_value()) {
                    result.tables.push_back(std::move(*table));
                  }
                }
              }
            }
          }
        }
      }
    }
  }
  result.ok = true;
  return result;
}

}  // namespace grparse::iwork
