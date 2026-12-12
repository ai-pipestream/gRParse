// The number of a line printed again before the line's box
// (AssignOptions::numbered_lines), on hand-built pages. The reference keying
// does not have this step, so nothing here is compared with it: each case
// states the rule's answer, and that the page keeps its answer while the
// option is off. The step names fields after the program is solved, so the
// program and its optimum are the same either way.

#include <algorithm>
#include <string>
#include <vector>

#include "form_keying/hand_page.h"
#include "support/check.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;
using hand_page::fk::Assignment;
using hand_page::fk::Candidate;
using hand_page::fk::Kind;
using hand_page::key_of;
using hand_page::Page;

// A numbered line: its text, a leader of dots, its number again and a box.
// Returns the box's position.
int numbered_line(Page* page, const std::string& text, const std::string& number, double top) {
  page->line(text, {70, top, 300, top + 8});
  for (double dot = 320; dot < 470; dot += 12) page->line(".", {dot, top + 1, dot + 2, top + 8});
  page->line(number, {480, top, 492, top + 8});
  return page->field({505, top - 2, 576, top + 10});
}

// The widgets under the key a widget has, in the field's order.
std::vector<int> field_of(const Assignment& assignment, int widget) {
  for (const int index : assignment.selected) {
    const Candidate& candidate = assignment.candidates[static_cast<size_t>(index)];
    if (candidate.kind == Kind::kChoiceGroup) continue;
    std::vector<int> widgets;
    for (const int member : candidate.members) {
      widgets.push_back(assignment.values[static_cast<size_t>(member)].widget);
    }
    if (std::ranges::find(widgets, widget) != widgets.end()) return widgets;
  }
  return {};
}

bool same_keys(const Page& page, const Assignment& a, const Assignment& b) {
  for (size_t widget = 0; widget < page.widgets.size(); ++widget) {
    if (key_of(a, static_cast<int>(widget)) != key_of(b, static_cast<int>(widget))) return false;
  }
  return a.selected == b.selected && a.key_texts.size() == b.key_texts.size();
}

void a_box_takes_the_line_its_number_repeats() {
  Page page;
  const int first = numbered_line(&page, "1a Total amount from the statements", "1a", 100);
  const int second = numbered_line(&page, "1 b Wages not on a statement", ". 1b", 112);

  const auto with = page.keyed({.numbered_lines = true});
  require_equal(with.status, std::string("optimal"), "the page is keyed");
  require_equal(key_of(with, first), std::string("1a Total amount from the statements 1a"),
                "the box by its line, the number as the last word");
  require_equal(key_of(with, second), std::string("1 b Wages not on a statement . 1b"),
                "a number the line sets in two words is the same number");

  const auto without = page.keyed({});
  require_equal(key_of(without, first), std::string("1a"), "off, the box is keyed by the number");
  require_equal(key_of(without, second), std::string(". 1b"), "and so is the second");
  require(with.program.costs == without.program.costs && with.program.rows == without.program.rows,
          "the program is the same with the option on");
}

void a_line_that_names_a_field_takes_the_box_with_it() {
  Page page;
  page.line("1h Other income. Enter type and amount:", {70, 100, 330, 108});
  const int type = page.field({345, 98, 475, 110});
  page.line("1h", {480, 100, 490, 108});
  const int amount = page.field({505, 98, 576, 110});

  const auto without = page.keyed({});
  require_equal(key_of(without, type), std::string("1h Other income. Enter type and amount:"),
                "off, the entry after the line is keyed by the line");
  require_equal(key_of(without, amount), std::string("1h"), "and the box by the number");

  const auto with = page.keyed({.numbered_lines = true});
  const std::string line = "1h Other income. Enter type and amount: 1h";
  require_equal(key_of(with, type), line, "the entry by the line and its number");
  require_equal(key_of(with, amount), line, "and the box with it");
  require(field_of(with, type) == std::vector<int>({type}) &&
              field_of(with, amount) == std::vector<int>({amount}),
          "each a field of its own under that key");
}

void a_number_that_repeats_nothing_stays_the_key() {
  // No digit: a word that happens to start the line before it.
  Page words;
  words.line("Date of the first payment", {70, 100, 300, 108});
  words.line("Date", {480, 100, 500, 108});
  words.field({505, 98, 576, 110});
  require(same_keys(words, words.keyed({.numbered_lines = true}), words.keyed({})),
          "a word without a digit is no line number");

  // The same number at both ends of the row, and no line between them.
  Page bare;
  bare.line("13b", {70, 100, 84, 108});
  bare.line("13b", {480, 100, 494, 108});
  bare.field({505, 98, 576, 110});
  require(same_keys(bare, bare.keyed({.numbered_lines = true}), bare.keyed({})),
          "a number alone is no line");

  // The line that starts with the number stands on the row above.
  Page above;
  above.line("3a Dividends from the statements", {70, 80, 300, 88});
  above.line("3a", {480, 100, 492, 108});
  above.field({505, 98, 576, 110});
  require(same_keys(above, above.keyed({.numbered_lines = true}), above.keyed({})),
          "a line on another row is not repeated here");

  // Another line's number before the box.
  Page other;
  other.line("4a Pensions and annuities", {70, 100, 300, 108});
  other.line("4b", {480, 100, 492, 108});
  other.field({505, 98, 576, 110});
  require(same_keys(other, other.keyed({.numbered_lines = true}), other.keyed({})),
          "a number the line does not start with is not its repeat");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-numbered-lines-test",
      "a box keyed by its line's number, printed again before it, takes the line",
      {a_box_takes_the_line_its_number_repeats, a_line_that_names_a_field_takes_the_box_with_it,
       a_number_that_repeats_nothing_stays_the_key});
}
