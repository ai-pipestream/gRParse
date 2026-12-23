#include "grparse/office_fold/starmath_words.h"

#include <algorithm>
#include <cctype>
#include <map>

#include "grparse/office_fold/latex_accents.h"
#include "grparse/office_fold/latex_symbols.h"

namespace grparse::office_fold {

bool letters_only(std::string_view latex) {
  return !latex.empty() && std::ranges::all_of(latex, [](char c) {
    return std::isalpha(static_cast<unsigned char>(c)) != 0;
  });
}

LatexPiece symbol_piece(std::string_view latex) {
  LatexPiece piece;
  const bool command = latex.size() > 1 && latex.front() == '\\' &&
                       letters_only(latex.substr(1, 1));
  piece.text = command ? " " + std::string(latex) + " " : std::string(latex);
  piece.limits = takes_limits(latex);
  return piece;
}

LatexPiece number_piece(std::string_view digits) {
  LatexPiece piece = as_item(math_piece(digits));
  piece.unit = true;
  return piece;
}

LatexPiece function_piece(const std::string& name) {
  LatexPiece piece;
  piece.text = function_command(name);
  if (piece.text.empty()) {
    piece = wrapped("\\operatorname{", math_piece(name), "}");
  }
  piece.limits = takes_limits(piece.text);
  piece.function = true;
  return piece;
}

LatexPiece named_symbol(std::string_view name_and_marks) {
  size_t end = 0;
  for (size_t at = 0; at < name_and_marks.size(); end = at) {
    if (combining_mark(next_code_point(name_and_marks, &at))) break;
  }
  const std::string_view name = name_and_marks.substr(0, end);
  static const std::map<std::string_view, std::string_view> kSymbols = {
      {"alpha", "α"}, {"beta", "β"}, {"gamma", "γ"}, {"delta", "δ"},
      {"epsilon", "ϵ"}, {"zeta", "ζ"}, {"eta", "η"}, {"theta", "θ"},
      {"iota", "ι"}, {"kappa", "κ"}, {"lambda", "λ"}, {"mu", "μ"},
      {"nu", "ν"}, {"xi", "ξ"}, {"omicron", "ο"}, {"pi", "π"},
      {"rho", "ρ"}, {"sigma", "σ"}, {"tau", "τ"}, {"upsilon", "υ"},
      {"phi", "ϕ"}, {"chi", "χ"}, {"psi", "ψ"}, {"omega", "ω"},
      {"varepsilon", "ε"}, {"vartheta", "ϑ"}, {"varpi", "ϖ"},
      {"varrho", "ϱ"}, {"varsigma", "ς"}, {"varphi", "φ"},
      {"ALPHA", "Α"}, {"BETA", "Β"}, {"GAMMA", "Γ"}, {"DELTA", "Δ"},
      {"EPSILON", "Ε"}, {"ZETA", "Ζ"}, {"ETA", "Η"}, {"THETA", "Θ"},
      {"IOTA", "Ι"}, {"KAPPA", "Κ"}, {"LAMBDA", "Λ"}, {"MU", "Μ"},
      {"NU", "Ν"}, {"XI", "Ξ"}, {"OMICRON", "Ο"}, {"PI", "Π"},
      {"RHO", "Ρ"}, {"SIGMA", "Σ"}, {"TAU", "Τ"}, {"UPSILON", "Υ"},
      {"PHI", "Φ"}, {"CHI", "Χ"}, {"PSI", "Ψ"}, {"OMEGA", "Ω"},
      {"and", "∧"}, {"or", "∨"}, {"infinite", "∞"}, {"noelement", "∉"},
      {"element", "∈"}, {"strictlylessthan", "≪"},
      {"strictlygreaterthan", "≫"}, {"notequal", "≠"}, {"identical", "≡"},
      {"tendto", "→"}, {"angle", "∠"}, {"perthousand", "‰"}};
  auto found = kSymbols.find(name);
  // An italic symbol has an "i" in front of its name.
  if (found == kSymbols.end() && name.starts_with('i')) {
    found = kSymbols.find(name.substr(1));
  }
  if (found == kSymbols.end()) return text_piece(name_and_marks);
  return math_piece(std::string(found->second) + std::string(name_and_marks.substr(end)));
}

LatexPiece keyword_piece(const StarMathToken& word) {
  // What these stand for in the table is no symbol of its own.
  const bool symbol = word.group != StarMathGroup::kPower &&
                      word.group != StarMathGroup::kLimit &&
                      word.group != StarMathGroup::kAttribute;
  if (symbol && !word.latex.empty()) {
    LatexPiece piece = symbol_piece(word.latex);
    piece.spaced = word.latex.ends_with("arrow");
    return piece;
  }
  if (word.key == "<?>" || word.key == "none") return {};
  return letters_only(word.text) ? text_piece(word.text)
                                 : as_item(math_piece(word.text));
}

}  // namespace grparse::office_fold
