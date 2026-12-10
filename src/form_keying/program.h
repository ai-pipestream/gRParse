#pragma once

// The integer program that chooses one association per value (the model
// half of docling keying/solver.py): one 0/1 column per active candidate,
// then auxiliary columns for blanks, shared keys, penalties and sides, in
// docling's construction order.

#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

// Cost of leaving a value without a key.
inline constexpr double kNullCost = 3.0;

// The candidates worth offering: cheaper than leaving all their members
// blank (a choice group: cheaper than nothing). Indices into `proposed`.
std::vector<int> active_candidates(const std::vector<const Candidate*>& proposed);

// The program over `active`. `taken` holds the values a checkbox block
// already keyed, which have no blank option.
Program build_program(const std::vector<int>& active,
                      const std::vector<const Candidate*>& proposed,
                      const std::vector<Value>& values, const std::vector<KeyText>& key_texts,
                      double h, const std::vector<bool>& taken);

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
