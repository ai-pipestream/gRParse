#include "grparse/office_fold/latex_symbols.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <set>

namespace grparse::office_fold {

namespace {

const std::map<char32_t, std::string_view>& symbols() {
  static const std::map<char32_t, std::string_view> table = {
      // Greek
      {U'Γ', "Gamma"}, {U'Δ', "Delta"}, {U'Θ', "Theta"}, {U'Λ', "Lambda"},
      {U'Ξ', "Xi"}, {U'Π', "Pi"}, {U'Σ', "Sigma"}, {U'Υ', "Upsilon"},
      {U'Φ', "Phi"}, {U'Ψ', "Psi"}, {U'Ω', "Omega"}, {U'α', "alpha"},
      {U'β', "beta"}, {U'γ', "gamma"}, {U'δ', "delta"}, {U'ε', "varepsilon"},
      {U'ζ', "zeta"}, {U'η', "eta"}, {U'θ', "theta"}, {U'ι', "iota"},
      {U'κ', "kappa"}, {U'λ', "lambda"}, {U'μ', "mu"}, {U'µ', "mu"},
      {U'ν', "nu"}, {U'ξ', "xi"}, {U'π', "pi"}, {U'ρ', "rho"},
      {U'ς', "varsigma"}, {U'σ', "sigma"}, {U'τ', "tau"}, {U'υ', "upsilon"},
      {U'φ', "varphi"}, {U'χ', "chi"}, {U'ψ', "psi"}, {U'ω', "omega"},
      {U'ϑ', "vartheta"}, {U'ϕ', "phi"}, {U'ϖ', "varpi"}, {U'ϱ', "varrho"},
      {U'ϰ', "varkappa"}, {U'ϵ', "epsilon"},
      // Letter-like
      {U'ℏ', "hbar"}, {U'ℑ', "Im"}, {U'ℓ', "ell"}, {U'℘', "wp"},
      {U'ℜ', "Re"}, {U'ℵ', "aleph"}, {U'ℶ', "beth"}, {U'ℷ', "gimel"},
      {U'ℸ', "daleth"}, {U'℧', "mho"}, {U'∂', "partial"}, {U'∇', "nabla"},
      {U'∞', "infty"}, {U'∅', "emptyset"}, {U'∀', "forall"},
      {U'∃', "exists"}, {U'∄', "nexists"}, {U'∠', "angle"},
      {U'∡', "measuredangle"}, {U'∢', "sphericalangle"}, {U'□', "square"},
      {U'△', "triangle"}, {U'⊤', "top"}, {U'⊥', "perp"}, {U'§', "S"},
      {U'¶', "P"}, {U'¥', "yen"}, {U'†', "dagger"}, {U'‡', "ddagger"},
      // Dots
      {U'…', "ldots"}, {U'⋯', "cdots"}, {U'⋮', "vdots"}, {U'⋱', "ddots"},
      // Binary operators
      {U'±', "pm"}, {U'∓', "mp"}, {U'×', "times"}, {U'÷', "div"},
      {U'·', "cdot"}, {U'⋅', "cdot"}, {U'∗', "ast"}, {U'⋆', "star"},
      {U'∘', "circ"}, {U'◦', "circ"}, {U'•', "bullet"}, {U'∙', "bullet"},
      {U'◯', "bigcirc"}, {U'∩', "cap"}, {U'∪', "cup"}, {U'⊎', "uplus"},
      {U'⊓', "sqcap"}, {U'⊔', "sqcup"}, {U'∧', "wedge"}, {U'∨', "vee"},
      {U'⊕', "oplus"}, {U'⊖', "ominus"}, {U'⊗', "otimes"}, {U'⊘', "oslash"},
      {U'⊙', "odot"}, {U'∖', "setminus"}, {U'≀', "wr"}, {U'¬', "neg"},
      {U'⋄', "diamond"},
      // Relations
      {U'≠', "neq"}, {U'≤', "leq"}, {U'≥', "geq"}, {U'⩽', "leqslant"},
      {U'⩾', "geqslant"}, {U'≦', "leqq"}, {U'≧', "geqq"}, {U'≪', "ll"},
      {U'≫', "gg"}, {U'≮', "nless"}, {U'≯', "ngtr"}, {U'≺', "prec"},
      {U'≻', "succ"}, {U'≼', "preceq"}, {U'≽', "succeq"},
      {U'≾', "precsim"}, {U'≿', "succsim"}, {U'⊀', "nprec"},
      {U'⊁', "nsucc"}, {U'≈', "approx"}, {U'∼', "sim"}, {U'≃', "simeq"},
      {U'≅', "cong"}, {U'≡', "equiv"}, {U'≍', "asymp"}, {U'≐', "doteq"},
      {U'≜', "triangleq"}, {U'∝', "propto"}, {U'∈', "in"}, {U'∉', "notin"},
      {U'∋', "ni"}, {U'⊂', "subset"}, {U'⊃', "supset"}, {U'⊆', "subseteq"},
      {U'⊇', "supseteq"}, {U'⊈', "nsubseteq"}, {U'⊉', "nsupseteq"},
      {U'⊊', "subsetneq"}, {U'⊋', "supsetneq"}, {U'⊏', "sqsubset"},
      {U'⊐', "sqsupset"}, {U'⊑', "sqsubseteq"}, {U'⊒', "sqsupseteq"},
      {U'∥', "parallel"}, {U'‖', "Vert"}, {U'∦', "nparallel"},
      {U'∣', "mid"}, {U'∤', "nmid"}, {U'⊢', "vdash"}, {U'⊣', "dashv"},
      {U'⊨', "models"}, {U'⋈', "bowtie"}, {U'∴', "therefore"},
      {U'∵', "because"},
      // Arrows
      {U'←', "leftarrow"}, {U'↑', "uparrow"}, {U'→', "rightarrow"},
      {U'↓', "downarrow"}, {U'↔', "leftrightarrow"}, {U'↕', "updownarrow"},
      {U'↖', "nwarrow"}, {U'↗', "nearrow"}, {U'↘', "searrow"},
      {U'↙', "swarrow"}, {U'↦', "mapsto"}, {U'↩', "hookleftarrow"},
      {U'↪', "hookrightarrow"}, {U'↼', "leftharpoonup"},
      {U'↽', "leftharpoondown"}, {U'⇀', "rightharpoonup"},
      {U'⇁', "rightharpoondown"}, {U'⇌', "rightleftharpoons"},
      {U'⇐', "Leftarrow"}, {U'⇑', "Uparrow"}, {U'⇒', "Rightarrow"},
      {U'⇓', "Downarrow"}, {U'⇔', "Leftrightarrow"}, {U'⇕', "Updownarrow"},
      {U'⟵', "longleftarrow"}, {U'⟶', "longrightarrow"},
      {U'⟷', "longleftrightarrow"}, {U'⟹', "Longrightarrow"},
      {U'⟸', "Longleftarrow"}, {U'⟺', "Longleftrightarrow"},
      {U'⟼', "longmapsto"},
      // Fences
      {U'⟨', "langle"}, {U'⟩', "rangle"}, {U'〈', "langle"},
      {U'〉', "rangle"}, {U'⌈', "lceil"}, {U'⌉', "rceil"}, {U'⌊', "lfloor"},
      {U'⌋', "rfloor"},
      // Large operators
      {U'∑', "sum"}, {U'∏', "prod"}, {U'∐', "coprod"}, {U'∫', "int"},
      {U'∬', "iint"}, {U'∭', "iiint"}, {U'⨌', "iiiint"}, {U'∮', "oint"},
      {U'∯', "oiint"}, {U'∰', "oiiint"}, {U'⋀', "bigwedge"},
      {U'⋁', "bigvee"}, {U'⋂', "bigcap"}, {U'⋃', "bigcup"},
      {U'⨀', "bigodot"}, {U'⨁', "bigoplus"}, {U'⨂', "bigotimes"},
      {U'⨄', "biguplus"}, {U'⨆', "bigsqcup"}, {U'√', "surd"},
  };
  return table;
}

// Characters LaTeX spells with more than one command, or with none.
const std::map<char32_t, std::string_view>& spellings() {
  static const std::map<char32_t, std::string_view> table = {
      {U'–', "-"}, {U'—', "-"}, {U'−', "-"}, {U'⁄', "/"}, {U'∕', "/"},
      {U'ο', "o"}, {U'¹', "^{1}"}, {U'²', "^{2}"}, {U'³', "^{3}"},
      {U'°', "^{\\circ}"}, {U'¼', "\\frac{1}{4}"}, {U'½', "\\frac{1}{2}"},
      {U'¾', "\\frac{3}{4}"}, {U'℃', "{}^{\\circ}\\mathrm{C}"},
      {U'℉', "{}^{\\circ}\\mathrm{F}"}, {U'′', "'"}, {U'″', "''"},
      {U'‴', "'''"}, {U'{', "\\{"}, {U'}', "\\}"}, {U'_', "\\_"},
      {U'#', "\\#"}, {U'&', "\\&"}, {U'$', "\\$"}, {U'%', "\\%"},
      {U'~', " \\sim "}, {U'\\', " \\backslash "}, {U'ℂ', "\\mathbb{C}"},
      {U'ℍ', "\\mathbb{H}"}, {U'ℕ', "\\mathbb{N}"}, {U'ℙ', "\\mathbb{P}"},
      {U'ℚ', "\\mathbb{Q}"}, {U'ℝ', "\\mathbb{R}"}, {U'ℤ', "\\mathbb{Z}"},
      {U'ℬ', "\\mathcal{B}"}, {U'ℰ', "\\mathcal{E}"}, {U'ℱ', "\\mathcal{F}"},
      {U'ℋ', "\\mathcal{H}"}, {U'ℐ', "\\mathcal{I}"}, {U'ℒ', "\\mathcal{L}"},
      {U'ℳ', "\\mathcal{M}"}, {U'ℛ', "\\mathcal{R}"}, {U'ℯ', "\\mathcal{e}"},
      {U'ℊ', "\\mathcal{g}"}, {U'ℴ', "\\mathcal{o}"}, {U'ℭ', "\\mathfrak{C}"},
      {U'ℌ', "\\mathfrak{H}"}, {U'ℨ', "\\mathfrak{Z}"}, {U'ℎ', "h"},
      // Invisible operators have no spelling.
      {U'\u2061', ""}, {U'\u2062', ""}, {U'\u2063', ""}, {U'\u2064', ""},
      {U'\u200b', ""}, {U'\u00a0', " "}, {U'\u2003', "\\quad "},
      {U'\u2009', "\\, "},
  };
  return table;
}

// The Latin alphabets of the mathematical alphanumeric block: 52 letters
// each, from U+1D400, in this order.
constexpr std::array<std::string_view, 13> kLatinStyles = {
    "mathbf", "",         "boldsymbol", "mathcal", "mathcal",
    "mathfrak", "mathbb", "mathfrak",   "mathsf",  "mathsf",
    "mathsf", "mathsf",   "mathtt"};

// The Greek alphabets of the block: 58 letters each, from U+1D6A8. The
// second one is the italic, which is LaTeX's own.
constexpr std::array<bool, 5> kGreekBold = {true, false, true, true, true};

void append_styled(std::string_view style, const std::string& letter,
                   std::string* out) {
  if (style.empty()) {
    *out += letter;
    return;
  }
  *out += "\\" + std::string(style) + "{" + letter + "}";
}

bool append_mathematical_letter(char32_t c, std::string* out) {
  if (c >= 0x1D400 && c < 0x1D6A4) {
    const auto offset = static_cast<uint32_t>(c - 0x1D400);
    const uint32_t letter = offset % 52;
    append_styled(kLatinStyles[offset / 52],
                  std::string(1, static_cast<char>(
                                     letter < 26 ? 'A' + letter
                                                 : 'a' + letter - 26)),
                  out);
    return true;
  }
  if (c >= 0x1D6A8 && c < 0x1D7CA) {
    const auto offset = static_cast<uint32_t>(c - 0x1D6A8);
    const uint32_t letter = offset % 58;
    // The variant letters that follow omega, in the block's order.
    static constexpr std::array<char32_t, 7> kVariants = {
        U'∂', U'ϵ', U'ϑ', U'ϰ', U'ϕ', U'ϱ', U'ϖ'};
    char32_t plain = 0;
    if (letter == 17) {
      plain = U'Θ';  // The capital theta symbol.
    } else if (letter < 25) {
      plain = 0x0391 + letter;
    } else if (letter == 25) {
      plain = U'∇';
    } else if (letter < 51) {
      plain = 0x03B1 + (letter - 26);
    } else {
      plain = kVariants[letter - 51];
    }
    std::string spelled;
    append_math_character(plain, &spelled);
    if (!kGreekBold[offset / 58]) {
      *out += spelled;
    } else {
      append_styled("boldsymbol", tidy_latex(spelled), out);
    }
    return true;
  }
  if (c >= 0x1D7CE && c < 0x1D800) {
    static constexpr std::array<std::string_view, 5> kStyles = {
        "mathbf", "mathbb", "mathsf", "mathsf", "mathtt"};
    const auto offset = static_cast<uint32_t>(c - 0x1D7CE);
    append_styled(kStyles[offset / 10],
                  std::string(1, static_cast<char>('0' + offset % 10)), out);
    return true;
  }
  return false;
}

// Superscript and subscript digits, as scripts.
bool append_script_digit(char32_t c, std::string* out) {
  const bool super = c == 0x2070 || (c >= 0x2074 && c <= 0x2079);
  const bool sub = c >= 0x2080 && c <= 0x2089;
  if (!super && !sub) return false;
  *out += super ? "^{" : "_{";
  *out += static_cast<char>('0' + (c & 0xF));
  *out += "}";
  return true;
}

void append_utf8(char32_t c, std::string* out) {
  if (c < 0x80) {
    *out += static_cast<char>(c);
  } else if (c < 0x800) {
    *out += static_cast<char>(0xC0 | (c >> 6));
    *out += static_cast<char>(0x80 | (c & 0x3F));
  } else if (c < 0x10000) {
    *out += static_cast<char>(0xE0 | (c >> 12));
    *out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
    *out += static_cast<char>(0x80 | (c & 0x3F));
  } else {
    *out += static_cast<char>(0xF0 | (c >> 18));
    *out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
    *out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
    *out += static_cast<char>(0x80 | (c & 0x3F));
  }
}

}  // namespace

void append_math_character(char32_t c, std::string* out) {
  if (auto found = symbols().find(c); found != symbols().end()) {
    *out += " \\" + std::string(found->second) + " ";
    return;
  }
  if (auto found = spellings().find(c); found != spellings().end()) {
    *out += found->second;
    return;
  }
  if (append_mathematical_letter(c, out) || append_script_digit(c, out)) return;
  append_utf8(c, out);
}

char32_t next_code_point(std::string_view utf8, size_t* at) {
  const auto lead = static_cast<unsigned char>(utf8[*at]);
  *at += 1;
  if (lead < 0x80) return lead;
  int more = 0;
  char32_t c = 0;
  if ((lead >> 5) == 0x6) {
    more = 1;
    c = lead & 0x1Fu;
  } else if ((lead >> 4) == 0xE) {
    more = 2;
    c = lead & 0x0Fu;
  } else if ((lead >> 3) == 0x1E) {
    more = 3;
    c = lead & 0x07u;
  } else {
    return 0xFFFD;
  }
  for (; more > 0; more--) {
    if (*at >= utf8.size()) return 0xFFFD;
    const auto next = static_cast<unsigned char>(utf8[*at]);
    if ((next >> 6) != 0x2) return 0xFFFD;
    c = (c << 6) | (next & 0x3Fu);
    *at += 1;
  }
  return c;
}

std::string math_text(std::string_view utf8) {
  std::string out;
  for (size_t at = 0; at < utf8.size();) {
    const char32_t c = next_code_point(utf8, &at);
    if (c != 0xFFFD) append_math_character(c, &out);
  }
  return out;
}

std::string function_command(std::string_view name) {
  static const std::set<std::string_view> kNames = {
      "arccos", "arcsin", "arctan", "arg", "cos",    "cosh",   "cot", "coth",
      "csc",    "deg",    "det",    "dim", "exp",    "gcd",    "hom", "inf",
      "ker",    "lg",     "lim",    "ln",  "log",    "max",    "min", "Pr",
      "sec",    "sin",    "sinh",   "sup", "tan",    "tanh",   "liminf",
      "limsup"};
  static const std::set<std::string_view> kOperators = {
      "arccot", "arcosh", "arcoth", "argmax", "argmin", "arsinh", "artanh",
      "csch",   "mod",    "sech",   "sgn"};
  if (kNames.contains(name)) return "\\" + std::string(name);
  if (kOperators.contains(name)) {
    return "\\operatorname{" + std::string(name) + "}";
  }
  return std::string();
}

std::string tidy_latex(std::string_view latex) {
  std::string out;
  for (size_t i = 0; i < latex.size(); i++) {
    if (latex[i] == '\\' && i + 1 < latex.size()) {
      out += latex[i];
      out += latex[++i];
      continue;
    }
    if (latex[i] == ' ' && (out.empty() || (out.back() == ' ' &&
                                            !out.ends_with("\\ ")))) {
      continue;
    }
    out += latex[i];
  }
  while (out.ends_with(' ') && !out.ends_with("\\ ")) out.pop_back();
  return out;
}

}  // namespace grparse::office_fold
