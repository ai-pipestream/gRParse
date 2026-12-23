#include "grparse/office_fold/latex_symbols.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <set>

#include "grparse/office_fold/latex_accents.h"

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
      {U'ℏ', "hbar"}, {U'ħ', "hbar"}, {U'ℑ', "Im"}, {U'ℓ', "ell"}, {U'℘', "wp"},
      {U'ℜ', "Re"}, {U'ℵ', "aleph"}, {U'ℶ', "beth"}, {U'ℷ', "gimel"},
      {U'ℸ', "daleth"}, {U'℧', "mho"}, {U'∂', "partial"}, {U'∇', "nabla"},
      {U'∞', "infty"}, {U'∅', "emptyset"}, {U'∀', "forall"},
      {U'∃', "exists"}, {U'∄', "nexists"}, {U'∠', "angle"},
      {U'∡', "measuredangle"}, {U'∢', "sphericalangle"}, {U'□', "square"},
      {U'△', "triangle"}, {U'⊤', "top"}, {U'⊥', "perp"}, {U'§', "S"},
      {U'¶', "P"}, {U'¥', "yen"}, {U'†', "dagger"}, {U'‡', "ddagger"},
      {U'∁', "complement"}, {U'ð', "eth"}, {U'Ϝ', "digamma"}, {U'ı', "imath"},
      {U'𝚤', "imath"}, {U'𝚥', "jmath"}, {U'∎', "blacksquare"},
      {U'■', "blacksquare"}, {U'▪', "blacksquare"}, {U'▲', "blacktriangle"},
      {U'▼', "blacktriangledown"}, {U'▶', "blacktriangleright"},
      {U'◀', "blacktriangleleft"}, {U'▽', "triangledown"}, {U'▷', "triangleright"},
      {U'◁', "triangleleft"}, {U'◆', "blacklozenge"}, {U'◊', "lozenge"},
      {U'◇', "diamond"}, {U'○', "bigcirc"}, {U'●', "bullet"}, {U'★', "bigstar"},
      {U'☆', "star"}, {U'✓', "checkmark"}, {U'∟', "llcorner"}, {U'£', "pounds"},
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
      {U'∔', "dotplus"}, {U'⋒', "Cap"}, {U'⋓', "Cup"}, {U'⊟', "boxminus"},
      {U'⊠', "boxtimes"}, {U'⊡', "boxdot"}, {U'⊞', "boxplus"},
      {U'⋇', "divideontimes"}, {U'⋉', "ltimes"}, {U'⋊', "rtimes"},
      {U'⋋', "leftthreetimes"}, {U'⋌', "rightthreetimes"}, {U'⋏', "curlywedge"},
      {U'⋎', "curlyvee"}, {U'⊼', "barwedge"}, {U'⊻', "veebar"}, {U'⊺', "intercal"},
      {U'⊛', "circledast"}, {U'⊚', "circledcirc"}, {U'⊝', "circleddash"},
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
      {U'∵', "because"}, {U'≝', "triangleq"}, {U'∍', "backepsilon"},
      {U'⟂', "perp"}, {U'≲', "lesssim"}, {U'≳', "gtrsim"}, {U'≰', "nleq"},
      {U'≱', "ngeq"},
      {U'⋘', "lll"}, {U'⋙', "ggg"}, {U'⋖', "lessdot"}, {U'⋗', "gtrdot"},
      {U'≶', "lessgtr"}, {U'⋚', "lesseqgtr"}, {U'≷', "gtrless"},
      {U'⋛', "gtreqless"}, {U'≑', "doteqdot"}, {U'≒', "fallingdotseq"},
      {U'≓', "risingdotseq"}, {U'∽', "backsim"}, {U'≊', "approxeq"},
      {U'⋍', "backsimeq"}, {U'⋞', "curlyeqprec"}, {U'⋟', "curlyeqsucc"},
      {U'⋜', "eqslantless"}, {U'⋝', "eqslantgtr"}, {U'⊲', "vartriangleleft"},
      {U'⊳', "vartriangleright"}, {U'⊴', "trianglelefteq"},
      {U'⊵', "trianglerighteq"}, {U'⋐', "Subset"}, {U'⋑', "Supset"},
      {U'⊩', "Vdash"}, {U'⊪', "Vvdash"}, {U'≖', "eqcirc"}, {U'≗', "circeq"},
      {U'≏', "bumpeq"}, {U'≎', "Bumpeq"}, {U'≬', "between"}, {U'⋔', "pitchfork"},
      {U'⪅', "lessapprox"}, {U'⪆', "gtrapprox"}, {U'⪯', "preceq"},
      {U'⪰', "succeq"}, {U'⫅', "subseteqq"}, {U'⫆', "supseteqq"}, {U'⌢', "frown"},
      {U'⌣', "smile"}, {U'≁', "nsim"}, {U'≇', "ncong"}, {U'≨', "lneqq"},
      {U'≩', "gneqq"}, {U'⪇', "lneq"}, {U'⪈', "gneq"}, {U'⋦', "lnsim"},
      {U'⋧', "gnsim"}, {U'⋠', "npreceq"}, {U'⋡', "nsucceq"}, {U'⋨', "precnsim"},
      {U'⋩', "succnsim"}, {U'⊬', "nvdash"}, {U'⊭', "nvDash"}, {U'⊮', "nVdash"},
      {U'⊯', "nVDash"}, {U'⋪', "ntriangleleft"}, {U'⋫', "ntriangleright"},
      {U'⋬', "ntrianglelefteq"}, {U'⋭', "ntrianglerighteq"}, {U'⫋', "subsetneqq"},
      {U'⫌', "supsetneqq"},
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
      {U'↚', "nleftarrow"}, {U'↛', "nrightarrow"}, {U'↮', "nleftrightarrow"},
      {U'⇍', "nLeftarrow"}, {U'⇏', "nRightarrow"}, {U'⇎', "nLeftrightarrow"},
      {U'⇠', "dashleftarrow"}, {U'⇢', "dashrightarrow"}, {U'↿', "upharpoonleft"},
      {U'↾', "upharpoonright"}, {U'⇃', "downharpoonleft"},
      {U'⇂', "downharpoonright"}, {U'⇋', "leftrightharpoons"},
      {U'⇇', "leftleftarrows"}, {U'⇉', "rightrightarrows"}, {U'⇈', "upuparrows"},
      {U'⇊', "downdownarrows"}, {U'⇆', "leftrightarrows"},
      {U'⇄', "rightleftarrows"}, {U'↫', "looparrowleft"}, {U'↬', "looparrowright"},
      {U'↢', "leftarrowtail"}, {U'↣', "rightarrowtail"}, {U'↰', "Lsh"},
      {U'↱', "Rsh"}, {U'⇚', "Lleftarrow"}, {U'⇛', "Rrightarrow"},
      {U'↞', "twoheadleftarrow"}, {U'↠', "twoheadrightarrow"},
      {U'↶', "curvearrowleft"}, {U'↷', "curvearrowright"},
      {U'↺', "circlearrowleft"}, {U'↻', "circlearrowright"}, {U'⊸', "multimap"},
      {U'↭', "leftrightsquigarrow"}, {U'↝', "rightsquigarrow"},
      {U'⇝', "rightsquigarrow"},
      // Fences
      {U'\u27e8', "langle"}, {U'\u27e9', "rangle"}, {U'\u3008', "langle"},
      {U'\u3009', "rangle"}, {U'\u2329', "langle"}, {U'\u232a', "rangle"},
      {U'⌈', "lceil"}, {U'⌉', "rceil"}, {U'⌊', "lfloor"}, {U'⌋', "rfloor"},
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
      {U'ο', "o"}, {U'¼', "\\frac{1}{4}"}, {U'½', "\\frac{1}{2}"},
      {U'¾', "\\frac{3}{4}"}, {U'℃', "{}^{\\circ}\\mathrm{C}"},
      {U'℉', "{}^{\\circ}\\mathrm{F}"}, {U'{', "\\{"}, {U'}', "\\}"},
      {U'_', "\\_"}, {U'#', "\\#"}, {U'&', "\\&"}, {U'$', "\\$"},
      {U'%', "\\%"}, {U'^', "\\text{\\textasciicircum}"},
      {U'~', " \\sim "}, {U'\\', " \\backslash "},
      {U'⊄', " \\not\\subset "}, {U'⊅', " \\not\\supset "},
      {U'∌', " \\not\\ni "}, {U'ℂ', "\\mathbb{C}"},
      {U'ℍ', "\\mathbb{H}"}, {U'ℕ', "\\mathbb{N}"}, {U'ℙ', "\\mathbb{P}"},
      {U'ℚ', "\\mathbb{Q}"}, {U'ℝ', "\\mathbb{R}"}, {U'ℤ', "\\mathbb{Z}"},
      {U'ℬ', "\\mathcal{B}"}, {U'ℰ', "\\mathcal{E}"}, {U'ℱ', "\\mathcal{F}"},
      {U'ℋ', "\\mathcal{H}"}, {U'ℐ', "\\mathcal{I}"}, {U'ℒ', "\\mathcal{L}"},
      {U'ℳ', "\\mathcal{M}"}, {U'ℛ', "\\mathcal{R}"}, {U'ℯ', "e"},
      {U'ℊ', "g"}, {U'ℴ', "o"}, {U'⟦', "[\\!["}, {U'⟧', "]\\!]"}, {U'ℭ', "\\mathfrak{C}"},
      {U'ℌ', "\\mathfrak{H}"}, {U'ℨ', "\\mathfrak{Z}"}, {U'ℎ', "h"},
      {U'≢', " \\not\\equiv "}, {U'≄', " \\not\\simeq "},
      {U'≉', " \\not\\approx "}, {U'≭', " \\not\\asymp "}, {U'∸', "\\dot{-}"},
      {U'↤', " \\leftarrow\\!\\shortmid "}, {U'⟻', " \\longleftarrow\\!\\shortmid "},
      {U'∶', ":"}, {U'∷', "::"}, {U'│', "|"}, {U'║', " \\Vert "}, {U'╱', "/"},
      {U'∛', "{}^{3}\\surd "}, {U'∜', "{}^{4}\\surd "},
      {U'Å', "\\mathring{A}"}, {U'\u212b', "\\mathring{A}"},
      {U'≙', "\\mathrel{\\hat{=}}"},
      {U'\u2126', "\\Omega"}, {U'\u212a', "K"},
      // The upright letters of a differential and of constants
      {U'ⅅ', "D"}, {U'ⅆ', "d"}, {U'ⅇ', "e"}, {U'ⅈ', "i"}, {U'ⅉ', "j"},
      {U'⅓', "\\frac{1}{3}"}, {U'⅔', "\\frac{2}{3}"}, {U'⅕', "\\frac{1}{5}"},
      {U'⅖', "\\frac{2}{5}"}, {U'⅗', "\\frac{3}{5}"}, {U'⅘', "\\frac{4}{5}"},
      {U'⅙', "\\frac{1}{6}"}, {U'⅚', "\\frac{5}{6}"}, {U'⅐', "\\frac{1}{7}"},
      {U'⅛', "\\frac{1}{8}"}, {U'⅜', "\\frac{3}{8}"}, {U'⅝', "\\frac{5}{8}"},
      {U'⅞', "\\frac{7}{8}"}, {U'⅑', "\\frac{1}{9}"}, {U'⅒', "\\frac{1}{10}"},
      {U'\u2003', "\\quad "}, {U'\u2009', "\\, "},
  };
  return table;
}

// The Latin alphabets of the mathematical alphanumeric block: 52 letters
// each, from U+1D400, in this order.
constexpr std::array<std::string_view, 13> kLatinStyles = {
    "mathbf", "",         "boldsymbol", "mathcal", "mathcal",
    "mathfrak", "mathbb", "mathfrak",   "mathsf",  "mathsf",
    "mathsf", "mathsf",   "mathtt"};

// The style of a small letter or a digit. The calligraphic and the blackboard
// alphabet of LaTeX have capitals only, and other signs in the places of
// these.
std::string_view small_style(size_t alphabet) {
  if (alphabet == 3) return "";
  if (alphabet == 4) return "boldsymbol";
  return alphabet == 6 ? "mathbf" : kLatinStyles[alphabet];
}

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
    append_styled(letter < 26 ? kLatinStyles[offset / 52] : small_style(offset / 52),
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
      append_styled("boldsymbol", std::string(trim_latex(spelled)), out);
    }
    return true;
  }
  if (c >= 0x1D7CE && c < 0x1D800) {
    static constexpr std::array<std::string_view, 5> kStyles = {
        "mathbf", "mathbf", "mathsf", "mathsf", "mathtt"};
    const auto offset = static_cast<uint32_t>(c - 0x1D7CE);
    append_styled(kStyles[offset / 10],
                  std::string(1, static_cast<char>('0' + offset % 10)), out);
    return true;
  }
  return false;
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
  if (append_mathematical_letter(c, out) || draws_nothing(c)) return;
  // Math has no width of its own for the other spaces.
  append_utf8(is_space(c) ? U' ' : c, out);
}

std::string clean_utf8(std::string_view bytes) {
  std::string out;
  out.reserve(bytes.size());
  char32_t last = 0;
  size_t last_begin = 0;
  for (size_t at = 0; at < bytes.size();) {
    const auto lead = static_cast<unsigned char>(bytes[at]);
    // The length the lead byte claims and the least value of that length.
    size_t length = 0;
    char32_t least = 0;
    char32_t c = 0;
    if (lead < 0x80) {
      length = 1;
      c = lead;
    } else if ((lead >> 5) == 0x6) {
      length = 2;
      least = 0x80;
      c = lead & 0x1Fu;
    } else if ((lead >> 4) == 0xE) {
      length = 3;
      least = 0x800;
      c = lead & 0x0Fu;
    } else if ((lead >> 3) == 0x1E) {
      length = 4;
      least = 0x10000;
      c = lead & 0x07u;
    }
    bool valid = length > 0 && at + length <= bytes.size();
    for (size_t i = 1; valid && i < length; i++) {
      const auto next = static_cast<unsigned char>(bytes[at + i]);
      valid = (next >> 6) == 0x2;
      c = (c << 6) | (next & 0x3Fu);
    }
    valid = valid && c >= least && c <= 0x10FFFF &&
            !(c >= 0xD800 && c < 0xE000);
    if (!valid) {
      at++;
      continue;
    }
    // A letter and its accent as one character, where there is one.
    const char32_t both = combining_mark(c) ? composed(last, c) : 0;
    if (both != 0) {
      out.resize(last_begin);
      append_utf8(both, &out);
      last = both;
    } else if (c == '\r' || c == '\v' || c == '\f') {
      last = 0;
      out += c == '\r' ? '\n' : ' ';
    } else if (c == '\t' || c == '\n' || (c >= 0x20 && c < 0x7F) || c >= 0xA0) {
      last = c;
      last_begin = out.size();
      out += bytes.substr(at, length);
    }
    at += length;
  }
  return out;
}

char32_t next_code_point(std::string_view utf8, size_t* at) {
  const auto lead = static_cast<unsigned char>(utf8[*at]);
  *at += 1;
  if (lead < 0x80) return lead;
  char32_t c = lead < 0xE0 ? lead & 0x1Fu : lead < 0xF0 ? lead & 0x0Fu : lead & 0x07u;
  while (*at < utf8.size() &&
         (static_cast<unsigned char>(utf8[*at]) >> 6) == 0x2) {
    c = (c << 6) | (static_cast<unsigned char>(utf8[*at]) & 0x3Fu);
    *at += 1;
  }
  return c;
}

bool needs_math(char32_t c) {
  // Arrows, operators and brackets, and what extends them.
  const bool sign = (c >= 0x2190 && c < 0x2400) || (c >= 0x27C0 && c < 0x2800) ||
                    (c >= 0x2900 && c < 0x2B00);
  const bool styled = c >= 0x1D400 && c < 0x1D800;
  return sign || styled || (c >= 0x100 && c != U'’' && script_character(c).has_value()) ||
         (c >= 0x2100 && has_command(c));
}

bool has_command(char32_t c) { return symbols().contains(c) || spellings().contains(c); }

bool spaced_sign(char32_t c) {
  if (c < 0x100) return std::u32string_view(U"=+-<>±×·÷").contains(c);
  // Arrows, and operators and relations between two operands: no letters,
  // roots, angles or large operators.
  return (c >= 0x2190 && c < 0x2200) || (c >= 0x2208 && c < 0x220E) ||
         (c >= 0x2212 && c < 0x221A) || c == U'∝' || (c >= 0x2223 && c < 0x222B) ||
         (c >= 0x2234 && c < 0x22A4) || (c >= 0x22A5 && c < 0x22BE) ||
         (c >= 0x22C4 && c < 0x22EE) || (c >= 0x27F0 && c < 0x2800) ||
         (c >= 0x2A7D && c < 0x2B00);
}

bool is_space(char32_t c) {
  return c == U' ' || c == U'\t' || c == U'\n' || c == 0xA0 || c == 0x1680 ||
         (c >= 0x2000 && c < 0x200B) || c == 0x202F || c == 0x205F || c == 0x3000;
}

bool draws_nothing(char32_t c) {
  // A soft hyphen, marks for breaks and for the direction of writing, the
  // invisible operators, and what picks the form of the sign before it.
  return c == 0xAD || c == 0x200B || c == 0x200E || c == 0x200F ||
         (c >= 0x202A && c < 0x202F) || (c >= 0x2060 && c < 0x2070) ||
         (c >= 0xFE00 && c < 0xFE10) || c == 0xFEFF;
}

std::optional<ScriptCharacter> script_character(char32_t c) {
  static const std::map<char32_t, ScriptCharacter> table = {
      {U'¹', {'^', "1"}}, {U'²', {'^', "2"}}, {U'³', {'^', "3"}},
      {U'⁰', {'^', "0"}}, {U'⁴', {'^', "4"}}, {U'⁵', {'^', "5"}},
      {U'⁶', {'^', "6"}}, {U'⁷', {'^', "7"}}, {U'⁸', {'^', "8"}},
      {U'⁹', {'^', "9"}}, {U'⁺', {'^', "+"}}, {U'⁻', {'^', "-"}},
      {U'⁼', {'^', "="}}, {U'⁽', {'^', "("}}, {U'⁾', {'^', ")"}},
      {U'°', {'^', "\\circ "}}, {U'ª', {'^', "a"}}, {U'º', {'^', "o"}},
      {U'₀', {'_', "0"}}, {U'₁', {'_', "1"}}, {U'₂', {'_', "2"}},
      {U'₃', {'_', "3"}}, {U'₄', {'_', "4"}}, {U'₅', {'_', "5"}},
      {U'₆', {'_', "6"}}, {U'₇', {'_', "7"}}, {U'₈', {'_', "8"}},
      {U'₉', {'_', "9"}}, {U'₊', {'_', "+"}}, {U'₋', {'_', "-"}},
      {U'₌', {'_', "="}}, {U'₍', {'_', "("}}, {U'₎', {'_', ")"}},
      {U'\'', {'\'', "'"}}, {U'’', {'\'', "'"}}, {U'′', {'\'', "'"}}, {U'″', {'\'', "''"}},
      {U'‴', {'\'', "'''"}},
      // Raised letters
      {U'ᵃ', {'^', "a"}}, {U'ᵇ', {'^', "b"}}, {U'ᶜ', {'^', "c"}},
      {U'ᵈ', {'^', "d"}}, {U'ᵉ', {'^', "e"}}, {U'ᶠ', {'^', "f"}},
      {U'ᵍ', {'^', "g"}}, {U'ᶢ', {'^', "g"}}, {U'ʰ', {'^', "h"}},
      {U'ⁱ', {'^', "i"}}, {U'ʲ', {'^', "j"}}, {U'ᵏ', {'^', "k"}},
      {U'ˡ', {'^', "l"}}, {U'ᵐ', {'^', "m"}}, {U'ⁿ', {'^', "n"}},
      {U'ᵒ', {'^', "o"}}, {U'ᵖ', {'^', "p"}}, {U'\U000107a5', {'^', "q"}},
      {U'ʳ', {'^', "r"}}, {U'ˢ', {'^', "s"}}, {U'ᵗ', {'^', "t"}},
      {U'ᵘ', {'^', "u"}}, {U'ᵛ', {'^', "v"}}, {U'ʷ', {'^', "w"}},
      {U'ˣ', {'^', "x"}}, {U'ʸ', {'^', "y"}}, {U'ᶻ', {'^', "z"}},
      {U'ᴬ', {'^', "A"}}, {U'ᴮ', {'^', "B"}}, {U'\ua7f2', {'^', "C"}},
      {U'ᴰ', {'^', "D"}}, {U'ᴱ', {'^', "E"}}, {U'\ua7f3', {'^', "F"}},
      {U'ᴳ', {'^', "G"}}, {U'ᴴ', {'^', "H"}}, {U'ᴵ', {'^', "I"}},
      {U'ᴶ', {'^', "J"}}, {U'ᴷ', {'^', "K"}}, {U'ᴸ', {'^', "L"}},
      {U'ᴹ', {'^', "M"}}, {U'ᴺ', {'^', "N"}}, {U'ᴼ', {'^', "O"}},
      {U'ᴾ', {'^', "P"}}, {U'\ua7f4', {'^', "Q"}}, {U'ᴿ', {'^', "R"}},
      {U'ᵀ', {'^', "T"}}, {U'ᵁ', {'^', "U"}}, {U'ⱽ', {'^', "V"}},
      {U'ᵂ', {'^', "W"}}, {U'ᵅ', {'^', "\\alpha "}}, {U'ᵝ', {'^', "\\beta "}},
      {U'ᵞ', {'^', "\\gamma "}}, {U'ᵟ', {'^', "\\delta "}},
      {U'ᵋ', {'^', "\\varepsilon "}}, {U'ᶿ', {'^', "\\theta "}},
      {U'ᶥ', {'^', "\\iota "}}, {U'ᶷ', {'^', "\\upsilon "}},
      {U'ᶲ', {'^', "\\phi "}}, {U'ᵠ', {'^', "\\varphi "}},
      {U'ᵡ', {'^', "\\chi "}},
      // Lowered letters
      {U'ₐ', {'_', "a"}}, {U'ₑ', {'_', "e"}}, {U'ₕ', {'_', "h"}},
      {U'ᵢ', {'_', "i"}}, {U'ⱼ', {'_', "j"}}, {U'ₖ', {'_', "k"}},
      {U'ₗ', {'_', "l"}}, {U'ₘ', {'_', "m"}}, {U'ₙ', {'_', "n"}},
      {U'ₒ', {'_', "o"}}, {U'ₚ', {'_', "p"}}, {U'ᵣ', {'_', "r"}},
      {U'ₛ', {'_', "s"}}, {U'ₜ', {'_', "t"}}, {U'ᵤ', {'_', "u"}},
      {U'ᵥ', {'_', "v"}}, {U'ₓ', {'_', "x"}}, {U'ᵦ', {'_', "\\beta "}},
      {U'ᵧ', {'_', "\\gamma "}}, {U'ᵨ', {'_', "\\rho "}},
      {U'ᵩ', {'_', "\\varphi "}}, {U'ᵪ', {'_', "\\chi "}},
  };
  const auto found = table.find(c);
  if (found == table.end()) return std::nullopt;
  return found->second;
}

bool takes_limits(std::string_view command) {
  static const std::set<std::string_view> kCommands = {
      "\\sum", "\\prod", "\\coprod", "\\int", "\\iint", "\\iiint",
      "\\iiiint", "\\oint", "\\oiint", "\\oiiint", "\\bigwedge",
      "\\bigvee", "\\bigcap", "\\bigcup", "\\bigodot", "\\bigoplus",
      "\\bigotimes", "\\biguplus", "\\bigsqcup", "\\lim", "\\liminf",
      "\\limsup", "\\max", "\\min", "\\inf", "\\sup", "\\det", "\\gcd",
      "\\Pr"};
  return kCommands.contains(command);
}

std::string function_command(std::string_view name) {
  static const std::set<std::string_view> kNames = {
      "arccos", "arcsin", "arctan", "arg", "cos",    "cosh",   "cot", "coth",
      "csc",    "deg",    "det",    "dim", "exp",    "gcd",    "hom", "inf",
      "ker",    "lg",     "lim",    "ln",  "log",    "max",    "min", "Pr",
      "sec",    "sin",    "sinh",   "sup", "tan",    "tanh",   "liminf",
      "limsup"};
  static const std::set<std::string_view> kOperators = {
      "Cov",    "Tr",     "Var",    "arccot", "arccsc", "arcosh", "arcoth",
      "arcsec", "argmax", "argmin", "arsinh", "artanh", "csch",   "curl",
      "diag",   "erf",    "erfc",   "grad",   "lcm",    "mod",    "norm",
      "rank",   "sech",   "sgn",    "sign",   "sinc",   "span",   "supp",
      "tr"};
  if (kNames.contains(name)) return "\\" + std::string(name);
  if (kOperators.contains(name)) {
    return "\\operatorname{" + std::string(name) + "}";
  }
  return std::string();
}

std::string_view trim_latex(std::string_view latex) {
  while (latex.starts_with(' ')) latex.remove_prefix(1);
  while (latex.ends_with(' ') && !latex.ends_with("\\ ")) latex.remove_suffix(1);
  return latex;
}

}  // namespace grparse::office_fold
