// Compares a page plan of the geometric form keying with the one the
// reference fixture recorded (tests/form_keying/reference/plan_reference.py).
// Test-only.
#ifndef GRPARSE_TESTS_FORM_KEYING_PLAN_COMPARE_H
#define GRPARSE_TESTS_FORM_KEYING_PLAN_COMPARE_H

#include <format>
#include <string>
#include <vector>

#include "../../src/form_keying/plan.h"
#include "form_keying/fixture.h"

namespace form_keying_fixture {

namespace plan_detail {

inline std::string ints(const std::vector<int>& values) {
  std::string text = "[";
  for (const int value : values) text += std::format("{} ", value);
  return text + "]";
}

inline std::string ints(const Json& list) {
  std::vector<int> values;
  for (const Json& value : list.elements) values.push_back(integer(value));
  return ints(values);
}

template <typename Set>
std::string ints_of(const Set& set) {
  return ints(std::vector<int>(set.begin(), set.end()));
}

// One unit as a line: key text and box, values, hint text, consumes.
inline std::string unit_line(const fk::Assignment& assignment, const fk::Unit& unit) {
  std::string line;
  if (unit.key >= 0) {
    const fk::KeyText& key = assignment.key_texts[static_cast<size_t>(unit.key)];
    line = std::format("key '{}' @[{} {} {} {}]", key.text, key.box.l, key.box.t, key.box.r,
                       key.box.b);
  } else {
    line = "key '' @none";
  }
  const std::string hint =
      unit.hint >= 0 ? assignment.key_texts[static_cast<size_t>(unit.hint)].text : std::string();
  return line + std::format(" values {} hint '{}' consumes {}", ints(unit.values), hint,
                            unit.consumes);
}

inline std::string unit_line(const Json& unit) {
  std::string line;
  const Json& key_box = at(unit, "key_box");
  if (is_null(key_box)) {
    line = std::format("key '{}' @none", at(unit, "key_text").string);
  } else {
    const fk::Box where = box(key_box);
    line = std::format("key '{}' @[{} {} {} {}]", at(unit, "key_text").string, where.l, where.t,
                       where.r, where.b);
  }
  const Json& consumes = at(unit, "consumes");
  return line + std::format(" values {} hint '{}' consumes {}", ints(at(unit, "values")),
                            at(unit, "hint_text").string,
                            consumes.kind == Json::Kind::kBoolean && consumes.boolean);
}

}  // namespace plan_detail

// A line for each difference; empty when the plans agree.
inline std::vector<std::string> plan_differences(const fk::Assignment& assignment,
                                                 const fk::Plan& got, const Json& want) {
  using plan_detail::ints;
  using plan_detail::ints_of;
  std::vector<std::string> lines;
  const auto same = [&lines](const std::string& actual, const std::string& expected,
                             const std::string& what) {
    if (actual != expected) lines.push_back(std::format("plan.{}: {} != {}", what, actual, expected));
  };

  const auto& units = at(want, "units").elements;
  same(std::to_string(got.units.size()), std::to_string(units.size()), "unit count");
  for (size_t k = 0; k < std::min(got.units.size(), units.size()); ++k) {
    same(plan_detail::unit_line(assignment, got.units[k]), plan_detail::unit_line(units[k]),
         std::format("units[{}]", k));
  }

  std::string cells;
  for (const fk::CellFields& cell : got.table_cells) {
    cells += std::format("({} {}-{} {}-{} {})", cell.table, cell.rows.first, cell.rows.second,
                         cell.columns.first, cell.columns.second, ints(cell.units));
  }
  std::string want_cells;
  for (const Json& cell : at(want, "table_cells").elements) {
    want_cells += std::format("({} {}-{} {}-{} {})", integer(cell.elements.at(0)),
                              integer(cell.elements.at(1).elements.at(0)),
                              integer(cell.elements.at(1).elements.at(1)),
                              integer(cell.elements.at(2).elements.at(0)),
                              integer(cell.elements.at(2).elements.at(1)),
                              ints(cell.elements.at(3)));
  }
  same(cells, want_cells, "table_cells");

  std::vector<std::pair<int, int>> hosted = got.inline_items;
  std::ranges::sort(hosted);
  std::string inline_items;
  for (const auto& [region, unit] : hosted) inline_items += std::format("({} {})", region, unit);
  std::string want_inline;
  for (const Json& pair : at(want, "inline").elements) {
    want_inline += std::format("({} {})", integer(pair.elements.at(0)), integer(pair.elements.at(1)));
  }
  same(inline_items, want_inline, "inline");

  std::string forms;
  for (const auto& [form, members] : got.form_items) forms += std::format("({} {})", form, ints(members));
  std::string want_forms;
  for (const Json& form : at(want, "forms").elements) {
    want_forms += std::format("({} {})", integer(form.elements.at(0)), ints(form.elements.at(1)));
  }
  same(forms, want_forms, "forms");

  same(ints(got.loose_items), ints(at(want, "loose")), "loose");
  same(ints_of(got.hosts), ints(at(want, "hosts")), "hosts");
  same(ints_of(got.dropped), ints(at(want, "dropped")), "dropped");
  same(ints_of(got.duplicates), ints(at(want, "duplicates")), "duplicates");

  std::string trimmed;
  for (const auto& [region, gone] : got.trimmed) trimmed += std::format("({} {})", region, ints_of(gone));
  std::string want_trimmed;
  for (const Json& entry : at(want, "trimmed").elements) {
    want_trimmed += std::format("({} {})", integer(entry.elements.at(0)), ints(entry.elements.at(1)));
  }
  same(trimmed, want_trimmed, "trimmed");
  return lines;
}

}  // namespace form_keying_fixture

#endif
