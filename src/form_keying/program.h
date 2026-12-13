#pragma once

// The integer program that chooses one association per value: one 0/1
// column per active candidate, then auxiliary columns for blanks, shared
// keys, penalties and sides, always built in the same order.

#include <vector>

#include "form_keying/printed_cells.h"
#include "form_keying/types.h"

namespace grparse::form_keying {

// Cost of leaving a value without a key.
inline constexpr double kNullCost = 3.0;

// The candidates worth offering: cheaper than leaving all their members
// blank (a choice group: cheaper than nothing). Indices into `proposed`.
std::vector<int> active_candidates(const std::vector<const Candidate*>& proposed);

// The steps of the program the reference does not have; all off, the
// program is the reference's row for row.
struct ProgramRules {
  // Two neighbours that can each be read from one side only pay nothing
  // for reading different sides (AssignOptions::printed_sides).
  bool printed_sides = false;
  // Fields on one line that each hold a word of one text share it
  // (AssignOptions::printed_across).
  bool printed_across = false;
  // Text boxes side by side on one line share a key (AssignOptions::parts).
  bool parts = false;
  // The text boxes of one line that follow one label, with no lettered
  // text between them, share it (AssignOptions::label_runs).
  bool label_runs = false;
  // The fields under the head of one printed cell share the head
  // (AssignOptions::printed_cells). Null, no rules are read.
  const PrintedCells* printed_cells = nullptr;
  // One exclusion row per word and one switch per group
  // (AssignOptions::compact_program).
  bool compact = false;
};

// The program over `active`. `taken` holds the values a checkbox block
// already keyed, which have no blank option.
Program build_program(const std::vector<int>& active,
                      const std::vector<const Candidate*>& proposed,
                      const std::vector<Value>& values, const std::vector<KeyText>& key_texts,
                      double h, const std::vector<bool>& taken, const ProgramRules& rules = {});

// A crossing or transition penalty between two active columns.
struct PenalizedPair {
  int a = 0;
  int b = 0;
  double penalty = 0.0;
};

// Pairs of active columns with a penalty, ordered by (a, b).
std::vector<PenalizedPair> penalized_pairs(const std::vector<int>& active,
                                           const std::vector<const Candidate*>& proposed,
                                           const std::vector<Value>& values,
                                           const std::vector<KeyText>& key_texts, double h);

}  // namespace grparse::form_keying
