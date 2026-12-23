// How pieces of LaTeX math source join: which scripts a piece can take, what
// needs braces, and what may start a row.
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace grparse::office_fold {

// Kinds of scripts, as bits.
inline constexpr unsigned kSubscript = 1;
inline constexpr unsigned kSuperscript = 2;
inline constexpr unsigned kBothScripts = kSubscript | kSuperscript;

// A piece of LaTeX math source with what decides how it joins the next one.
struct LatexPiece {
  std::string text;
  // Scripts that cannot stand right after the text: it already ends in one of
  // that kind, or it ends in an operator that is no base for one.
  unsigned taken = 0;
  // Scripts the text starts with. They belong to what stands before it.
  unsigned hanging = 0;
  // Set when the text is nothing but this many primes.
  int primes = 0;
  // How many groups the text nests.
  int nesting = 0;
  // Whether scripts can follow without braces around the text.
  bool unit = true;
  // Whether one pair of brackets encloses the text.
  bool bracketed = false;
  // Whether the text ends in the name of a function, before its operand.
  bool function = false;
  // Whether the text is an operator that takes limits as its scripts.
  bool limits = false;
};

// The scripts of one base, each ready to stand between braces. Under and over
// are centred on the base, left ones stand in front of it.
struct LatexScripts {
  std::optional<LatexPiece> sub;
  std::optional<LatexPiece> super;
  std::optional<LatexPiece> under;
  std::optional<LatexPiece> over;
  std::optional<LatexPiece> left_sub;
  std::optional<LatexPiece> left_super;
};

// The characters as math source, in the spelling of append_math_character.
LatexPiece math_piece(std::string_view utf8);

// The characters as upright text, spaces kept.
LatexPiece text_piece(std::string_view utf8);

// A quoted string. Words, and anything with a space inside, are upright text;
// a letter, a number or a sign on its own means itself.
LatexPiece quoted_piece(std::string_view utf8);

// The piece as the content of a group, or as a formula of its own.
std::string closed_text(const LatexPiece& piece);

// Adds source to the end of source, with a space where a command would
// otherwise run into the letter after it.
void join_latex(std::string_view next, std::string* out);

// Puts the next piece after the text so far, or an operator between pieces.
void append_piece(LatexPiece next, LatexPiece* out);
void append_operator(LatexPiece sign, LatexPiece* out);

// open, the closed text of the piece, and close.
LatexPiece wrapped(std::string_view open, const LatexPiece& inside,
                   std::string_view close);

// The base with its scripts, in braces first where a script would otherwise
// bind to a part of it or be the second one of its kind.
LatexPiece with_scripts(LatexPiece base, LatexScripts scripts);

// Adds the piece to the rows of an environment as the start of a row, where
// an opening bracket or a star would be read as an argument of the row break.
void append_row_start(const LatexPiece& cell, std::string* rows);

}  // namespace grparse::office_fold
