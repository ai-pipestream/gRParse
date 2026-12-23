// The LaTeX math spelling of characters.
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace grparse::office_fold {

// The bytes as valid UTF-8 without control characters: a byte that belongs to
// no character is dropped, a carriage return becomes a line feed. A letter and
// the accent after it are one character where Unicode has it.
std::string clean_utf8(std::string_view bytes);

// Decodes the code point at *at of valid UTF-8 and moves past it.
char32_t next_code_point(std::string_view utf8, size_t* at);

// Appends one character as LaTeX math source: a symbol as its command with a
// space on each side, a mathematical letter as its plain or styled letter, a
// character LaTeX reserves escaped, and any other character as it is.
void append_math_character(char32_t c, std::string* out);

// Whether the character is one that LaTeX has in math only: an operator, an
// arrow, a letter of a mathematical alphabet, or a raised or lowered letter,
// digit or sign. Greek letters are not among them, as they are also those of
// words, and neither are the raised characters of the first 256 codes, which
// text has.
bool needs_math(char32_t c);

// Whether the character has a spelling of its own in math.
bool has_command(char32_t c);

// Whether math sets the character with space around it: an operator, a
// relation or an arrow.
bool spaced_sign(char32_t c);

// Whether the character is a space of any width, or a line break.
bool is_space(char32_t c);

// Whether the character is a mark that draws nothing, such as a word joiner.
bool draws_nothing(char32_t c);

// A character that is a script of what stands before it: a raised or lowered
// letter, digit or sign, the degree sign, or primes.
struct ScriptCharacter {
  char kind;               // '^', '_', or '\'' for primes.
  std::string_view latex;  // What the script holds; the primes themselves.
};
std::optional<ScriptCharacter> script_character(char32_t c);

// Whether the command is an operator LaTeX sets scripts of over and under, as
// limits.
bool takes_limits(std::string_view command);

// The command of a function name LaTeX sets upright ("sin" gives "\\sin");
// empty for any other name.
std::string function_command(std::string_view name);

// Without the spaces at either end. A space after a backslash is a command of
// its own and stays.
std::string_view trim_latex(std::string_view latex);

}  // namespace grparse::office_fold
