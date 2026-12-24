#include "grparse/office_fold/latex_scripts.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <ranges>
#include <utility>
#include <vector>

#include "grparse/office_fold/latex_accents.h"
#include "grparse/office_fold/latex_symbols.h"

namespace grparse::office_fold {

namespace {

// How deep braces may go around a base for one more script of a kind it
// already has. Past that the script gets an empty base, which takes no time.
constexpr int kMaxBaseNesting = 64;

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

// Whether the character is a letter of written words. Greek letters, scripts
// and the mathematical alphabets are symbols of a formula.
bool word_letter(char32_t c) {
  if (c < 0x80) return ascii_letter(static_cast<char>(c));
  if (script_character(c).has_value() || combining_mark(c) || is_space(c) || draws_nothing(c)) {
    return false;
  }
  return (c >= 0xC0 && c < 0x370 && c != U'×' && c != U'÷') ||
         (c >= 0x400 && c < 0x2000) || (c >= 0x3040 && c < 0xE000) ||
         (c >= 0xF900 && c < 0xFB00) || (c >= 0x20000 && c < 0x40000);
}

bool greek_letter(char32_t c) {
  return (c >= 0x386 && c < 0x400 && c != 0x387) || (c >= 0x1F00 && c < 0x2000);
}

// Whether a Greek letter has an accent, which it has in words only.
bool greek_accent(char32_t c) {
  return c < 0x391 || (c >= 0x3AA && c < 0x3B1) || (c >= 0x3CA && c < 0x3CF) ||
         c >= 0x1F00;
}

// Whether the character is a form of a Greek letter that formulas have and
// words do not.
bool greek_symbol(char32_t c) {
  return c == U'ϑ' || c == U'ϕ' || c == U'ϖ' || c == U'ϰ' || c == U'ϱ' || c == U'ϵ';
}

// Characters that belong together, all of them in text or all in math.
struct Run {
  size_t end = 0;
  bool text = false;
};

// The Greek letters from here, which are a word and no symbols when one has an
// accent, when the last of several is the sigma that ends a word, or when there
// are three of them that are not all capitals.
Run greek_run(std::string_view utf8, size_t at) {
  Run run{.end = at};
  int count = 0;
  bool small = false;
  bool symbol = false;
  char32_t last = 0;
  for (size_t next = at; next < utf8.size(); run.end = next) {
    const char32_t c = next_code_point(utf8, &next);
    if (!greek_letter(c)) break;
    count++;
    small = small || c >= 0x3B1;
    symbol = symbol || greek_symbol(c);
    run.text = run.text || greek_accent(c);
    last = c;
  }
  run.text = run.text || (!symbol && ((count > 2 && small) || (count > 1 && last == U'ς')));
  return run;
}

// The raised and lowered characters from here. Text has a few of them, which
// go with the others they touch. An apostrophe is one of words.
Run script_run(std::string_view utf8, size_t at) {
  Run run{.end = at, .text = true};
  for (size_t next = at; next < utf8.size(); run.end = next) {
    const char32_t c = next_code_point(utf8, &next);
    if (c == U'\'' || c == U'’' || !script_character(c).has_value()) break;
    run.text = run.text && !needs_math(c);
  }
  return run;
}

// The end of the marks from here that math draws on what stands before them.
size_t end_of_accents(std::string_view utf8, size_t at) {
  for (size_t next = at; next < utf8.size(); at = next) {
    if (accent_command(next_code_point(utf8, &next)).empty()) break;
  }
  return at;
}

// Whether the character is a letter that math fonts do not have.
bool foreign_letter(char32_t c) {
  return c >= 0x80 && word_letter(c) && !needs_math(c) && c != U'ħ';
}

// Whether the character is a sign of written text that math fonts do not have,
// or have another letter for: quotes, an accent by itself, a currency.
bool text_sign(char32_t c) {
  return std::u32string_view(U"“”„‟‘‚‛«»‹›´¨¯¦¤¡¿").contains(c) ||
         (c >= 0x20A0 && c < 0x20D0 && c != U'€');
}

// What cannot be parted from here on: one of the runs, or one character.
Run next_run(std::string_view utf8, size_t at) {
  size_t next = at;
  next_code_point(utf8, &next);
  if (const size_t end = end_of_accents(utf8, next); end > next) return {.end = end};
  if (const Run greek = greek_run(utf8, at); greek.end > at) return greek;
  if (const Run scripts = script_run(utf8, at); scripts.end > at) return scripts;
  Run run{.end = at};
  run.text = !needs_math(next_code_point(utf8, &run.end));
  return run;
}

// Adds characters to upright text, a reserved one as its escape.
void append_text(std::string_view characters, std::string* text) {
  if (characters == "\\") {
    *text += "\\textbackslash{}";
  } else if (characters == "^") {
    *text += "\\textasciicircum{}";
  } else if (characters == "~") {
    *text += "\\textasciitilde{}";
  } else {
    if (std::string_view("#$%&_{}").contains(characters)) *text += '\\';
    *text += characters;
  }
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
  if (is_space(c) && c != 0x2003 && c != 0x2009) {
    piece.blank_before = piece.blank_after = true;
    return piece;
  }
  piece.spaced = spaced_sign(c);
  append_math_character(c, &piece.text);
  piece.limits = takes_limits(trim_latex(piece.text));
  piece.unit = !piece.text.starts_with("\\frac") && !piece.text.starts_with('{');
  return piece;
}

// Drops the spaces at the end, save one after a backslash, which is a command
// of its own.
void trim_end(std::string* text) {
  text->resize(text->find_last_not_of(' ') + 1);
  if (text->ends_with('\\')) *text += ' ';
}

bool only_primes(const LatexPiece& piece) {
  return piece.primes > 0 && piece.text.size() == static_cast<size_t>(piece.primes);
}

std::string raised_primes(int count) {
  std::string out;
  for (int i = 0; i < count; i++) out += "\\prime";
  return out;
}

// The content of a script. A prime inside a script would be raised twice.
std::string script_text(const LatexPiece& piece) {
  return only_primes(piece) ? raised_primes(piece.primes) : closed_text(piece);
}

// Whether the source is one accent and its scripts. TeX drops braces around
// that, and the scripts after them would be second ones.
bool lone_accent(std::string_view latex) {
  static constexpr std::array<std::string_view, 13> kAccents = {
      "\\hat{",   "\\widehat{", "\\tilde{", "\\widetilde{", "\\bar{",
      "\\vec{",   "\\dot{",     "\\ddot{",  "\\acute{",     "\\grave{",
      "\\breve{", "\\check{",   "\\mathring{"};
  if (std::ranges::none_of(kAccents, [latex](std::string_view accent) {
        return latex.starts_with(accent);
      })) {
    return false;
  }
  int depth = 0;
  for (size_t at = latex.find('{'); at < latex.size(); at++) {
    const char c = latex[at];
    if (c == '\\') {
      if (depth == 0) return false;
      at++;
    } else if (c == '{') {
      depth++;
    } else if (c == '}') {
      depth--;
    } else if (depth == 0 && c != '^' && c != '_' && c != '\'') {
      return false;
    }
  }
  return true;
}

// Readies the end of the row for scripts of these kinds: braces around the
// last item where they would reach only a part of it or be second ones, and
// an empty base where nothing stands before them.
void open_for_scripts(unsigned scripts, LatexPiece* out) {
  const bool taken = (out->taken & scripts) != 0;
  const bool bare = out->hanging != 0 && out->tail == 0;
  if (bare && !taken) return;
  if (bare || out->tail == kNoTail || (taken && out->nesting >= kMaxBaseNesting)) {
    if (bare || out->tail == kNoTail) out->tail = out->text.size();
    out->text += "{}";
    out->taken = 0;
    return;
  }
  const bool unit = out->tail == 0 ? out->unit : out->tail_unit;
  if (!taken && (unit || plain_run(std::string_view(out->text).substr(out->tail)))) {
    return;
  }
  const size_t begin = std::min(out->text.find_first_not_of(' ', out->tail), out->text.size());
  if (taken && lone_accent(std::string_view(out->text).substr(begin))) out->text += "{}";
  out->text.insert(begin, "{");
  out->text += '}';
  out->nesting++;
  out->taken = 0;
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
  out->tail = 0;
  out->taken = 0;
  out->primes = 0;
  out->unit = true;
}

// The letters from here, up to one with a mark that math draws on it.
struct Letters {
  size_t end = 0;
  int count = 0;
  // Whether one of them is none of the math fonts.
  bool foreign = false;
};

Letters letters_from(std::string_view utf8, size_t at) {
  Letters letters{.end = at};
  for (size_t next = at; next < utf8.size(); letters.end = next) {
    const char32_t c = next_code_point(utf8, &next);
    if (!word_letter(c) || end_of_accents(utf8, next) > next) break;
    letters.count++;
    letters.foreign = letters.foreign || foreign_letter(c);
  }
  return letters;
}

LatexPiece upright(std::string_view letters) {
  LatexPiece piece;
  piece.text = "\\text{" + std::string(letters) + "}";
  piece.words = true;
  piece.nesting = 1;
  piece.unit = true;
  return piece;
}

// One character that is no part of a word.
LatexPiece letter_piece(char32_t c) {
  LatexPiece piece = character_piece(c);
  if ((!foreign_letter(c) && !text_sign(c)) || has_command(c)) return piece;
  std::string latex = accented_latex(c);
  if (latex.empty()) return upright(piece.text);
  piece.text = std::move(latex);
  piece.nesting = 1;
  return piece;
}

// Three letters are a word, which text has all letters for, and so are fewer
// that math has no way to write. Others are the names of variables.
void append_letters(std::string_view utf8, int count, LatexPiece* out) {
  bool variables = false;
  for (size_t at = 0; count < 3 && at < utf8.size();) {
    const char32_t c = next_code_point(utf8, &at);
    variables = variables || !foreign_letter(c) || has_command(c) || !accented_latex(c).empty();
  }
  if (!variables) return append_piece(upright(utf8), out);
  for (size_t at = 0; at < utf8.size();) {
    append_piece(letter_piece(next_code_point(utf8, &at)), out);
  }
}

// The character with the marks that follow it.
LatexPiece accented(LatexPiece base, std::string_view marks) {
  std::vector<std::string_view> commands;
  for (size_t at = 0; at < marks.size();) {
    commands.push_back(accent_command(next_code_point(marks, &at)));
  }
  // More marks than anybody reads would go deeper than a reader of LaTeX does.
  commands.resize(std::min<size_t>(commands.size(), kMaxBaseNesting));
  std::string text;
  for (const std::string_view command : commands | std::views::reverse) {
    text += command;
    text += '{';
  }
  text += trim_latex(base.text);
  text.append(commands.size(), '}');
  base.text = std::move(text);
  base.nesting += static_cast<int>(commands.size());
  base.unit = true;
  base.words = false;
  base.spaced = false;
  return base;
}

}  // namespace

LatexPiece math_piece(std::string_view utf8) {
  LatexPiece out;
  // Up to here every letter is one of the math fonts.
  size_t plain_end = 0;
  for (size_t at = 0; at < utf8.size();) {
    const size_t begin = at;
    if (at >= plain_end) {
      const Letters letters = letters_from(utf8, at);
      plain_end = at = letters.end;
      if (letters.foreign) {
        append_letters(utf8.substr(begin, at - begin), letters.count, &out);
        continue;
      }
      at = begin;
    }
    const char32_t c = next_code_point(utf8, &at);
    if (!accent_command(c).empty()) {
      // It has nothing to stand on.
      append_piece(accented({}, utf8.substr(begin, at - begin)), &out);
      continue;
    }
    if (const size_t end = end_of_accents(utf8, at); end > at) {
      append_piece(accented(letter_piece(c), utf8.substr(at, end - at)), &out);
      at = end;
      continue;
    }
    const auto script = script_character(c);
    if (!script.has_value()) {
      append_piece(letter_piece(c), &out);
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
  LatexPiece out;
  std::string text;
  bool words = false;
  const auto end_text = [&] {
    if (text.empty()) return;
    words = words || (text != " " && text != "\u00A0");
    LatexPiece piece;
    piece.text = "\\text{" + std::exchange(text, std::string()) + "}";
    piece.nesting = 1;
    piece.words = true;
    append_piece(std::move(piece), &out);
  };
  for (size_t at = 0; at < utf8.size();) {
    const size_t begin = at;
    Run run = next_run(utf8, begin);
    if (!run.text) {
      // What text cannot hold stands between two texts.
      while (!run.text && at < utf8.size()) {
        at = run.end;
        if (at < utf8.size()) run = next_run(utf8, at);
      }
      end_text();
      append_piece(math_piece(utf8.substr(begin, at - begin)), &out);
      continue;
    }
    const char32_t c = next_code_point(utf8, &at);
    at = run.end;
    // Text has one width for all spaces but the one that keeps a line together.
    if (is_space(c) && c != 0xA0) {
      if (!text.ends_with(' ')) text += ' ';
    } else if (!draws_nothing(c)) {
      append_text(utf8.substr(begin, at - begin), &text);
    }
  }
  end_text();
  out = as_item(std::move(out));
  // Also when a symbol ends them, as in "from 0 to ∞".
  out.words = words;
  return out;
}

LatexPiece quoted_piece(std::string_view utf8) {
  int letters = 0;
  bool words = false;
  // Whether a character other than a space came, and then a space.
  bool started = false;
  bool space = false;
  for (size_t at = 0; at < utf8.size() && !words;) {
    const Run greek = greek_run(utf8, at);
    const char32_t c = next_code_point(utf8, &at);
    at = std::max(at, greek.end);
    if (draws_nothing(c)) continue;
    letters = word_letter(c) ? letters + 1 : 0;
    const bool blank = is_space(c);
    words = letters > 1 || greek.text || (space && !blank);
    started = started || !blank;
    space = started && blank;
  }
  return words ? text_piece(utf8) : as_item(math_piece(utf8));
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

bool number_sign(std::string_view latex) {
  static constexpr std::array<std::string_view, 4> kSigns = {"-", "+", "\\pm", "\\mp"};
  return std::ranges::contains(kSigns, trim_latex(latex));
}

// Whether a blank is written between the two, where math has no space.
bool blank_between(const LatexPiece& left, const LatexPiece& right) {
  const bool blank = left.blank_after || right.blank_before;
  if (right.sign_first) {
    // "if -1", but not "gain - loss".
    return right.number_sign && !right.spaced && (blank || right.blank_before_sign) && left.words;
  }
  return blank && !left.spaced && !(right.spaced && right.tail == 0);
}

// Writes the blank before a sign that turned out to be a number's, as nothing
// came between the two.
void close_sign(const LatexPiece& next, LatexPiece* out) {
  const size_t at = std::exchange(out->open_sign, std::string::npos);
  if (at == std::string::npos || out->blank_after || next.blank_before) return;
  // The sign may have a space before it already.
  const std::string_view blank = out->text[at] == ' ' ? "\\" : "\\ ";
  out->text.insert(at, blank);
  if (out->tail != 0 && out->tail != kNoTail) out->tail += blank.size();
}

void append_piece(LatexPiece next, LatexPiece* out) {
  // Math ignores a space, so a piece that is nothing else is no piece. A blank
  // waits for what comes after it: scripts reach what stands before it.
  if (trim_latex(next.text).empty()) {
    out->blank_after = out->blank_after || next.blank_before;
    if (out->text.empty()) out->blank_before = out->blank_after;
    return;
  }
  if (out->text.empty()) {
    next.blank_before = next.blank_before || out->blank_before;
    *out = std::move(next);
    return;
  }
  close_sign(next, out);
  out->nesting = std::max(out->nesting, next.nesting);
  size_t begin = out->text.size();
  if (next.hanging != 0) {
    // The scripts follow their base without a space.
    trim_end(&out->text);
    if (out->primes > 0 && only_primes(next)) {
      // More primes are the same script.
      out->text += next.text;
      out->blank_after = next.blank_after;
      out->primes += next.primes;
      return;
    }
    open_for_scripts(next.hanging, out);
    if (out->hanging != 0 && out->tail == 0) out->hanging |= next.hanging;
    out->text += next.text;
    if (next.tail == 0) {
      // Nothing but scripts: the last item is the same one with them.
      out->taken |= next.taken;
      out->primes = next.primes;
      out->bracketed = false;
      out->limits = false;
      out->blank_after = next.blank_after;
      (out->tail == 0 ? out->unit : out->tail_unit) = true;
      return;
    }
  } else {
    std::string_view text = next.text;
    if (out->function) {
      while (text.starts_with(' ')) text.remove_prefix(1);
      if (!starts_with_bracket(text) && !out->text.ends_with(' ')) out->text += ' ';
    } else if (blank_between(*out, next)) {
      trim_end(&out->text);
      out->text += "\\ ";
      begin = out->text.size();
    } else if ((out->blank_after || next.blank_before) && next.spaced && next.tail == 0 &&
               number_sign(text) && out->words) {
      out->open_sign = begin;
    }
    join_latex(text, &out->text);
  }
  if (next.tail == kNoTail) {
    out->tail = kNoTail;
  } else if (next.tail == 0) {
    // Joining may have dropped a space from the front of the text.
    const size_t length = std::min(out->text.size(), next.text.size());
    out->tail = std::max(begin, out->text.size() - length);
    out->tail_unit = next.unit;
  } else {
    out->tail = out->text.size() - (next.text.size() - next.tail);
    out->tail_unit = next.tail_unit;
  }
  out->taken = next.taken;
  out->primes = next.primes;
  out->unit = false;
  out->bracketed = false;
  out->function = next.function;
  out->limits = false;
  out->words = next.words;
  out->blank_after = next.blank_after;
  out->spaced = next.spaced;
}

void append_operator(LatexPiece sign, LatexPiece* out) {
  if (sign.text.empty() && out->text.empty()) return;
  // A negation is no sign between two operands.
  if (out->text.empty() && trim_latex(sign.text) != "\\neg") {
    out->number_sign = number_sign(sign.text);
    out->blank_before_sign = out->blank_before;
    out->blank_before = false;
    out->sign_first = true;
  }
  // An operator is no script of the operand before it.
  if (sign.hanging != 0) sign.text.insert(0, "{}");
  join_latex(sign.text, &out->text);
  out->nesting = std::max(out->nesting, sign.nesting);
  out->tail = kNoTail;
  out->taken = kBothScripts;
  out->primes = 0;
  out->unit = false;
  out->bracketed = false;
  out->function = false;
  out->limits = false;
  out->words = false;
  out->blank_after = false;
  out->open_sign = std::string::npos;
  out->spaced = true;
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

LatexPiece take_last(LatexPiece* row) {
  if (row->tail == 0) return std::exchange(*row, LatexPiece());
  LatexPiece last;
  if (row->tail == kNoTail) return last;
  last.text = row->text.substr(row->tail);
  last.taken = std::exchange(row->taken, kBothScripts);
  last.primes = std::exchange(row->primes, 0);
  last.nesting = row->nesting;
  last.unit = row->tail_unit;
  last.function = std::exchange(row->function, false);
  last.words = std::exchange(row->words, false);
  last.blank_after = std::exchange(row->blank_after, false);
  row->text.resize(row->tail);
  row->tail = kNoTail;
  row->open_sign = std::string::npos;
  return last;
}

LatexPiece as_item(LatexPiece piece) {
  if (piece.tail != 0) piece.spaced = false;
  piece.sign_first = false;
  piece.number_sign = piece.blank_before_sign = false;
  piece.open_sign = std::string::npos;
  // Scripts alone are still those of what stands before them.
  if (piece.hanging == 0) piece.tail = 0;
  if (!only_primes(piece)) piece.primes = 0;
  return piece;
}

bool only_script_characters(std::string_view utf8) {
  for (size_t at = 0; at < utf8.size();) {
    if (!script_character(next_code_point(utf8, &at)).has_value()) return false;
  }
  return !utf8.empty();
}

LatexPiece with_scripts(LatexPiece base, LatexScripts scripts) {
  LatexPiece out = std::move(base);
  out.text.erase(0, std::min(out.text.find_first_not_of(' '), out.text.size()));
  trim_end(&out.text);
  if (out.hanging != 0 && out.tail != 0) {
    // More than scripts: what follows belongs to the whole.
    out.text.insert(0, "{}");
    out.hanging = 0;
  }
  // A blank that is a base stands before its scripts.
  if (out.text.empty()) out.blank_after = false;
  if (out.limits || out.text.empty()) {
    if (!scripts.sub.has_value()) scripts.sub.swap(scripts.under);
    if (!scripts.super.has_value()) scripts.super.swap(scripts.over);
  }
  const bool left = scripts.left_sub.has_value() || scripts.left_super.has_value();
  if (out.hanging != 0 &&
      (left || scripts.under.has_value() || scripts.over.has_value())) {
    out.text.insert(0, "{}");
    out.hanging = 0;
    out.unit = false;
  }
  if (scripts.under.has_value()) stack("\\underset", *scripts.under, &out);
  if (scripts.over.has_value()) stack("\\overset", *scripts.over, &out);
  const unsigned wanted = (scripts.sub.has_value() ? kSubscript : 0) |
                          (scripts.super.has_value() ? kSuperscript : 0);
  std::string shared;
  if (out.primes > 0 && out.tail == 0 && scripts.super.has_value() &&
      (out.taken & wanted & ~kSuperscript) == 0) {
    // Primes and a superscript share the one script a base can have. When the
    // base gets braces for a second subscript, the primes stay inside.
    shared = raised_primes(out.primes);
    out.text.resize(out.text.size() - static_cast<size_t>(out.primes));
    out.taken &= ~kSuperscript;
  }
  // The scripts belong to all of the base, not to its last item.
  out.tail = 0;
  if (out.hanging != 0) {
    if ((out.taken & wanted) == 0) {
      out.hanging |= wanted;
    } else {
      // A second one of a kind stands on an empty base of its own.
      out.tail = out.text.size();
      out.text += "{}";
      out.taken = 0;
      out.unit = false;
    }
  } else if (out.text.empty()) {
    if (wanted != 0) out.text = "{}";
  } else if (wanted != 0) {
    open_for_scripts(wanted, &out);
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
  if (wanted != 0) {
    (out.tail == 0 ? out.unit : out.tail_unit) = true;
    out.primes = 0;
  }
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
    out.nesting = std::max(out.nesting, front.nesting) + 1;
    out.unit = false;
    // The primes are now those of a part.
    out.primes = 0;
  }
  return out;
}

void append_row_start(const LatexPiece& cell, std::string* rows) {
  const std::string text = closed_text(cell);
  if (text.starts_with('[') || text.starts_with('*')) *rows += "{}";
  *rows += text;
}

}  // namespace grparse::office_fold
