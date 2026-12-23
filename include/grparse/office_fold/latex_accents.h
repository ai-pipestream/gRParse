// Letters with accents, which the fonts of LaTeX math do not have.
#pragma once

#include <string>
#include <string_view>

namespace grparse::office_fold {

// Whether the character is a mark that is drawn on the one before it.
bool combining_mark(char32_t c);

// The command that draws the mark in math, "\\bar" for a macron; empty when
// there is none.
std::string_view accent_command(char32_t mark);

// The one character for a character and the mark after it; 0 when there is none.
char32_t composed(char32_t base, char32_t mark);

// A Latin letter with an accent as math source, "\\hat{y}" for ŷ; empty for
// every other character and for accents math does not have.
std::string accented_latex(char32_t letter);

}  // namespace grparse::office_fold
