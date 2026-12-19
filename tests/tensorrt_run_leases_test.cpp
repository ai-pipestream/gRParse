// Proves how native TensorRT shares device memory among its runs
// (src/tensorrt/run_leases.h): a bounded number of leases, a run short of
// memory moving to the primary lease, waiting there for memory instead of
// failing, failing with InferenceMemoryExhausted only after the configured
// wait, and the environment that configures it.  No GPU is involved: a
// fake device hands out a fixed budget of "bytes".

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <latch>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "../src/tensorrt/run_leases.h"
#include "grparse_inference_model.h"
#include "support/check.h"

namespace {

using grparse::InferenceMemoryExhausted;
using grparse::trt::RunLeaseOptions;
using grparse::trt::RunLeases;
using grparse_test::require;
using grparse_test::require_equal;
using namespace std::chrono_literals;

// A device with `capacity` bytes, shared by every lease of a test.
struct FakeDevice {
  std::mutex mutex;
  size_t capacity = 0;
  size_t used = 0;

  void allocate(size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex);
    if (used + bytes > capacity) {
      throw InferenceMemoryExhausted(std::format("{} bytes wanted, {} free", bytes, capacity - used));
    }
    used += bytes;
  }
  void free(size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex);
    used -= bytes;
  }
  void set_capacity(size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex);
    capacity = bytes;
  }
};

FakeDevice* device = nullptr;  // the one each test installs

// Lease state with one growing buffer, as LeaseState's scratch.
struct FakeState {
  size_t held = 0;
  void reserve(size_t bytes) {
    if (bytes <= held) return;
    device->free(held);
    held = 0;
    device->allocate(bytes);
    held = bytes;
  }
  void trim() {
    device->free(held);
    held = 0;
  }
};

RunLeaseOptions fast(size_t leases, std::chrono::milliseconds wait) {
  RunLeaseOptions options;
  options.leases = leases;
  options.memory_wait = wait;
  options.first_backoff = 1ms;
  options.max_backoff = 5ms;
  return options;
}

void verify_concurrency_is_bounded_by_the_lease_count() {
  FakeDevice fake;
  fake.capacity = 1000;
  device = &fake;
  RunLeases<FakeState> leases(fast(2, 1s));
  std::atomic<int> running{0};
  std::atomic<int> peak{0};
  std::vector<std::thread> callers;
  for (int caller = 0; caller < 8; ++caller) {
    callers.emplace_back([&] {
      leases.run(
          [&](FakeState& state, size_t) {
            state.reserve(100);
            const int now = ++running;
            int seen = peak.load();
            while (now > seen && !peak.compare_exchange_weak(seen, now)) {
            }
            std::this_thread::sleep_for(2ms);
            --running;
            return 0;
          },
          "bounded");
    });
  }
  for (std::thread& caller : callers) caller.join();
  require(peak.load() <= 2, std::format("at most two runs at once, saw {}", peak.load()));
  require(fake.used <= 200, std::format("two leases hold at most two runs' memory, held {}", fake.used));
}

void verify_a_run_short_of_memory_moves_to_the_primary() {
  FakeDevice fake;
  fake.capacity = 500;
  device = &fake;
  RunLeases<FakeState> leases(fast(2, 1s));
  leases.run_on_primary([](FakeState& state, size_t) { state.reserve(400); return 0; }, "startup");
  // The primary is busy, so this run gets lease 1, which finds only 100
  // bytes free; it gives lease 1 back and runs on the primary once free.
  std::latch primary_held(1);
  std::latch release_primary(1);
  std::thread holder([&] {
    leases.run_on_primary(
        [&](FakeState&, size_t) {
          primary_held.count_down();
          release_primary.wait();
          return 0;
        },
        "holder");
  });
  primary_held.wait();
  std::thread releaser([&] {
    std::this_thread::sleep_for(20ms);
    release_primary.count_down();
  });
  size_t ran_on = 99;
  leases.run(
      [&](FakeState& state, size_t index) {
        state.reserve(300);
        ran_on = index;
        return 0;
      },
      "wide");
  holder.join();
  releaser.join();
  require_equal(ran_on, size_t{0}, "the wide run finished on the primary");
  require_equal(leases.counts().moved_to_primary, uint64_t{1}, "one move to the primary");
  require_equal(leases.counts().memory_exhausted, uint64_t{0}, "nothing failed");
}

void verify_the_primary_waits_for_memory_to_come_back() {
  FakeDevice fake;
  fake.capacity = 100;  // another process holds the rest of the card
  device = &fake;
  RunLeases<FakeState> leases(fast(1, 2s));
  std::thread other_process_exits([&] {
    std::this_thread::sleep_for(50ms);
    fake.set_capacity(1000);
  });
  const int result = leases.run(
      [](FakeState& state, size_t) {
        state.reserve(600);
        return 7;
      },
      "layout");
  other_process_exits.join();
  require_equal(result, 7, "the run ran once memory came back, and returned its result");
  require_equal(leases.counts().memory_waits, uint64_t{1}, "the wait is counted");
}

void verify_the_wait_ends_in_inference_memory_exhausted() {
  FakeDevice fake;
  fake.capacity = 100;
  device = &fake;
  RunLeases<FakeState> leases(fast(2, 40ms));
  int attempts = 0;
  std::string message;
  const auto started = std::chrono::steady_clock::now();
  try {
    leases.run(
        [&](FakeState& state, size_t) {
          ++attempts;
          state.reserve(600);
          return 0;
        },
        "OCR detection");
    require(false, "a device that never frees memory must fail the run");
  } catch (const InferenceMemoryExhausted& error) {
    message = error.what();
  }
  const auto waited = std::chrono::steady_clock::now() - started;
  require(waited >= 40ms, "the run waited the configured time before failing");
  require(attempts > 2, std::format("the run retried while it waited, {} attempts", attempts));
  require(message.starts_with("OCR detection: no device memory after waiting"),
          "the error names the run and the wait: " + message);
  require(message.find("600 bytes wanted, 100 free") != std::string::npos,
          "the error keeps the allocation's own text: " + message);
  require_equal(leases.counts().memory_exhausted, uint64_t{1}, "the failure is counted");
}

void verify_other_errors_are_not_retried() {
  FakeDevice fake;
  fake.capacity = 1000;
  device = &fake;
  RunLeases<FakeState> leases(fast(2, 1s));
  int attempts = 0;
  bool thrown = false;
  try {
    leases.run([&](FakeState&, size_t) -> int { ++attempts; throw std::invalid_argument("bad shape"); },
               "rec");
  } catch (const std::invalid_argument&) {
    thrown = true;
  }
  require(thrown && attempts == 1, "a shape error fails at once, untouched");
  // The lease went back: a following run is not blocked.
  require_equal(leases.run([](FakeState&, size_t) { return 3; }, "next"), 3, "the lease was released");
}

void verify_idle_leases_are_trimmed_for_the_primary() {
  FakeDevice fake;
  fake.capacity = 1000;
  device = &fake;
  RunLeases<FakeState> leases(fast(2, 1s));
  leases.run_on_primary([](FakeState& state, size_t) { state.reserve(300); return 0; }, "startup");
  // Lease 1 grows to 600 while the primary is busy, then goes idle.
  std::latch primary_held(1);
  std::latch release_primary(1);
  std::thread holder([&] {
    leases.run_on_primary(
        [&](FakeState&, size_t) {
          primary_held.count_down();
          release_primary.wait();
          return 0;
        },
        "holder");
  });
  primary_held.wait();
  leases.run([](FakeState& state, size_t index) {
    require_equal(index, size_t{1}, "the busy primary sends the run to lease 1");
    state.reserve(600);
    return 0;
  }, "grow");
  release_primary.count_down();
  holder.join();
  // Now the primary needs 700: only trimming idle lease 1 makes room.
  leases.run_on_primary([](FakeState& state, size_t) { state.reserve(700); return 0; }, "wider");
  require_equal(fake.used, size_t{700}, "lease 1 was trimmed and the primary holds the widest run");
}

void verify_environment() {
  ::unsetenv("GRPARSE_TENSORRT_RUNS");
  ::unsetenv("GRPARSE_PAGE_WORKERS");
  ::unsetenv("GRPARSE_TENSORRT_MEMORY_WAIT_SECONDS");
  auto options = grparse::trt::run_lease_options_from_env();
  require_equal(options.leases, size_t{2}, "two leases by default");
  require(options.memory_wait == 300s, "five minutes of waiting by default");
  ::setenv("GRPARSE_PAGE_WORKERS", "3", 1);
  require_equal(grparse::trt::run_lease_options_from_env().leases, size_t{3}, "one per page worker");
  ::setenv("GRPARSE_TENSORRT_RUNS", "1", 1);
  ::setenv("GRPARSE_TENSORRT_MEMORY_WAIT_SECONDS", "0", 1);
  options = grparse::trt::run_lease_options_from_env();
  require_equal(options.leases, size_t{1}, "GRPARSE_TENSORRT_RUNS wins");
  require(options.memory_wait == 0s, "a zero wait is allowed");
  ::setenv("GRPARSE_TENSORRT_RUNS", "0", 1);
  bool refused = false;
  try {
    (void)grparse::trt::run_lease_options_from_env();
  } catch (const std::invalid_argument& error) {
    refused = std::string(error.what()).starts_with("GRPARSE_TENSORRT_RUNS");
  }
  require(refused, "zero runs is refused, naming the variable");
  ::unsetenv("GRPARSE_TENSORRT_RUNS");
  ::unsetenv("GRPARSE_PAGE_WORKERS");
  ::unsetenv("GRPARSE_TENSORRT_MEMORY_WAIT_SECONDS");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("tensorrt-run-leases-test", "all checks passed", {
      verify_concurrency_is_bounded_by_the_lease_count,
      verify_a_run_short_of_memory_moves_to_the_primary,
      verify_the_primary_waits_for_memory_to_come_back,
      verify_the_wait_ends_in_inference_memory_exhausted,
      verify_other_errors_are_not_retried,
      verify_idle_leases_are_trimmed_for_the_primary,
      verify_environment,
  });
}
