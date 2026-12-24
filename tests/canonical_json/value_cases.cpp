// How numbers and strings are written.

#include "cases.h"
#include "common.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <random>

#include "../../src/render/canonical_json_writer.h"
#include "support/check.h"

namespace canonical_json_test {

using grparse::render::canonical_double;
using grparse::render::canonical_integral_decimal;
using grparse::render::escape_json_ascii;

// -- number formatting ------------------------------------------------------

void verify_double_formatting_matches_reference_repr() {
  const struct {
    double value;
    const char* expected;
  } cases[] = {
      {0.0, "0.0"},
      {-0.0, "-0.0"},
      {1.0, "1.0"},
      {-1.0, "-1.0"},
      {0.1, "0.1"},
      {0.5, "0.5"},
      {2.5, "2.5"},
      {2.675, "2.675"},
      {1.5, "1.5"},
      {0.0001, "0.0001"},
      {1e-4, "0.0001"},
      {1e-5, "1e-05"},
      {1.25e-5, "1.25e-05"},
      {5e-324, "5e-324"},
      {2.2250738585072014e-308, "2.2250738585072014e-308"},
      {1e15, "1000000000000000.0"},
      {999999999999999.9, "999999999999999.9"},
      {1e16, "1e+16"},
      {1.5e16, "1.5e+16"},
      {9007199254740993.0, "9007199254740992.0"},
      {1e100, "1e+100"},
      {1.7976931348623157e308, "1.7976931348623157e+308"},
      {-1234.5, "-1234.5"},
      {123456789012345.67, "123456789012345.67"},
      {100.0, "100.0"},
      {200.5, "200.5"},
      {2.0, "2.0"},
      {3.14159, "3.14159"},
      {1.0 / 3.0, "0.3333333333333333"},
      {2.0 / 3.0, "0.6666666666666666"},
  };
  for (const auto& [value, expected] : cases) {
    require_eq(canonical_double(value), expected,
               "double formatting must match the reference repr");
  }
}

void verify_integral_decimal_is_exact() {
  const struct {
    double value;
    const char* expected;
  } cases[] = {
      {0.0, "0"},
      {-0.0, "0"},
      {3.0, "3"},
      {-42.0, "-42"},
      {9007199254740992.0, "9007199254740992"},
      {1e20, "100000000000000000000"},
      // 1e23 is not exactly representable; the dump prints the exact value
      // of the nearest double, not a rounded power of ten.
      {1e23, "99999999999999991611392"},
      {18446744073709551616.0, "18446744073709551616"},
  };
  for (const auto& [value, expected] : cases) {
    require_eq(canonical_integral_decimal(value), expected,
               "integral decimal must be the exact double value");
  }
}

// -- string escaping --------------------------------------------------------

void verify_ascii_escaping_matches_reference_dump() {
  require_eq(escape_json_ascii("plain"), "plain", "plain text passes through");
  require_eq(escape_json_ascii("a\"b\\c"), "a\\\"b\\\\c", "specials escape");
  require_eq(escape_json_ascii("a/b"), "a/b", "slash never escapes");
  require_eq(escape_json_ascii("\b\t\n\f\r"), "\\b\\t\\n\\f\\r",
             "control shorthands");
  require_eq(escape_json_ascii(std::string(1, '\x01')), "\\u0001",
             "other controls escape as u-sequences");
  require_eq(escape_json_ascii("\x7f"), "\\u007f", "DEL escapes");
  require_eq(escape_json_ascii("\xc3\xa9"), "\\u00e9", "two-byte sequences");
  require_eq(escape_json_ascii("\xe2\x82\xac"), "\\u20ac", "three-byte sequences");
  require_eq(escape_json_ascii("\xf0\x9f\x98\x80"), "\\ud83d\\ude00",
             "astral characters become surrogate pairs");
  require_eq(escape_json_ascii("\xff"), "\\ufffd", "stray bytes degrade");
}

// Property check on the number formatter: every finite double, fed through
// its canonical text, parses back to the identical bit pattern.
void verify_double_formatting_round_trips() {
  std::mt19937_64 rng(0x5eed5eed);
  int checked = 0;
  while (checked < 5000) {
    const std::uint64_t bits = rng();
    double value;
    std::memcpy(&value, &bits, sizeof value);
    if (!std::isfinite(value)) continue;
    const std::string text = grparse::render::canonical_double(value);
    const double parsed = std::strtod(text.c_str(), nullptr);
    require(parsed == value, "canonical text round-trips: " + text);
    ++checked;
  }
}

// The bulk fast path in the escaper must agree with a naive
// character-at-a-time reference on mixed content.
void verify_escape_fast_path_equivalence() {
  const std::string clean_run(4096, 'a');
  const std::vector<std::string> cases = {
      clean_run,
      clean_run + "\"" + clean_run,
      "tab\tquote\"back\\slash" + clean_run + "\xc3\xa9 end",
      std::string("\x01\x02") + clean_run + "\x7f",
      "\xf0\x9f\x8e\xb8" + clean_run,  // astral pair splits into surrogates
  };
  for (const auto& text : cases) {
    std::string reference;
    for (const char c : text) {
      grparse::render::escape_json_ascii_into(reference, std::string_view(&c, 1));
    }
    // Byte-at-a-time destroys multibyte sequences, so the reference for
    // non-ASCII cases is instead the whole-string escape recomputed through
    // the wrapper; the fast path and wrapper must agree exactly.
    const std::string whole = grparse::render::escape_json_ascii(text);
    std::string appended;
    grparse::render::escape_json_ascii_into(appended, text);
    require(appended == whole, "append and wrapper escapes agree");
    if (text.find('\xc3') == std::string::npos &&
        text.find('\xf0') == std::string::npos) {
      require(whole == reference, "fast path matches the naive reference");
    }
  }
}

}  // namespace canonical_json_test
