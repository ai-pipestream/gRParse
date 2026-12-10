#pragma once

// Candidate key-value associations and their costs (docling
// keying/candidates.py).

#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

// Same kind and size, aligned along the line a shared key runs along.
bool siblings(const Value& a, const Value& b, Side side);

// What a key that is weak evidence pays: no letters, page furniture, or a
// short printed component between two text boxes.
double role_cost(const KeyText& key_text, const std::vector<Value>& values, double h);

// Cost terms of a key over several values (clauses and composite fields).
Features local_features(const KeyText& key_text, const std::vector<int>& members,
                        const std::vector<Value>& values, double h);

// Every candidate of the page: single keys, inline clauses, composite
// fields and choice groups, in docling's order.
std::vector<Candidate> candidates_for(const std::vector<Value>& values,
                                      const std::vector<KeyText>& key_texts, double h);

// Appends the candidates that key several values at once with `key_text`
// (index `li`): an inline clause and the composite fields under it.
void add_multi_value_candidates(const std::vector<Value>& values,
                                const std::vector<KeyText>& key_texts, double h, int li,
                                const std::vector<int>& eligible,
                                std::vector<Candidate>* candidates);

// Appends the shared prompts of checkbox runs and same-named checkboxes.
void add_choice_groups(const std::vector<Value>& values, const std::vector<KeyText>& key_texts,
                       double h, std::vector<Candidate>* candidates);

}  // namespace grparse::form_keying
