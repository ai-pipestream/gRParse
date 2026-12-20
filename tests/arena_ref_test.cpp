// Proves grparse::arena_index accepts valid non-negative int indices under
// the expected prefix and rejects every malformed, signed, or out-of-range
// reference without throwing.

#include <limits>
#include <optional>
#include <string>

#include "grparse/arena_ref.h"
#include "support/check.h"

namespace {

using grparse::arena_index;
using grparse_test::require;
using grparse_test::require_equal;

void verify_valid_refs() {
  require_equal(arena_index("#/texts/0", "#/texts/").value_or(-1), 0, "zero");
  require_equal(arena_index("#/texts/42", "#/texts/").value_or(-1), 42, "positive");
  const int max_int = std::numeric_limits<int>::max();
  require_equal(arena_index("#/texts/" + std::to_string(max_int), "#/texts/").value_or(-1),
                max_int, "INT_MAX accepted");
}

void verify_malformed_and_overflow_refs() {
  const long long over_max = static_cast<long long>(std::numeric_limits<int>::max()) + 1;
  const std::string cases[] = {
      "#/groups/1",
      "#/texts/",
      "#/texts/-1",
      "#/texts/-0",
      "#/texts/+1",
      "#/texts/1x",
      "#/texts/ 1",
      "#/texts/" + std::to_string(over_max),
      "#/texts/99999999999999999999",
  };
  for (const std::string& ref : cases) {
    require(!arena_index(ref, "#/texts/").has_value(), "rejected: \"" + ref + "\"");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "arena-ref-test", "checked arena_index parses valid int refs and rejects all others",
      {verify_valid_refs, verify_malformed_and_overflow_refs});
}
