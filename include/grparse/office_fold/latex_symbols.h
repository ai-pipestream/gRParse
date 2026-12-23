// The LaTeX math spelling of characters.
#pragma once

#include <string>
#include <string_view>

namespace grparse::office_fold {

// Appends one character as LaTeX math source: a symbol as its command with a
// space on each side, a mathematical letter as its plain or styled letter, a
// character LaTeX reserves escaped, and any other character as it is.
void append_math_character(char32_t c, std::string* out);

// append_math_character over UTF-8 text. A malformed byte is dropped.
std::string math_text(std::string_view utf8);

// Decodes the code point at *at and moves past it; U+FFFD for a malformed
// byte.
char32_t next_code_point(std::string_view utf8, size_t* at);

// The command of a function name LaTeX sets upright ("sin" gives "\\sin");
// empty for any other name.
std::string function_command(std::string_view name);

// One space for each run of spaces, none at either end. A space after a
// backslash is a command of its own and stays.
std::string tidy_latex(std::string_view latex);

}  // namespace grparse::office_fold
