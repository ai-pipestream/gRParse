// Proves what the Level Zero backend does on a GPU without memory for it
// (src/levelzero/memory_wait.h): idle models give theirs back first, a
// refused step is repeated until the memory is there, the wait ends with
// InferenceMemoryExhausted, other failures pass through at once, and the
// setting is read strictly. A made-up device stands in for the GPU.

#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <string>

#include "levelzero/memory_wait.h"
#include "support/check.h"

namespace {

using grparse::InferenceMemoryExhausted;
using grparse::levelzero::MemoryReclaimers;
using grparse::levelzero::MemoryWaitOptions;
using grparse::levelzero::wait_for_device_memory;
using grparse_test::require;
using grparse_test::require_equal;
using namespace std::chrono_literals;

constexpr MemoryWaitOptions kPatient{.limit = 60s, .first_backoff = 1ms, .max_backoff = 4ms};

void verify_a_refused_step_is_repeated_until_it_fits() {
  int attempts = 0;
  int reclaims = 0;
  wait_for_device_memory(kPatient, "run", [&] { return ++attempts == 4; }, [&] { ++reclaims; });
  require_equal(attempts, 4, "tried until the memory was there");
  require_equal(reclaims, 3, "idle memory is asked for after each refusal");
}

void verify_a_step_that_fits_asks_nobody() {
  int reclaims = 0;
  wait_for_device_memory(kPatient, "run", [] { return true; }, [&] { ++reclaims; });
  require_equal(reclaims, 0, "nothing is taken from idle models");
}

void verify_the_wait_ends_with_a_memory_error() {
  for (const auto limit : {0ms, 20ms}) {
    std::string message;
    try {
      wait_for_device_memory({.limit = limit, .first_backoff = 1ms, .max_backoff = 4ms}, "allocation of 7 bytes",
                             [] { return false; }, [] {});
    } catch (const InferenceMemoryExhausted& error) {
      message = error.what();
    }
    require(message.contains("allocation of 7 bytes: no device memory after waiting"), "names the step: " + message);
  }
}

void verify_another_failure_is_not_waited_for() {
  int attempts = 0;
  bool thrown = false;
  try {
    wait_for_device_memory(
        kPatient, "run", [&]() -> bool { ++attempts; throw std::runtime_error("device lost"); }, [] {});
  } catch (const std::runtime_error&) {
    thrown = true;
  }
  require(thrown, "the failure reaches the caller");
  require_equal(attempts, 1, "after one attempt");
}

void verify_idle_models_give_memory_back_but_not_the_one_asking() {
  MemoryReclaimers reclaimers;
  int first = 0, second = 0, third = 0;
  reclaimers.add(&first, [&] { ++first; });
  reclaimers.add(&second, [&] { ++second; });
  reclaimers.add(&third, [&] { ++third; });
  reclaimers.remove(&third);
  reclaimers.reclaim(&first);
  require_equal(first, 0, "the model in the middle of a run keeps its memory");
  require_equal(second, 1, "an idle one gives it back");
  require_equal(third, 0, "one that is gone is not called");
}

void verify_the_setting() {
  constexpr const char* kName = "GRPARSE_LEVEL_ZERO_MEMORY_WAIT_SECONDS";
  unsetenv(kName);
  require(grparse::levelzero::memory_wait_options_from_env().limit == 300s, "the default");
  setenv(kName, "7", 1);
  require(grparse::levelzero::memory_wait_options_from_env().limit == 7s, "a set value");
  for (const char* bad : {"-1", "5s", "86401", "x"}) {
    setenv(kName, bad, 1);
    std::string message;
    try {
      (void)grparse::levelzero::memory_wait_options_from_env();
    } catch (const std::invalid_argument& error) {
      message = error.what();
    }
    require(message.contains(kName), std::string("refuses ") + bad);
  }
  unsetenv(kName);
}

}  // namespace

int main() {
  return grparse_test::run_test_main("level-zero-memory-wait-test", {
      verify_a_refused_step_is_repeated_until_it_fits,
      verify_a_step_that_fits_asks_nobody,
      verify_the_wait_ends_with_a_memory_error,
      verify_another_failure_is_not_waited_for,
      verify_idle_models_give_memory_back_but_not_the_one_asking,
      verify_the_setting,
  });
}
