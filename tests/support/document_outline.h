// A Document's body as an indented outline, one node per line, for a test
// that wants to state the whole tree a pass leaves behind:
//
//   section_header "Application"
//   field_region
//     field name=surname kind=text
//       field_key "Surname"
//       field_value ""
//
// and the check that the tree is one: every reference resolves, every child
// names the parent that lists it, and no node is listed twice. Header only,
// and test-only: nothing under src/ or include/ may include it.
#ifndef GRPARSE_TESTS_SUPPORT_DOCUMENT_OUTLINE_H
#define GRPARSE_TESTS_SUPPORT_DOCUMENT_OUTLINE_H

#include <algorithm>
#include <cctype>
#include <format>
#include <set>
#include <string>
#include <string_view>

#include "ai/pipestream/document/v1/document.pb.h"
#include "document_tree_edit.h"
#include "grparse/document_geometry.h"
#include "support/check.h"

namespace grparse_test {

namespace outline_detail {

namespace docv1 = ai::pipestream::document::v1;

inline int index_of(std::string_view ref, std::string_view arena) {
  if (!ref.starts_with(arena)) return -1;
  return std::stoi(std::string(ref.substr(arena.size())));
}

// "DOC_ITEM_LABEL_FIELD_KEY" as "field_key".
inline std::string short_name(std::string name, std::string_view prefix) {
  if (name.starts_with(prefix)) name.erase(0, prefix.size());
  std::ranges::transform(name, name.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return name;
}

inline std::string describe(const docv1::Document& document, std::string_view ref) {
  if (const int at = index_of(ref, "#/texts/"); at >= 0 && at < document.texts_size()) {
    const docv1::TextItemBase* base = grparse::text_base_of(document.texts(at));
    if (base == nullptr) return "text without a kind";
    return std::format("{} \"{}\"",
                       short_name(docv1::DocItemLabel_Name(base->label()), "DOC_ITEM_LABEL_"),
                       base->text());
  }
  if (const int at = index_of(ref, "#/field_items/"); at >= 0 && at < document.field_items_size()) {
    const docv1::FieldItem& field = document.field_items(at);
    std::string line = "field";
    if (field.has_field_name()) line += " name=" + field.field_name();
    if (field.has_field_kind()) {
      line += " kind=" +
              short_name(docv1::FormFieldKind_Name(field.field_kind()), "FORM_FIELD_KIND_");
    }
    if (field.has_value()) line += std::format(" value=\"{}\"", field.value());
    return line;
  }
  if (const int at = index_of(ref, "#/tables/"); at >= 0 && at < document.tables_size()) {
    std::string line = "table";
    for (const docv1::TableCell& cell : document.tables(at).data().table_cells()) {
      line += std::format(" ({},{})", cell.start_row_offset_idx(), cell.start_col_offset_idx());
      line += cell.has_ref() ? "->" + cell.ref().ref() : std::format("\"{}\"", cell.text());
    }
    return line;
  }
  if (ref.starts_with("#/field_regions/")) return "field_region";
  if (ref.starts_with("#/groups/")) return "group";
  if (ref.starts_with("#/pictures/")) return "picture";
  return std::string(ref);
}

inline void walk(docv1::Document* document, const std::string& ref, int depth,
                 std::set<std::string>* seen, std::string* out) {
  require(seen->insert(ref).second, "the tree lists " + ref + " twice");
  const auto* children = grparse::children_of(document, ref);
  require(children != nullptr, "a child list names " + ref + ", which is no node");
  if (depth >= 0) {
    *out += std::string(static_cast<size_t>(depth) * 2, ' ') + describe(*document, ref) + "\n";
  }
  for (const docv1::RefItem& child : *children) {
    const docv1::RefItem* parent = grparse::parent_of(document, child.ref());
    require(parent != nullptr, ref + " lists " + child.ref() + ", which is no item");
    require_equal(parent->ref(), ref, "the parent " + child.ref() + " names");
    walk(document, child.ref(), depth + 1, seen, out);
  }
}

}  // namespace outline_detail

// The outline of the body; fails when the tree under it is unsound.
inline std::string outline(ai::pipestream::document::v1::Document document) {
  std::string out;
  std::set<std::string> seen;
  outline_detail::walk(&document, "#/body", -1, &seen, &out);
  for (int at = 0; at < document.texts_size(); ++at) {
    const auto* base = grparse::text_base_of(document.texts(at));
    require(base != nullptr, std::format("text {} has no kind", at));
    require_equal(base->self_ref(), "#/texts/" + std::to_string(at), "a text's own reference");
  }
  for (int at = 0; at < document.field_items_size(); ++at) {
    const std::string ref = "#/field_items/" + std::to_string(at);
    require_equal(document.field_items(at).self_ref(), ref, "a field item's own reference");
    require(seen.contains(ref), ref + " is not in the body tree");
  }
  for (int at = 0; at < document.field_regions_size(); ++at) {
    const std::string ref = "#/field_regions/" + std::to_string(at);
    require_equal(document.field_regions(at).self_ref(), ref, "a field region's own reference");
    require(seen.contains(ref), ref + " is not in the body tree");
  }
  return out;
}

}  // namespace grparse_test

#endif
