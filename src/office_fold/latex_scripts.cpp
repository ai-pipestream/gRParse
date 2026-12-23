#include "grparse/office_fold/latex_scripts.h"

#include <algorithm>
#include <cctype>
#include <utility>

#include "grparse/office_fold/latex_symbols.h"

namespace grparse::office_fold {

namespace {

// The longest command name the converter writes is shorter than this.
constexpr size_t kLongestCommand = 32;

bool ascii_letter(char c) {
  return std::isalpha(static_cast<unsigned char>(c)) != 0;
}

// Whether the source ends in a command of letters, which a letter after it
// would become a part of.
bool ends_in_command(std::string_view latex) {
  size_t at = latex.size();
  const size_t stop = at > kLongestCommand ? at - kLongestCommand : 0;
  while (at > stop && ascii_letter(latex[at - 1])) at--;
  if (at == latex.size() || at == 0 || latex[at - 1] != '\\') return false;
  // An even run of backslashes is row breaks and escapes, not a command.
  size_t slashes = 0;
  while (slashes < at && latex[at - 1 - slashes] == '\\') slashes++;
  return slashes % 2 == 1;
}

// Whether the source opens a bracket, which stands right after the name of a
// function.
bool starts_with_bracket(std::string_view latex) {
  if (latex.starts_with("\\left")) {
    return latex.size() > 5 && !ascii_letter(latex[5]);
  }
  return latex.starts_with('(') || latex.starts_with('[') ||
         latex.starts_with("\\{");
}

// Letters and digits look the same with a script on all of them as with one
// on the last.
bool plain_run(std::string_view latex) {
  return std::ranges::all_of(latex, [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' ||
           c == ',';
  });
}

// Whether the character is a letter of written words. Greek letters and the
// mathematical alphabets are symbols of a formula.
bool word_letter(char32_t c) {
  if (c < 0x80) return ascii_letter(static_cast<char>(c));
  return (c >= 0xC0 && c < 0x370 && c != U'×' && c != U'÷') ||
         (c >= 0x400 && c < 0x2000) || (c >= 0x3040 && c < 0xE000) ||
         (c >= 0xF900 && c < 0xFB00) || (c >= 0x20000 && c < 0x40000);
}

LatexPiece script_piece(const ScriptCharacter& script, std::string content) {
  LatexPiece piece;
  if (script.kind == '\'') {
    piece.primes = static_cast<int>(content.size());
    piece.text = std::move(content);
    piece.taken = piece.hanging = kSuperscript;
    return piece;
  }
  piece.text = std::string(1, script.kind) + "{" +
               std::string(trim_latex(content)) + "}";
  piece.taken = piece.hanging = script.kind == '^' ? kSuperscript : kSubscript;
  piece.nesting = 1;
  return piece;
}

LatexPiece character_piece(char32_t c) {
  LatexPiece piece;
  append_math_character(c, &piece.text);
  piece.limits = takes_limits(trim_latex(piece.text));
  piece.unit = !piece.text.starts_with("\\frac") && !piece.text.starts_with('{');
  return piece;
}

// The content of a script. A prime inside a script would be raised twice.
std::string script_text(const LatexPiece& piece) {
  if (piece.primes == 0) return closed_text(piece);
  std::string out;
  for (int i = 0; i < piece.primes; i++) out += "\\prime";
  return out;
}

void add_script(std::string_view mark, const LatexPiece& script, LatexPiece* out) {
  out->text += mark;
  out->text += "{" + script_text(script) + "}";
  out->nesting = std::max(out->nesting, script.nesting + 1);
}

// Sets the script centred over or under the text.
void stack(std::string_view command, const LatexPiece& script, LatexPiece* out) {
  out->text = std::string(command) + "{" + script_text(script) + "}{" + out->text + "}";
  out->nesting = std::max(out->nesting, script.nesting) + 1;
  out->taken = 0;
  out->unit = true;
  out->function = false;
}

}  // namespace

LatexPiece math_piece(std::string_view utf8) {
  LatexPiece out;
  for (size_t at = 0; at < utf8.size();) {
    const char32_t c = next_code_point(utf8, &at);
    const auto script = script_character(c);
    if (!script.has_value()) {
      append_piece(character_piece(c), &out);
      continue;
    }
    // Neighbours of one kind are one script.
    std::string content(script->latex);
    for (size_t next = at; next < utf8.size(); at = next) {
      const auto more = script_character(next_code_point(utf8, &next));
      if (!more.has_value() || more->kind != script->kind) break;
      content += more->latex;
    }
    append_piece(script_piece(*script, std::move(content)), &out);
  }
  return out;
}

LatexPiece text_piece(std::string_view utf8) {
  LatexPiece piece;
  piece.nesting = 1;
  piece.text = "\\text{";
  bool space = false;
  for (const char c : utf8) {
    const bool blank = c == ' ' || c == '\t' || c == '\n';
    if (blank && space) continue;
    space = blank;
    if (std::string_view("#$%&_{}").contains(c)) piece.text += '\\';
    if (c == '\\') {
      piece.text += "\\textbackslash{}";
    } else if (c == '^') {
      piece.text += "\\textasciicircum{}";
    } else if (c == '~') {
      piece.text += "\\textasciitilde{}";
    } else {
      piece.text += blank ? ' ' : c;
    }
  }
  piece.text += "}";
  return piece;
}

LatexPiece quoted_piece(std::string_view utf8) {
  int letters = 0;
  bool words = false;
  // Whether a character other than a space came, and then a space.
  bool started = false;
  bool space = false;
  for (size_t at = 0; at < utf8.size() && !words;) {
    const char32_t c = next_code_point(utf8, &at);
    letters = word_letter(c) ? letters + 1 : 0;
    const bool blank = c == U' ' || c == U'\t' || c == U'\n' || c == U'\u00a0';
    words = letters > 1 || (space && !blank);
    started = started || !blank;
    space = started && blank;
  }
  return words ? text_piece(utf8) : math_piece(utf8);
}

std::string closed_text(const LatexPiece& piece) {
  const std::string_view trimmed = trim_latex(piece.text);
  return piece.hanging != 0 ? "{}" + std::string(trimmed) : std::string(trimmed);
}

void join_latex(std::string_view next, std::string* out) {
  if (next.empty()) return;
  if (out->empty() || out->ends_with(' ')) {
    while (next.starts_with(' ')) next.remove_prefix(1);
  } else if ((ascii_letter(next.front()) ||
              static_cast<unsigned char>(next.front()) >= 0x80) &&
             ends_in_command(*out)) {
    *out += ' ';
  }
  *out += next;
}

void append_piece(LatexPiece next, LatexPiece* out) {
  if (next.text.empty()) return;
  if (trim_latex(out->text).empty()) {
    *out = std::move(next);
    return;
  }
  if (trim_latex(next.text).empty()) {
    // Math ignores a space, so scripts reach what stands before it.
    join_latex(next.text, &out->text);
    return;
  }
  if (out->primes > 0 && next.primes > 0) {
    // Primes with a space between them would be two scripts.
    out->text = trim_latex(out->text);
    out->text += next.text;
    out->primes += next.primes;
    return;
  }
  unsigned taken = next.taken;
  if (next.hanging != 0) {
    // The scripts follow their base without a space, or a base of their own
    // where it cannot take them.
    out->text.resize(out->text.find_last_not_of(' ') + 1);
    if (out->text.ends_with('\\')) out->text += ' ';
    if ((out->taken & next.hanging) != 0) {
      out->text += "{}";
    } else {
      taken |= out->taken;
    }
    out->text += next.text;
  } else {
    std::string_view text = next.text;
    if (out->function) {
      while (text.starts_with(' ')) text.remove_prefix(1);
      if (!starts_with_bracket(text) && !out->text.ends_with(' ')) out->text += ' ';
    }
    join_latex(text, &out->text);
  }
  out->taken = taken;
  out->nesting = std::max(out->nesting, next.nesting);
  out->primes = 0;
  out->unit = false;
  out->bracketed = false;
  out->function = next.function;
  out->limits = false;
}

void append_operator(LatexPiece sign, LatexPiece* out) {
  // An operator is no script of the operand before it.
  if (sign.hanging != 0) sign.text.insert(0, "{}");
  join_latex(sign.text, &out->text);
  out->nesting = std::max(out->nesting, sign.nesting);
  out->taken = kBothScripts;
  out->primes = 0;
  out->unit = false;
  out->bracketed = false;
  out->function = false;
  out->limits = false;
}

LatexPiece wrapped(std::string_view open, const LatexPiece& inside,
                   std::string_view close) {
  LatexPiece piece;
  piece.text = open;
  join_latex(closed_text(inside), &piece.text);
  join_latex(close, &piece.text);
  piece.nesting = inside.nesting + 1;
  return piece;
}

LatexPiece with_scripts(LatexPiece base, LatexScripts scripts) {
  LatexPiece out = std::move(base);
  out.text = trim_latex(out.text);
  if (out.limits || out.text.empty()) {
    if (!scripts.sub.has_value()) scripts.sub.swap(scripts.under);
    if (!scripts.super.has_value()) scripts.super.swap(scripts.over);
  }
  const bool left = scripts.left_sub.has_value() || scripts.left_super.has_value();
  if (out.hanging != 0 &&
      (left || scripts.under.has_value() || scripts.over.has_value())) {
    out.text.insert(0, "{}");
    out.hanging = 0;
    out.primes = 0;
    out.unit = false;
  }
  if (scripts.under.has_value()) stack("\\underset", *scripts.under, &out);
  if (scripts.over.has_value()) stack("\\overset", *scripts.over, &out);
  const unsigned wanted = (scripts.sub.has_value() ? kSubscript : 0) |
                          (scripts.super.has_value() ? kSuperscript : 0);
  std::string shared;
  if (out.primes > 0 && scripts.super.has_value()) {
    // Primes and a superscript share the one script a base can have.
    shared = script_text(out);
    out.text.clear();
    out.taken = 0;
    out.hanging |= wanted;
  } else if (out.hanging != 0) {
    if ((out.taken & wanted) == 0) {
      out.hanging |= wanted;
    } else {
      out.text += "{}";
      out.taken = 0;
    }
  } else if (out.text.empty()) {
    if (wanted != 0) out.text = "{}";
  } else if ((out.taken & wanted) != 0 || (!out.unit && !plain_run(out.text))) {
    out.text = "{" + out.text + "}";
    out.nesting++;
    out.taken = 0;
  }
  if (scripts.sub.has_value()) add_script("_", *scripts.sub, &out);
  if (scripts.super.has_value()) {
    if (!shared.empty()) {
      join_latex(script_text(*scripts.super), &shared);
      scripts.super->text = std::move(shared);
      scripts.super->hanging = 0;
      scripts.super->primes = 0;
    }
    add_script("^", *scripts.super, &out);
  }
  out.taken |= wanted;
  out.unit = true;
  out.primes = 0;
  out.bracketed = false;
  out.limits = false;
  if (left) {
    LatexPiece front;
    front.text = "{}";
    if (out.text.empty()) {
      out.taken = (scripts.left_sub.has_value() ? kSubscript : 0) |
                  (scripts.left_super.has_value() ? kSuperscript : 0);
    }
    if (scripts.left_sub.has_value()) add_script("_", *scripts.left_sub, &front);
    if (scripts.left_super.has_value()) add_script("^", *scripts.left_super, &front);
    join_latex(out.text, &front.text);
    out.text = std::move(front.text);
    out.nesting = std::max(out.nesting, front.nesting);
    out.unit = false;
  }
  return out;
}

void append_row_start(const LatexPiece& cell, std::string* rows) {
  const std::string text = closed_text(cell);
  if (text.starts_with('[') || text.starts_with('*')) *rows += "{}";
  *rows += text;
}

}  // namespace grparse::office_fold
