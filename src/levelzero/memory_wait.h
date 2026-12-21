#pragma once

// What the Level Zero backend does when the GPU has no memory for it.
//
// Another process, or another model of this one, can hold the memory a run
// needs for a moment. So a refused allocation or submission is tried again:
// first every idle model of this process gives its activation memory back
// (MemoryReclaimers), then the step waits and repeats, up to a configured
// time. Only then does it fail, with InferenceMemoryExhausted, which reaches
// the caller as RESOURCE_EXHAUSTED. Native TensorRT does the same
// (src/tensorrt/run_leases.h).
//
// No Level Zero type appears here, so the policy is tested without a GPU
// (tests/level_zero_memory_wait_test.cpp).

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "grparse_inference_model.h"

namespace grparse::levelzero {

struct MemoryWaitOptions {
  std::chrono::milliseconds limit{std::chrono::seconds(300)};
  std::chrono::milliseconds first_backoff{50};
  std::chrono::milliseconds max_backoff{2000};
};

// GRPARSE_LEVEL_ZERO_MEMORY_WAIT_SECONDS (default 300; 0 to 86400). Throws
// std::invalid_argument naming the variable for a malformed value.
MemoryWaitOptions memory_wait_options_from_env();

// The models of one device that can give memory back while they are idle.
class MemoryReclaimers {
 public:
  // `reclaim` frees what it can without waiting for a run to end.
  void add(const void* owner, std::function<void()> reclaim) {
    std::lock_guard lock(mutex_);
    entries_.emplace_back(owner, std::move(reclaim));
  }
  // Returns once no reclaim of `owner` is running.
  void remove(const void* owner) {
    std::lock_guard lock(mutex_);
    std::erase_if(entries_, [&](const auto& entry) { return entry.first == owner; });
  }
  // Every model but `asking`, which is in the middle of a run.
  void reclaim(const void* asking) {
    std::lock_guard lock(mutex_);
    for (const auto& [owner, reclaim] : entries_) {
      if (owner != asking) reclaim();
    }
  }

 private:
  std::mutex mutex_;
  std::vector<std::pair<const void*, std::function<void()>>> entries_;
};

void report_memory_wait(std::string_view what, std::chrono::milliseconds waited);
std::string memory_wait_message(std::string_view what, std::chrono::milliseconds waited);

// Runs `attempt` until it answers true; false means the device had no
// memory. `reclaim` runs after each refusal.
template <typename Attempt, typename Reclaim>
void wait_for_device_memory(const MemoryWaitOptions& options, std::string_view what, Attempt&& attempt,
                            Reclaim&& reclaim) {
  if (attempt()) return;
  const auto short_since = std::chrono::steady_clock::now();
  const auto waited = [&] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - short_since);
  };
  auto backoff = options.first_backoff;
  for (;;) {
    reclaim();
    if (attempt()) {
      report_memory_wait(what, waited());
      return;
    }
    const auto left = options.limit - waited();
    if (left <= std::chrono::milliseconds::zero()) {
      throw InferenceMemoryExhausted(memory_wait_message(what, waited()));
    }
    std::this_thread::sleep_for(std::min(backoff, left));
    backoff = std::min(backoff * 2, options.max_backoff);
  }
}

}  // namespace grparse::levelzero
