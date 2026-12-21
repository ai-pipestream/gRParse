#pragma once

// How the native TensorRT backend shares one GPU's memory among its runs.
//
// A run needs a stream, activation memory for the profile it runs and
// buffers for its inputs and outputs.  Before this, every engine kept one
// such set per concurrent caller and never gave any back, so seven engines
// times the peak concurrency each held activation memory sized for their
// widest profile, and a cudaMalloc that failed because another process held
// the card failed the document outright.
//
// RunLeases holds a fixed number of leases per device, shared by every
// engine.  A run takes a lease, so the activation memory of the whole
// process is the lease count times the widest run, whatever the number of
// engines or callers.  Lease 0, the primary, is reserved at startup for the
// widest engine and never trimmed, so one run can always proceed.  A run
// that finds no device memory gives its own lease back and runs on the
// primary; a run on the primary that finds none trims every idle lease and
// waits for memory to come back, up to a configured time.  When the wait
// runs out the run fails with InferenceMemoryExhausted, which names the
// memory it needed; nothing else runs in its place.
//
// No CUDA type appears here, so the policy is tested without a GPU
// (tests/tensorrt_run_leases_test.cpp); src/tensorrt/tensorrt_model.cpp
// supplies the CUDA state.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <string_view>
#include <utility>
#include <vector>

#include "grparse_inference_model.h"

namespace grparse::trt {

struct RunLeaseOptions {
  // Concurrent runs per device: the lease count.
  size_t leases = 2;
  // How long a run on the primary lease waits for device memory to come
  // back before it fails.
  std::chrono::milliseconds memory_wait{std::chrono::seconds(300)};
  std::chrono::milliseconds first_backoff{50};
  std::chrono::milliseconds max_backoff{2000};
};

// GRPARSE_TENSORRT_RUNS (default GRPARSE_PAGE_WORKERS, else 2; 1 to 64) and
// GRPARSE_TENSORRT_MEMORY_WAIT_SECONDS (default 300; 0 to 86400).  Throws
// std::invalid_argument naming the variable for a malformed value.
RunLeaseOptions run_lease_options_from_env();

struct RunLeaseCounts {
  uint64_t memory_waits = 0;      // runs that waited for device memory and then ran
  uint64_t memory_exhausted = 0;  // runs that waited out memory_wait and failed
  uint64_t moved_to_primary = 0;  // runs that gave their lease back for the primary
};

// State is the per-lease device state.  It needs a default constructor and
// `void trim()`, which frees what it can; State's allocations throw
// InferenceMemoryExhausted when the device has no memory for them.
template <typename State>
class RunLeases {
 public:
  explicit RunLeases(RunLeaseOptions options) : options_(options) {
    options_.leases = std::max<size_t>(1, options_.leases);
    for (size_t index = 0; index < options_.leases; ++index) {
      states_.push_back(std::make_unique<State>());
      idle_.push_back(true);
    }
  }
  RunLeases(const RunLeases&) = delete;
  RunLeases& operator=(const RunLeases&) = delete;

  size_t size() const { return states_.size(); }
  const RunLeaseOptions& options() const { return options_; }

  // Runs body(State&, lease index) on a lease, as described above; returns
  // what body returns.  `what` names the run in the error.
  template <typename Body>
  auto run(Body&& body, std::string_view what) {
    return run_from(acquire(std::nullopt), std::forward<Body>(body), what);
  }

  // Runs body on the primary lease only: the startup reservation.
  template <typename Body>
  auto run_on_primary(Body&& body, std::string_view what) {
    return run_from(acquire(size_t{0}), std::forward<Body>(body), what);
  }

  RunLeaseCounts counts() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return counts_;
  }

 private:
  // Takes `wanted` when given, else the primary if idle, else any idle
  // lease; blocks until one is free.
  size_t acquire(std::optional<size_t> wanted) {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
      if (wanted.has_value()) {
        if (idle_[*wanted]) return take(*wanted);
      } else {
        for (size_t index = 0; index < idle_.size(); ++index) {
          if (idle_[index]) return take(index);
        }
      }
      released_.wait(lock);
    }
  }

  size_t take(size_t index) {
    idle_[index] = false;
    return index;
  }

  void release(size_t index) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      idle_[index] = true;
    }
    released_.notify_all();
  }

  // Frees the memory of every idle lease but the primary.
  void trim_idle() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t index = 1; index < states_.size(); ++index) {
      if (idle_[index]) states_[index]->trim();
    }
  }

  void count(uint64_t RunLeaseCounts::* field) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++(counts_.*field);
  }

  // Gives its lease back when the run ends, however it ends.
  class Held {
   public:
    Held(RunLeases* owner, size_t index) : owner_(owner), index_(index) {}
    ~Held() { owner_->release(index_); }
    Held(const Held&) = delete;
    Held& operator=(const Held&) = delete;
    size_t index() const { return index_; }

   private:
    RunLeases* owner_;
    size_t index_;
  };

  template <typename Body>
  auto run_from(size_t lease, Body&& body, std::string_view what) {
    std::optional<Held> held;
    held.emplace(this, lease);
    // The wait is measured from the first refusal on the primary: time spent
    // queued for a lease is not time spent short of memory.
    std::optional<std::chrono::steady_clock::time_point> short_since;
    auto backoff = options_.first_backoff;
    for (;;) {
      try {
        auto result = body(*states_[held->index()], held->index());
        if (short_since.has_value()) {
          count(&RunLeaseCounts::memory_waits);
          std::println(stderr, "gRParse TensorRT: {} waited {} ms for device memory", what,
                       std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - *short_since)
                           .count());
        }
        return result;
      } catch (const InferenceMemoryExhausted& error) {
        if (held->index() != 0) {
          // This lease's memory goes back to the device, and the run moves
          // to the primary, which holds the widest run's memory.
          states_[held->index()]->trim();
          held.reset();
          count(&RunLeaseCounts::moved_to_primary);
          held.emplace(this, acquire(size_t{0}));
          continue;
        }
        trim_idle();
        const auto now = std::chrono::steady_clock::now();
        if (!short_since.has_value()) short_since = now;
        const auto elapsed = now - *short_since;
        if (elapsed >= options_.memory_wait) {
          count(&RunLeaseCounts::memory_exhausted);
          throw InferenceMemoryExhausted(std::format(
              "{}: no device memory after waiting {} ms: {}", what,
              std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
              error.what()));
        }
        std::unique_lock<std::mutex> lock(mutex_);
        released_.wait_for(lock, backoff);
        backoff = std::min(backoff * 2, options_.max_backoff);
      }
    }
  }

  RunLeaseOptions options_;
  std::vector<std::unique_ptr<State>> states_;
  mutable std::mutex mutex_;
  std::condition_variable released_;
  std::vector<bool> idle_;
  RunLeaseCounts counts_;
};

}  // namespace grparse::trt
