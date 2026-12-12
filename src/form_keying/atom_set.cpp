#include "form_keying/atom_set.h"

#include <algorithm>

namespace grparse::form_keying {
namespace {

constexpr size_t kMinSize = 8;
constexpr size_t kLinearProbes = 9;
constexpr int kPerturbShift = 5;
constexpr int64_t kUnused = -1;

}  // namespace

AtomSet::AtomSet() : table_(kMinSize, kUnused) {}

AtomSet AtomSet::of(std::span<const int> atoms) {
  AtomSet set;
  for (const int atom : atoms) set.add(atom);
  return set;
}

AtomSet AtomSet::joined(std::span<const AtomSet* const> parts) {
  AtomSet set;
  for (const AtomSet* part : parts) set.merge(*part);
  return set;
}

std::vector<int> AtomSet::iteration() const {
  std::vector<int> order;
  order.reserve(used_);
  for (const int64_t slot : table_) {
    if (slot != kUnused) order.push_back(static_cast<int>(slot));
  }
  return order;
}

bool AtomSet::contains(int atom) const {
  return std::binary_search(sorted_.begin(), sorted_.end(), atom);
}

bool AtomSet::subset_of(const AtomSet& other) const {
  return std::includes(other.sorted_.begin(), other.sorted_.end(), sorted_.begin(),
                       sorted_.end());
}

bool AtomSet::proper_subset_of(const AtomSet& other) const {
  return sorted_.size() < other.sorted_.size() && subset_of(other);
}

bool AtomSet::disjoint(const AtomSet& other) const {
  auto a = sorted_.begin();
  auto b = other.sorted_.begin();
  while (a != sorted_.end() && b != other.sorted_.end()) {
    if (*a == *b) return false;
    if (*a < *b) {
      ++a;
    } else {
      ++b;
    }
  }
  return true;
}

// set_insert_clean: the slot search of a table known to hold no equal key.
void AtomSet::insert_clean(std::vector<int64_t>& table, size_t mask, int64_t atom) {
  size_t perturb = static_cast<size_t>(atom);
  size_t i = static_cast<size_t>(atom) & mask;
  while (true) {
    if (table[i] == kUnused) {
      table[i] = atom;
      return;
    }
    if (i + kLinearProbes <= mask) {
      for (size_t j = 1; j <= kLinearProbes; ++j) {
        if (table[i + j] == kUnused) {
          table[i + j] = atom;
          return;
        }
      }
    }
    perturb >>= kPerturbShift;
    i = (i * 5 + 1 + perturb) & mask;
  }
}

// set_table_resize: the smallest power of two above min_used, refilled in
// the old table's slot order.
void AtomSet::resize(size_t min_used) {
  size_t size = kMinSize;
  while (size <= min_used) size <<= 1;
  // A small table without dummies is left as it is.
  if (size == kMinSize && table_.size() == kMinSize) return;
  std::vector<int64_t> table(size, kUnused);
  for (const int64_t slot : table_) {
    if (slot != kUnused) insert_clean(table, size - 1, slot);
  }
  table_ = std::move(table);
  mask_ = size - 1;
}

// set_add_entry for a key whose hash is the key itself.
void AtomSet::add(int64_t atom) {
  size_t perturb = static_cast<size_t>(atom);
  size_t i = static_cast<size_t>(atom) & mask_;
  while (true) {
    const size_t probes = (i + kLinearProbes <= mask_) ? kLinearProbes : 0;
    for (size_t j = 0; j <= probes; ++j) {
      const int64_t slot = table_[i + j];
      if (slot == atom) return;
      if (slot == kUnused) {
        table_[i + j] = atom;
        ++used_;
        sorted_.insert(std::upper_bound(sorted_.begin(), sorted_.end(), static_cast<int>(atom)),
                       static_cast<int>(atom));
        if (used_ * 5 >= mask_ * 3) resize(used_ > 50000 ? used_ * 2 : used_ * 4);
        return;
      }
    }
    perturb >>= kPerturbShift;
    i = (i * 5 + 1 + perturb) & mask_;
  }
}

// set_merge: one resize up front, a slot-for-slot copy into an empty table
// of the same size, clean inserts into any other empty table, and ordinary
// adds otherwise, always in the other table's slot order.
void AtomSet::merge(const AtomSet& other) {
  if (&other == this || other.used_ == 0) return;
  if ((used_ + other.used_) * 5 >= mask_ * 3) resize((used_ + other.used_) * 2);
  if (used_ == 0 && mask_ == other.mask_) {
    table_ = other.table_;
    used_ = other.used_;
    sorted_ = other.sorted_;
    return;
  }
  if (used_ == 0) {
    for (const int64_t slot : other.table_) {
      if (slot != kUnused) insert_clean(table_, mask_, slot);
    }
    used_ = other.used_;
    sorted_ = other.sorted_;
    return;
  }
  for (const int64_t slot : other.table_) {
    if (slot != kUnused) add(slot);
  }
}

}  // namespace grparse::form_keying
