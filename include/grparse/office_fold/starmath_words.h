// What the single words and signs of a StarMath command are in LaTeX.
#pragma once

#include <string>
#include <string_view>

#include "grparse/office_fold/latex_scripts.h"
#include "grparse/office_fold/starmath_tokens.h"

namespace grparse::office_fold {

// Whether the source is letters and nothing else.
bool letters_only(std::string_view latex);

// The LaTeX of a keyword: a command stands between spaces.
LatexPiece symbol_piece(std::string_view latex);

// The core reads a raised digit after a number as one of its digits, so later
// scripts belong to the whole number. After a name it is a sign of its own.
LatexPiece number_piece(std::string_view digits);

// The upright name of a function, which its operand follows.
LatexPiece function_piece(const std::string& name);

// The symbol of %name: a Greek letter, or one of the core's own catalogue. An
// unknown name is text.
LatexPiece named_symbol(std::string_view name);

// A keyword by itself, whatever it does elsewhere.
LatexPiece keyword_piece(const StarMathToken& word);

}  // namespace grparse::office_fold
