// StarMath, the command text of the office core's formula objects, as LaTeX.
#pragma once

#include <string>
#include <string_view>

namespace grparse::office_fold {

// The command as LaTeX math source, without dollar signs around it. A command
// that breaks off or does not follow the grammar converts as far as its words
// can be read; one that says nothing gives an empty string.
std::string starmath_to_latex(std::string_view command);

// Whether the command has groups to fill in, and settings for them, but nothing
// in them.
bool starmath_is_unfilled(std::string_view command);

}  // namespace grparse::office_fold
