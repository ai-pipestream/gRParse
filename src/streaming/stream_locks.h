#pragma once

#include <cassert>
#include <mutex>

namespace grparse::streaming {

// Debug lock-order counters. A thread that holds a reactor's mutex_ must
// not then take that reactor's assembly_mutex_; the order is always
// assembly_mutex_ then mutex_. gRPC callbacks take only mutex_.
#ifndef NDEBUG
struct StreamLockOrder {
  static inline thread_local int assembly = 0;
  static inline thread_local int reactor = 0;
};
#endif

class AssemblyMutex {
 public:
  void lock() {
#ifndef NDEBUG
    assert(StreamLockOrder::reactor == 0 &&
           "lock order is assembly_mutex_ then mutex_");
#endif
    mutex_.lock();
#ifndef NDEBUG
    ++StreamLockOrder::assembly;
#endif
  }
  void unlock() {
#ifndef NDEBUG
    --StreamLockOrder::assembly;
#endif
    mutex_.unlock();
  }

 private:
  std::mutex mutex_;
};

class ReactorMutex {
 public:
  void lock() {
    mutex_.lock();
#ifndef NDEBUG
    ++StreamLockOrder::reactor;
#endif
  }
  void unlock() {
#ifndef NDEBUG
    --StreamLockOrder::reactor;
#endif
    mutex_.unlock();
  }

 private:
  std::mutex mutex_;
};

}  // namespace grparse::streaming
