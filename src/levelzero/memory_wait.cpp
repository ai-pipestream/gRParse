#include "levelzero/memory_wait.h"

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <print>
#include <stdexcept>

namespace grparse::levelzero {

MemoryWaitOptions memory_wait_options_from_env() {
  constexpr const char* kName = "GRPARSE_LEVEL_ZERO_MEMORY_WAIT_SECONDS";
  constexpr int kMaximum = 86400;
  MemoryWaitOptions options;
  const char* raw = std::getenv(kName);
  if (raw == nullptr || *raw == '\0') return options;
  const std::string_view text(raw);
  int seconds = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), seconds);
  if (error != std::errc() || end != text.data() + text.size() || seconds < 0 || seconds > kMaximum) {
    throw std::invalid_argument(
        std::format("{} must be a whole number from 0 to {}, got \"{}\"", kName, kMaximum, text));
  }
  options.limit = std::chrono::seconds(seconds);
  return options;
}

void report_memory_wait(std::string_view what, std::chrono::milliseconds waited) {
  std::println(stderr, "gRParse Level Zero: {} waited {} ms for device memory", what, waited.count());
}

std::string memory_wait_message(std::string_view what, std::chrono::milliseconds waited) {
  return std::format("Level Zero {}: no device memory after waiting {} ms", what, waited.count());
}

}  // namespace grparse::levelzero
