// How pieces of LaTeX math source join: which scripts a piece can take, what
// needs braces, and what may start a row.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace grparse::office_fold {

// Kinds of scripts, as bits.
inline constexpr unsigned kSubscript = 1;
inline constexpr unsigned kSuperscript = 2;
inline constexpr unsigned kBothScripts = kSubscript | kSuperscript;

// The tail of a piece that ends in an operator, which is no base for scripts.
inline constexpr size_t kNoTail = std::string::npos;

// A piece of LaTeX math source with what decides how it joins the next one.
struct LatexPiece {
  std::string text;
  // Where the last item starts, which scripts after the piece belong to. Zero
  // for a piece that is one item.
  size_t tail = 0;
  // Whether scripts can follow a last item that starts further on without
  // braces around it.
  bool tail_unit = true;
  // Scripts that cannot stand right after the text: it already ends in one of
  // that kind, or it ends in an operator that is no base for one.
  unsigned taken = 0;
  // Scripts the text starts with. They belong to what stands before it.
  unsigned hanging = 0;
  // How many primes the text ends in.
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
  // Whether the text ends in words.
  bool words = false;
  // Whether a blank is drawn before the text and after it. It is written only
  // between two operands, where math has no space of its own. A blank alone is
  // a piece without text.
  bool blank_before = false;
  bool blank_after = false;
  // Whether the text ends in a sign that math sets with space around it.
  bool spaced = false;
  // Whether the text starts with an operator that found no operand before it.
  bool sign_first = false;
  // Whether that is a plus or a minus, which can be the sign of a number, and
  // whether a blank came before it.
  bool number_sign = false;
  bool blank_before_sign = false;
  // Where such a sign stands after a word and a blank, until what follows shows
  // whether it is one between two operands.
  size_t open_sign = std::string::npos;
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

// The piece as one item: scripts that follow belong to all of it.
LatexPiece as_item(LatexPiece piece);

// Cuts the last item off the row, for scripts that belong to it alone. Empty
// where the row ends in an operator.
LatexPiece take_last(LatexPiece* row);

// Whether the text is nothing but characters that are scripts or primes.
bool only_script_characters(std::string_view utf8);

// The base with its scripts, in braces first where a script would otherwise
// bind to a part of it or be the second one of its kind.
LatexPiece with_scripts(LatexPiece base, LatexScripts scripts);

// Adds the piece to the rows of an environment as the start of a row, where
// an opening bracket or a star would be read as an argument of the row break.
void append_row_start(const LatexPiece& cell, std::string* rows);

}  // namespace grparse::office_fold
