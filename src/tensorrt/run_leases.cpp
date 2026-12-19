#include "run_leases.h"

#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>

namespace grparse::trt {
namespace {

// The value of `name` as a whole number in [minimum, maximum], or nullopt
// when unset or empty.
std::optional<size_t> read_count(const char* name, size_t minimum, size_t maximum) {
  const char* raw = std::getenv(name);
  if (raw == nullptr || *raw == '\0') return std::nullopt;
  const std::string_view text(raw);
  size_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc() || end != text.data() + text.size() || value < minimum || value > maximum) {
    throw std::invalid_argument(std::format("{} must be a whole number from {} to {}, got \"{}\"",
                                            name, minimum, maximum, text));
  }
  return value;
}

}  // namespace

RunLeaseOptions run_lease_options_from_env() {
  RunLeaseOptions options;
  // One lease per page worker by default, the concurrency the scheduler runs
  // the image models at; any other caller queues for a lease, it does not
  // fail for want of one.
  if (const auto runs = read_count("GRPARSE_TENSORRT_RUNS", 1, 64)) {
    options.leases = *runs;
  } else if (const auto workers = read_count("GRPARSE_PAGE_WORKERS", 1, 64)) {
    options.leases = *workers;
  }
  if (const auto seconds = read_count("GRPARSE_TENSORRT_MEMORY_WAIT_SECONDS", 0, 86400)) {
    options.memory_wait = std::chrono::seconds(*seconds);
  }
  return options;
}

}  // namespace grparse::trt
