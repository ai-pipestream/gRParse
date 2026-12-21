#pragma once

// Printed rules of a page and the printed cell they draw around a value.

#include <optional>
#include <span>
#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

// A painted shape at most this thick is a rule.
inline constexpr double kThin = 3.5;

struct Rule {
  bool horizontal = false;
  // y of a horizontal rule, x of a vertical one.
  double at = 0.0;
  double start = 0.0;
  double end = 0.0;
};

// Thin boxes as horizontal or vertical rules, collinear pieces joined.
std::vector<Rule> rules_of(std::span<const Box> boxes);

// Thin boxes as rules, only the pieces of one line (within kSameLine of it)
// that touch or overlap along it, or are apart by no more than a crossing
// rule's width, joined. rules_of() joins the pieces of a line wherever
// they are, which suits a table's grid and not a page of separate boxes.
inline constexpr double kSameLine = 2.0;
std::vector<Rule> separate_rules(std::span<const Box> boxes);

// The cell printed around a value: the nearest rule on each side within
// `frame`. nullopt when a side has no rule.
std::optional<Box> printed_cell(const Box& box, std::span<const Rule> rules, const Box& frame);

}  // namespace grparse::form_keying
