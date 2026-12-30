// What a piece of code writes to stderr, for a test of a log line.  Header
// only, and test-only: nothing under src/ or include/ may include it.
#ifndef GRPARSE_TESTS_SUPPORT_STDERR_CAPTURE_H
#define GRPARSE_TESTS_SUPPORT_STDERR_CAPTURE_H

#include <unistd.h>

#include <cstddef>
#include <cstdio>
#include <string>

#include "support/check.h"

namespace grparse_test {

// Runs `body` with stderr redirected into a pipe and returns what it wrote.
// For output that fits a pipe's buffer: nothing reads while `body` runs.
template <typename Body>
std::string captured_stderr(Body body) {
  int ends[2];
  require(::pipe(ends) == 0, "a pipe for the capture");
  std::fflush(stderr);
  const int saved = ::dup(STDERR_FILENO);
  ::dup2(ends[1], STDERR_FILENO);
  ::close(ends[1]);
  body();
  std::fflush(stderr);
  ::dup2(saved, STDERR_FILENO);
  ::close(saved);
  std::string out;
  char buffer[4096];
  for (ssize_t got; (got = ::read(ends[0], buffer, sizeof buffer)) > 0;) {
    out.append(buffer, static_cast<std::size_t>(got));
  }
  ::close(ends[0]);
  return out;
}

}  // namespace grparse_test

#endif  // GRPARSE_TESTS_SUPPORT_STDERR_CAPTURE_H
