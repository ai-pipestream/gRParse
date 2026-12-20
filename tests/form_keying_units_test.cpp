// The pieces of the geometric form keying that stand in for Python itself:
// CPython's set iteration order, its compensated float sum and its notion of
// letters and whitespace, plus the solver call. The expected values were
// produced by CPython 3.13 and scipy 1.18.1 (HiGHS 1.12.0); the page-level
// comparison with the reference is form_keying_parity_test.

#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "../src/form_keying/atom_set.h"
#include "../src/form_keying/geometry.h"
#include "../src/form_keying/milp.h"
#include "../src/form_keying/reading_slots.h"
#include "../src/form_keying/rules.h"
#include "../src/form_keying/text.h"
#include "support/check.h"

namespace {

namespace fk = grparse::form_keying;
using grparse_test::require;
using grparse_test::require_equal;

std::string shown(const std::vector<int>& values) {
  std::string text;
  for (const int value : values) text += std::to_string(value) + " ";
  return text;
}

void iterates(const std::vector<int>& added, const std::vector<int>& expected) {
  require_equal(shown(fk::AtomSet::of(added).iteration()), shown(expected),
                "frozenset iteration order of " + shown(added));
}

void atom_sets_iterate_like_cpython() {
  iterates({3, 1, 2}, {1, 2, 3});
  iterates({8, 0, 16}, {8, 0, 16});
  iterates({100, 7, 15, 23, 31, 39}, {100, 7, 39, 15, 23, 31});
  iterates({5, 13, 21, 29, 37, 45, 53, 61, 69, 77, 85},
           {37, 5, 69, 13, 45, 77, 61, 21, 53, 85, 29});
  iterates({40, 37, 34, 31, 28, 25, 22, 19, 16, 13, 10, 7, 4, 1},
           {1, 34, 4, 37, 7, 40, 10, 13, 16, 19, 22, 25, 28, 31});
  iterates({1023, 1, 2047, 3, 4095}, {1, 3, 1023, 4095, 2047});
  iterates({4, 4, 4}, {4});

  const fk::AtomSet a = fk::AtomSet::of(std::vector<int>{9, 1, 17});
  const fk::AtomSet b = fk::AtomSet::of(std::vector<int>{33, 2, 41, 10, 7, 64});
  const fk::AtomSet c = fk::AtomSet::of(std::vector<int>{20, 27, 34, 41, 48, 55});
  const auto joined = [](std::vector<const fk::AtomSet*> parts) {
    return shown(fk::AtomSet::joined(parts).iteration());
  };
  require_equal(joined({&a, &b}), shown({64, 1, 33, 2, 7, 9, 41, 10, 17}), "union(a, b)");
  require_equal(joined({&b, &a, &c}),
                shown({64, 33, 2, 1, 34, 7, 41, 10, 9, 48, 17, 20, 55, 27}), "union(b, a, c)");
  require_equal(joined({&c}), shown({48, 34, 20, 55, 41, 27}), "union(c)");
  require_equal(joined({&a}), shown({9, 1, 17}), "union(a)");

  require(a == fk::AtomSet::of(std::vector<int>{17, 9, 1}), "equality ignores insertion order");
  require(fk::AtomSet::of(std::vector<int>{9}).proper_subset_of(a), "{9} < a");
  require(!a.proper_subset_of(a) && a.subset_of(a), "a <= a but not a < a");
  require(a.disjoint(b) && !b.disjoint(c), "disjoint follows the members (41 is in b and c)");
  require(fk::AtomSet().empty() && fk::AtomSet().iteration().empty(), "the empty set");
}

void sums_like_cpython() {
  const auto sum = [](std::vector<double> terms) { return fk::py_sum(terms); };
  require_equal(sum({1e16, 1.0, -1e16}), 1.0, "sum() keeps the low term a plain loop loses");
  require_equal(sum({0.1, 0.1, 0.1, 0.1, 0.1, 0.1, 0.1, 0.1, 0.1, 0.1}), 1.0, "ten tenths");
  require_equal(sum({0.1, 0.2, 0.3, 0.4, 0.5, 0.6}), 2.1, "six terms");
  require_equal(sum({1.5, 0.25, 0.007, 3.0, 0.5}), 5.257, "five cost terms");
  require_equal(sum({}), 0.0, "no terms");
}

void text_follows_python_str() {
  require_equal(fk::strip("  a b  c 　"), std::string_view("a b  c"),
                "strip() removes Unicode whitespace at the ends only");
  const auto words = fk::split("a b  c");
  require(words.size() == 3 && words[0] == "a" && words[1] == "b" && words[2] == "c",
          "split() breaks on no-break and em spaces");
  require_equal(fk::without_whitespace(" T o\ttal\n"), std::string("Total"), "without_whitespace");
  require_equal(fk::single_spaced("  Amount   due\n"), std::string("Amount due"),
                "single_spaced");
  require(fk::lettered("ß9"), "a letter beside a digit");
  require(fk::lettered("\U0001d400"), "a mathematical bold capital is a letter (category Lu)");
  require(fk::lettered("名前"), "CJK ideographs are letters (category Lo)");
  require(!fk::lettered("١٢٣"), "Arabic-Indic digits are not letters");
  require(!fk::lettered("12-(3) $%"), "digits and symbols");
  require(!fk::lettered(""), "empty text");
  require(!fk::lettered("\xff\xfe"), "bytes that are not UTF-8 are not letters");
  require_equal(fk::code_points("é\U0001d400"), size_t{2}, "len() counts code points");
  require(fk::strip("\t \n").empty(), "whitespace only strips to nothing");
}

void rules_merge_and_close_cells() {
  // A border drawn cell by cell: two collinear pieces joined across the
  // crossing rule, then the four rules around a value.
  const std::vector<fk::Box> boxes{{10, 9.5, 60, 10.5},  {61, 9.5, 110, 10.5}, {10, 39.5, 110, 40.5},
                                   {9.5, 10, 10.5, 40},  {59.5, 10, 60.5, 40}, {109.5, 10, 110.5, 40},
                                   {20, 20, 22, 22}};
  const std::vector<fk::Rule> rules = fk::rules_of(boxes);
  require_equal(rules.size(), size_t{5}, "three vertical rules and two horizontal ones");
  require(!rules[0].horizontal && rules[3].horizontal, "vertical rules sort first");
  require_equal(rules[3].end, 110.0, "the two top pieces are one rule");
  const fk::Box frame{10, 10, 110, 40};
  const auto cell = fk::printed_cell({70, 15, 100, 30}, rules, frame);
  require(cell.has_value(), "rules close a cell around the value");
  require(*cell == fk::Box{60, 10, 110, 40}, "the cell is the right half of the frame");
  require(!fk::printed_cell({70, 15, 100, 30}, std::span(rules).first(4), frame).has_value(),
          "no cell without a rule below");
}

void solver_reports_like_scipy() {
  const double infinity = std::numeric_limits<double>::infinity();
  // min x0 - 2 x1 with x0 + x1 == 1.
  fk::Program one;
  one.costs = {1.0, -2.0};
  one.rows = {{{0, 1.0}, {1, 1.0}}};
  one.lower = {1.0};
  one.upper = {1.0};
  const fk::MilpResult solved = fk::solve_program(one, 10.0);
  require(solved.optimal, "a feasible program is solved");
  require_equal(solved.message,
                std::string("Optimization terminated successfully. (HiGHS Status 7: Optimal)"),
                "scipy's message for an optimum");
  require(solved.x.size() == 2 && solved.x[0] < 0.5 && solved.x[1] > 0.5, "x = (0, 1)");

  // A value whose only row is empty cannot be owned: infeasible, as scipy says it.
  fk::Program none;
  none.costs = {1.0, 2.0};
  none.rows = {{{0, 1.0}}, {}};
  none.lower = {1.0, 1.0};
  none.upper = {1.0, 1.0};
  const fk::MilpResult failed = fk::solve_program(none, 10.0);
  require(!failed.optimal && failed.x.empty(), "an infeasible program has no answer");
  require_equal(failed.message,
                std::string("The problem is infeasible. (HiGHS Status 8: model_status is "
                            "Infeasible; primal_status is None)"),
                "scipy's message for an infeasible program");

  // A subset-sum row the presolve cannot settle: out of time before any
  // feasible point, which is no answer, and solved when given the time.
  fk::Program slow;
  double total = 0.0;
  slow.rows.emplace_back();
  for (int i = 0; i < 24; ++i) {
    const double weight = static_cast<double>(7 * i * i % 101 + 13);
    slow.costs.push_back(static_cast<double>(5 * i % 17 + 1));
    slow.rows[0].emplace_back(i, weight);
    total += weight;
  }
  slow.lower = {std::floor(total / 2.0)};
  slow.upper = slow.lower;
  const fk::MilpResult timed_out = fk::solve_program(slow, 0.0);
  require(!timed_out.optimal && timed_out.x.empty(), "a time limit is not an answer");
  require_equal(timed_out.message,
                std::string("Time limit reached. (HiGHS Status 13: model_status is Time limit "
                            "reached; primal_status is None)"),
                "scipy's message for a time limit without a feasible point");
  const fk::MilpResult in_time = fk::solve_program(slow, 60.0);
  require(in_time.optimal, "the same program is solved when it has the time");
  double cost = 0.0;
  for (size_t i = 0; i < slow.costs.size(); ++i) cost += in_time.x[i] > 0.5 ? slow.costs[i] : 0.0;
  require_equal(cost, 73.0, "the optimum of the subset-sum program");

  // An inequality with an open lower bound.
  fk::Program open;
  open.costs = {-1.0, -1.0, 3.0};
  open.rows = {{{0, 1.0}, {1, 1.0}, {2, -1.0}}};
  open.lower = {-infinity};
  open.upper = {1.0};
  const fk::MilpResult both = fk::solve_program(open, 10.0);
  require(both.optimal && both.x[0] + both.x[1] < 1.5 && both.x[2] < 0.5,
          "one of two is cheaper than paying for both");
}

// Hand-built cases recorded from the reference; form-keying-indexes-test checks random pages.
void fields_interleave_with_text_by_geometry() {
  const fk::Box before{0, 0, 10, 10};
  require_equal(fk::reading_order(before, {20, 4, 30, 14}), -1, "one line reads left to right");
  require_equal(fk::reading_order({20, 4, 30, 14}, before), 1, "and the other way round");
  require_equal(fk::reading_order(before, {5, 20, 30, 30}), -1, "one column reads downwards");
  require_equal(fk::reading_order(before, {20, 20, 30, 30}), 0,
                "boxes that share no line and no column set no order");

  const auto slots = [](std::vector<fk::Box> texts, std::vector<fk::Box> fields) {
    return shown(fk::text_slots(texts, fields));
  };
  const fk::Box heading{72, 60, 200, 80};
  require_equal(slots({heading, {72, 200, 300, 212}}, {{160, 97, 400, 115}, {160, 127, 400, 145}}),
                "0 2 ", "two fields between a heading and a note");
  require_equal(slots({{72, 100, 110, 112}}, {{160, 97, 400, 115}}), "0 ",
                "a label reads before the field to its right");
  require_equal(slots({{72, 100, 110, 112}}, {{300, 400, 400, 415}}), "1 ",
                "a text geometry cannot place goes after the field");
  require_equal(slots({heading, {72, 100, 300, 112}, {72, 160, 300, 172}},
                      {{72, 30, 200, 45}, {72, 130, 200, 145}, {320, 300, 400, 315}}),
                "1 1 3 ", "a field in another column stays with the fields before it");
  require_equal(slots({}, {heading}), "", "no text, no slot");
  require_equal(slots({heading}, {}), "0 ", "no field, nothing precedes");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-units-test", "CPython set order, sum, str and the solver call hold",
      {atom_sets_iterate_like_cpython, sums_like_cpython, text_follows_python_str,
       rules_merge_and_close_cells, solver_reports_like_scipy,
       fields_interleave_with_text_by_geometry});
}
