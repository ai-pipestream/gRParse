#pragma once

// A set of text atoms (small non-negative integers) that iterates in the
// order CPython's set would. docling holds a key text's atoms in a
// frozenset and walks it when it builds the integer program; the order of
// that walk decides the order of the program's rows, so the port keeps the
// same hash table: open addressing, nine linear probes, then the perturbed
// jump (CPython Objects/setobject.c).

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace grparse::form_keying {

class AtomSet {
 public:
  AtomSet();

  // frozenset(atoms): the atoms added one by one.
  static AtomSet of(std::span<const int> atoms);
  // frozenset().union(*parts).
  static AtomSet joined(std::span<const AtomSet* const> parts);

  // The atoms in the order a Python loop over the frozenset yields them.
  std::vector<int> iteration() const;
  // The atoms in ascending order.
  const std::vector<int>& sorted() const { return sorted_; }

  size_t size() const { return sorted_.size(); }
  bool empty() const { return sorted_.empty(); }
  bool contains(int atom) const;
  // Set equality, whatever order either was built in.
  bool operator==(const AtomSet& other) const { return sorted_ == other.sorted_; }
  bool operator<(const AtomSet& other) const { return sorted_ < other.sorted_; }
  bool subset_of(const AtomSet& other) const;
  bool proper_subset_of(const AtomSet& other) const;
  bool disjoint(const AtomSet& other) const;

 private:
  void add(int64_t atom);
  void merge(const AtomSet& other);
  void resize(size_t min_used);
  static void insert_clean(std::vector<int64_t>& table, size_t mask, int64_t atom);

  // -1 marks an unused slot; a frozenset built only by adding has no dummies.
  std::vector<int64_t> table_;
  size_t mask_ = 7;
  size_t used_ = 0;
  std::vector<int> sorted_;
};

}  // namespace grparse::form_keying
