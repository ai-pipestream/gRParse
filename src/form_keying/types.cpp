#include "form_keying/types.h"

#include "form_keying/geometry.h"

namespace grparse::form_keying {

std::string_view side_name(Side side) {
  switch (side) {
    case Side::kInside:
      return "inside";
    case Side::kUp:
      return "up";
    case Side::kDown:
      return "down";
    case Side::kLeft:
      return "left";
    case Side::kRight:
      return "right";
  }
  return "";
}

std::string_view kind_name(Kind kind) {
  switch (kind) {
    case Kind::kFieldKey:
      return "field_key";
    case Kind::kOptionKey:
      return "option_key";
    case Kind::kCompositeField:
      return "composite_field";
    case Kind::kInlineClause:
      return "inline_clause";
    case Kind::kChoiceGroup:
      return "choice_group";
    case Kind::kTableCell:
      return "table_cell";
  }
  return "";
}

void Features::set(std::string_view name, double value) {
  for (auto& term : terms_) {
    if (term.first == name) {
      term.second = value;
      return;
    }
  }
  terms_.emplace_back(name, value);
}

double Features::get(std::string_view name) const {
  for (const auto& term : terms_) {
    if (term.first == name) return term.second;
  }
  return 0.0;
}

double Features::cost() const {
  std::vector<double> values;
  values.reserve(terms_.size());
  for (const auto& term : terms_) values.push_back(term.second);
  return py_sum(values);
}

}  // namespace grparse::form_keying
