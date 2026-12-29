// How long a test may take over something that must not be slow. Test-only.
#ifndef GRPARSE_TESTS_SUPPORT_PROCESSOR_TIME_H
#define GRPARSE_TESTS_SUPPORT_PROCESSOR_TIME_H

#include <ctime>
#include <limits>

namespace grparse_test {

// The processor time the test has used so far, of all its threads. The clock on
// the wall also counts the waits for a processor: pages that take 0.4 s of work
// took 5.4 s on a build machine four times oversubscribed.
inline double processor_seconds() {
  return static_cast<double>(std::clock()) / static_cast<double>(CLOCKS_PER_SEC);
}

// The limit of a test that needs `seconds` at most. There is none under the
// sanitizer, whose own work on each allocation and access would count too: a
// page of links that takes 3 s takes 12 s there. The image builds check the
// time.
constexpr double processor_limit([[maybe_unused]] double seconds) {
#if defined(__SANITIZE_ADDRESS__)
  return std::numeric_limits<double>::infinity();
#else
  return seconds;
#endif
}

}  // namespace grparse_test

#endif  // GRPARSE_TESTS_SUPPORT_PROCESSOR_TIME_H
