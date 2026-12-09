#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <utility>

namespace grparse {

// Hands per-page results out in page order, whatever order they arrive in.
//
// A peer that works on several pages at once answers them as they finish, so
// page 3 can arrive before page 2. A consumer that appended each answer as
// it came would lay the document out in completion order: the body, every
// export and the generation traces would read 1, 3, 2. settle() holds an
// answer until every page before it has settled, then releases the run that
// has become contiguous, ascending. A page that settles with nothing to hand
// out (it failed) still moves the order on. flush() releases what is left,
// ascending, once no more answers will come: the pages before those never
// settled.
//
// What it holds at once is the peer's out-of-order window (its concurrency)
// while every page is answered, and at most the answered pages when an early
// page never is. Not thread-safe: one thread settles, and flush() runs after
// that thread is done.
template <typename Value>
class InPageOrder {
 public:
  // `first_page` is the page the order starts at: nothing is held back for
  // a page before it.
  explicit InPageOrder(int first_page) : next_(first_page) {}

  // Records the result of `page_no` (std::nullopt: the page is settled and
  // has nothing to hand out) and calls emit(page_no, Value&&) for every
  // result that is now in order. A page settled twice keeps its last result
  // while it is still held; the caller refuses second answers before this.
  template <typename Emit>
  void settle(int page_no, std::optional<Value> value, Emit&& emit) {
    held_.insert_or_assign(page_no, std::move(value));
    while (!held_.empty() && held_.begin()->first <= next_) release_first(emit);
  }

  // Calls emit for everything still held, ascending, and moves the order
  // past it. Calling it again does nothing.
  template <typename Emit>
  void flush(Emit&& emit) {
    while (!held_.empty()) release_first(emit);
  }

  // Results waiting for an earlier page.
  std::size_t held() const { return held_.size(); }
  // The page the order is waiting for.
  int next_page() const { return next_; }

 private:
  template <typename Emit>
  void release_first(Emit& emit) {
    auto node = held_.extract(held_.begin());
    if (node.key() >= next_) next_ = node.key() + 1;
    if (node.mapped().has_value()) emit(node.key(), std::move(*node.mapped()));
  }

  int next_;
  std::map<int, std::optional<Value>> held_;
};

}  // namespace grparse
