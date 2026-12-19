#pragma once

// Candidate key-value associations and their costs .

#include <cstddef>
#include <optional>
#include <vector>

#include "form_keying/leaders.h"
#include "form_keying/printed_cells.h"
#include "form_keying/types.h"

namespace grparse::form_keying {

// The search for a page's candidates compares boxes with boxes, and what it
// compares grows much faster than the page does where many fields stand side
// by side: 300 of them under 300 words made half a million candidates. It
// counts the comparisons and gives up past a limit, the same on every
// machine.
class SearchSteps {
 public:
  explicit SearchSteps(size_t limit) : left_(limit) {}
  // Takes `count` steps; false once the limit is passed, and from then on.
  bool take(size_t count) {
    if (count > left_) {
      passed_ = true;
      left_ = 0;
    } else {
      left_ -= count;
    }
    return !passed_;
  }

 private:
  size_t left_;
  bool passed_ = false;
};

// Same kind and size, aligned along the line a shared key runs along.
bool siblings(const Value& a, const Value& b, Side side);

// What a key that is weak evidence pays: no letters, page furniture, or a
// short printed component between two text boxes.
double role_cost(const KeyText& key_text, const std::vector<Value>& values, double h);

// Cost terms of a key over several values (clauses and composite fields).
Features local_features(const KeyText& key_text, const std::vector<int>& members,
                        const std::vector<Value>& values, double h);

// Whether a word of the text is printed inside the field: one of the
// field's words (Value::printed) lies at least half under the text. A text
// set across a row of boxes is longer than each box and thinner, so it
// need not cover half of a box's area to be the text printed in it.
bool printed_in(const Box& key_text, const Value& value);

// The steps of the candidates the reference does not have, each as its
// AssignOptions member; all off, the candidates are the reference's.
struct CandidateRules {
  // A text with a word inside a field is inside it.
  bool printed_across = false;
  // A text touching a field from above or below is in its cell only when
  // it starts near the field's left edge.
  bool passing_lines = false;
  // Past the distance cap the nearer key costs a little less.
  bool nearer_keys = false;
  // A blank right after a check box label is in that label's cell.
  bool option_entries = false;
  // A text over or under a field in one printed cell with it, the cell of
  // that field's line alone, is in the field's cell. Null, no rules are read.
  const PrintedCells* printed_cells = nullptr;
  // A page header or footer set over a field in the field's own cell does
  // not pay furniture's cost.
  bool furniture_labels = false;
  // A blank right after the end of a whole label, on the label's last
  // line, is in that label's cell, with the boxes set side by side after
  // it as its parts.
  bool label_blanks = false;
  // A page header or footer that a leader of dots ties to a field on its
  // line does not pay furniture's cost. Null, no leader is read.
  const Leaders* leaders = nullptr;
  // The text printed right after a check box on its line is that box's
  // label: it is no prompt of a group of boxes the box is not among.
  bool option_labels = false;
};

// Every candidate of the page: single keys, inline clauses, composite
// fields and choice groups, in a fixed order; nullopt when finding them
// takes more than `max_steps` (SearchSteps).
std::optional<std::vector<Candidate>> candidates_for(const std::vector<Value>& values,
                                                     const std::vector<KeyText>& key_texts,
                                                     double h, const CandidateRules& rules,
                                                     size_t max_steps);

// Appends the candidates that key several values at once with `key_text`
// (index `li`): an inline clause and the composite fields under it. False
// when `steps` ran out.
bool add_multi_value_candidates(const std::vector<Value>& values,
                                const std::vector<KeyText>& key_texts, double h, int li,
                                const std::vector<int>& eligible, SearchSteps* steps,
                                std::vector<Candidate>* candidates);

// The check box that a text at `text` is the label of: the one on whose
// line the text starts, no farther than a line height after the box. -1
// when there is none.
int box_before(const Box& text, const std::vector<Value>& values, double h);

// Appends the shared prompts of checkbox runs and same-named checkboxes.
// With `option_labels` the label of a check box (box_before) is no prompt
// of a group that box is not in. False when `steps` ran out.
bool add_choice_groups(const std::vector<Value>& values, const std::vector<KeyText>& key_texts,
                       double h, bool option_labels, SearchSteps* steps,
                       std::vector<Candidate>* candidates);

}  // namespace grparse::form_keying
