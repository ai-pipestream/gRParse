#pragma once

// Symmetry of repeated fields: alternating runs and one side per structure
// (docling keying/symmetry.py). Both rules read the geometry of like
// fields laid out along rows and columns, and both only add costs: strong
// local evidence can still win.

#include <map>
#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

// Above the usual gap between a key before and one after a value (a cell
// difference, 1) and below leaving a value blank (3).
inline constexpr double kSequenceCost = 1.5;
// One cell difference: a single field breaking a repeated structure's side
// must have clearly better local evidence than its siblings.
inline constexpr double kSideCost = 1.0;

// The side each value of a decided alternating run reads its key from.
// `candidates` are the proposed candidates, by pointer so the caller can
// pass a filtered view.
std::map<int, Side> sequences(const std::vector<Value>& values,
                              const std::vector<KeyText>& key_texts,
                              const std::vector<const Candidate*>& candidates, double null_cost,
                              double h);

// Charges every association of a run's value but its key on the run's side.
void mark_sequences(const std::vector<Candidate*>& candidates, const std::map<int, Side>& sides);

// Groups of at least three like fields repeated along rows and columns,
// ordered by their first value.
std::vector<std::vector<int>> structures(const std::vector<Value>& values,
                                         const std::vector<KeyText>& key_texts,
                                         const std::vector<const Candidate*>& candidates,
                                         double null_cost);

// docling's UnionFind.get_groups(): the groups in the order of their first
// element, each in element order.
std::vector<std::vector<int>> union_groups(const std::vector<int>& elements,
                                           const std::vector<std::pair<int, int>>& unions);

}  // namespace grparse::form_keying
