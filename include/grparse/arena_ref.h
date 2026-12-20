#pragma once

#include <charconv>
#include <optional>
#include <string_view>

namespace grparse {

/**
 * Parses the non-negative arena index named by {@code ref} under {@code prefix}
 * (for example, {@code "#/texts/42"} with prefix {@code "#/texts/"}).
 *
 * Returns {@code std::nullopt} when {@code ref} does not start with
 * {@code prefix}, has no digits, carries a sign or leading/trailing characters,
 * or overflows {@code int}.
 */
inline std::optional<int> arena_index(std::string_view ref, std::string_view prefix) {
  if (!ref.starts_with(prefix)) return std::nullopt;
  const std::string_view digits = ref.substr(prefix.size());
  if (digits.empty() || digits[0] == '-') return std::nullopt;
  int index = 0;
  const char* last = digits.data() + digits.size();
  const auto [end, error] = std::from_chars(digits.data(), last, index);
  if (error != std::errc() || end != last || index < 0) return std::nullopt;
  return index;
}

}  // namespace grparse
