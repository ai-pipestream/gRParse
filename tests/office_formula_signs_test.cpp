// The signs of a word processor's equation gallery, and the names of functions,
// as LaTeX that every engine can set.

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "../src/render/latex_packages.h"
#include "grparse/office_fold/latex_symbols.h"
#include "grparse/office_fold/starmath_latex.h"
#include "support/check.h"

namespace {

using grparse::office_fold::starmath_to_latex;
using grparse_test::require;

void starmath(std::string_view command, const std::string& expected) {
  const std::string latex = starmath_to_latex(command);
  require(latex == expected, "'" + std::string(command) + "' gave '" + latex +
                                 "', expected '" + expected + "'");
}

// Every sign of the groups is a command, also inside quoted text. The ones left
// out are those that neither LaTeX nor its symbol packages have.
void verify_the_gallery_has_commands() {
  for (const std::string_view group : {
           "±∞=≠~×÷!∝<≪>≫≤≥∓≅≈≡∀∁∂√∛∜∪∩∅%°℉℃∇∃∄∈∋←↑→↓↔∴+−¬∗∙⋮⋯⋱ℵℶ∎",
           "ℂðϜℊℋℌℍℎℏıℐℑ𝚤𝚥ϰℒℓℕ℘ℚℛℜℝℤ℧Åℬℰℱℳℴℷℸ",
           "∘⋅⊎⊓⊔∧∨∔∸∖⋒⋓⊟⊠⊡⊞⋇⋉⋊⋋⋌⋏⋎⊼⊻⊺⊕⊖⊗⊘⊙⊛⊚⊝†‡⋆⋄≀△⋀⋁⨀⨂⨁⨆⨄",
           "∵⋘⋙≦≧≲≳⋖⋗≶⋚≷⋛≑≒≓∽≊⋍≼≽⋞⋟≾≿⋜⋝⊆⊇⊲⊳⊴⊵⊨⋐⋑⊏⊐⊩⊪≖≗≜≏≎≬⋔≐⋈∼≃≍≺≻⊂⊃⊑⊒∥⊥⊢⊣",
           "↕⇐⇒⇑⇓⇔⇕⟵⟶⟷⟸⟹⟺↗↖↘↙↚↛↮⇍⇏⇎⇠⇢↤↦⟻⟼↩↪↼↽⇀⇁↿↾⇃⇂⇋⇌⇇⇉⇈⇊⇆⇄↫↬↢↣↰↱⇚⇛↞↠↶↷↺↻⊸↭↝⇝",
           "≮≯≰≱≢≁≄≉≇≨≩⋦⋧⊀⊁⋠⋡⋨⋩∤∦⊬⊭⊮⊯⋪⋫⋬⋭∉∌⊄⊅⊈⊉⊊⊋",
           "∟∠∡∢∶∷ⅅⅆⅇⅈⅉ⅓⅔⅕⅖⅗⅘⅙⅚⅐⅛⅜⅝⅞⅑⅒½¼¾£•■▪▲▼◆○●★✓│║╱∑∫∮∯∰"}) {
    for (size_t at = 0; at < group.size();) {
      const size_t begin = at;
      grparse::office_fold::next_code_point(group, &at);
      const std::string sign(group.substr(begin, at - begin));
      for (const std::string& command : {"a " + sign + " b", "a \"" + sign + "\" b"}) {
        const std::string latex = starmath_to_latex(command);
        require(std::ranges::all_of(latex, [](char c) { return static_cast<unsigned char>(c) < 0x80; }),
                "'" + command + "' gave '" + latex + "'");
      }
    }
  }
}

void verify_signs() {
  starmath("a ≢ b", "a \\not\\equiv b");
  starmath("N₂+3H₂⇄2NH₃", "N_{2}+3H_{2} \\rightleftarrows 2NH_{3}");
  starmath("A⇏B", "A \\nRightarrow B");
  starmath("G = N ⋊ H", "G=N \\rtimes H");
  starmath("int f(x)ⅆx", "\\int f(x)dx");
  starmath("⅓x + ⅔^2", "\\frac{1}{3}x+{\\frac{2}{3}}^{2}");
  starmath("5\" \"Å", "5\\ \\mathring{A}");
}

// Math sets space around a sign, and none around a letter or an angle.
void verify_blanks_beside_signs() {
  starmath("p\" \"⇔\" \"q", "p \\Leftrightarrow q");
  starmath("A\" \"\"⊂\"\" \"B", "A \\subset B");
  starmath("x\" \"∠\" \"y", "x\\ \\angle\\ y");
  starmath("∞\" \"x", "\\infty\\ x");
  starmath("a \" \" -> \" \" b", "a \\rightarrow b");
  starmath("x \" \" \" \" = y", "x=y");
  starmath("a \" \" {-b}", "a\\ -b");
  starmath("x \" \" {²} y", "x^{2}y");
  starmath("\"if\" \" \" neg p", "\\text{if}\\ \\neg p");
  starmath("x \" \" \"if\" \" \" -1 <= x", "x\\ \\text{if}\\ -1 \\leq x");
  starmath("\"gain\" \" \" - \" \" \"loss\"", "\\text{gain}-\\text{loss}");
  starmath("\"gain\" \" \" − \" \" \"loss\"", "\\text{gain}-\\text{loss}");
  starmath("\"if\" \" \" −1 <= x", "\\text{if}\\ -1 \\leq x");
  starmath("\"if\" \" \" \"-\"1", "\\text{if}\\ -1");
  starmath("\"if\" \" \" size 12 -1", "\\text{if}\\ -1");
  starmath("bold \"if\" \" \" -1", "\\boldsymbol{\\text{if}}\\ -1");
  starmath("{x \" \" \"if\"} \" \" -1", "x\\ \\text{if}\\ -1");
  starmath("\"α is\" \" \" -1", "\\alpha \\text{ is}\\ -1");
  starmath("\"from 0 to ∞\" \" \" -1", "\\text{from 0 to } \\infty\\ -1");
  starmath("{\"if\" x} \" \" -1", "\\text{if}x-1");
  starmath("Größe \" \" -1", "\\text{Größe}\\ -1");
  starmath("underline \"if\" \" \" -1", "\\underline{\\text{if}}\\ -1");
  starmath("\"if\" \" \" ±1", "\\text{if}\\ \\pm 1");
  starmath("underline \"gain\" \" \" - \" \" \"loss\"", "\\underline{\\text{gain}}-\\text{loss}");
  starmath("x \" \" {'} y", "x'y");
  starmath("10\" \"\u2126", "10\\ \\Omega");
}

// A closing bracket is no sign between two operands.
void verify_blanks_beside_brackets() {
  starmath("f(x) \" \" \"for\" \" \" x > 0", "f(x)\\ \\text{for}\\ x>0");
  starmath("[0, 1] \" \" \"and\" \" \" [2, 3]", "[0,1]\\ \\text{and}\\ [2,3]");
  starmath("Mass \" \" (kg)", "Mass\\ (kg)");
  starmath("sin (x) \" \" y", "\\sin(x)\\ y");
  starmath("lline x rline \" \" y", "|x|\\ y");
}

// Math fonts have no letters with accents. Text has them, for words, and math
// draws the accents of variables.
void verify_letters_with_accents() {
  starmath("Größe = 5", "\\text{Größe}=5");
  starmath("{A} rsub {Fläche}", "A_{\\text{Fläche}}");
  starmath("Coût = Quantité × Prix", "\\text{Coût}=\\text{Quantité} \\times Prix");
  starmath("Straße^2 over ß", "\\frac{\\text{Straße}^{2}}{\\text{ß}}");
  starmath("ŷ = a + bx", "\\hat{y}=a+bx");
  starmath("2ŷ_1 + ế", "2\\hat{y}_{1}+\\acute{\\hat{e}}");
  starmath("î", "\\hat{\\imath}");
  starmath("ħ over 2", "\\frac{\\hbar}{2}");
  starmath("д = 速度", "\\text{д}=\\text{速度}");
}

// A mark is drawn on the character before it, which it can also be typed with.
void verify_combining_marks() {
  starmath("x\u0304 = 5", "\\bar{x}=5");
  starmath("p\u0302q", "\\hat{p}q");
  starmath("v\u20D7_1", "\\vec{v}_{1}");
  starmath("\"x\u0304 is\"", "\\bar{x}\\text{ is}");
  starmath("\"x\u0304\"", "\\bar{x}");
  starmath("α\u0302", "\\hat{\\alpha}");
  starmath("Gro\u0308ße", "\\text{Größe}");
  starmath("\"Gro\u0308ße\"", "\\text{Größe}");
  starmath("A =\u0338 B", "A \\neq B");
  starmath("1/3 = 0.3\u0305", "1/3=0.\\overline{3}");
  starmath("\u00B5\u0302 = x\u0304", "\\hat{\\mu}=\\bar{x}");
  starmath("\u2202\u0304 f", "\\bar{\\partial}f");
  starmath("ŷ\u0304", "\\bar{\\hat{y}}");
  starmath("xŷ\u0308z", "x\\ddot{\\hat{y}}z");
  starmath("\"50%e\u0301\"", "50\\%\\acute{e}");
  starmath("\"50%e\u0301lan\"", "\\text{50\\%élan}");
  // Letters with a form of their own are parts of a name, as all letters are.
  starmath("inℓ + reℏ", "in \\ell +re \\hbar");
  starmath("inℵ", "in \\aleph");
  starmath("g_2℘(z)", "g_{2} \\wp (z)");
  starmath("1 over℘", "\\frac{1}{\\wp}");
  starmath("2 ℓ in ℝ", "2 \\ell \\in \\mathbb{R}");
  // A quotation mark in a comment opens no text.
  starmath("%% 5\" pipe\n%beta\u0302", "\\hat{\\beta}");
  // An escaped percent sign starts no comment, a comment after an escaped
  // backslash is one.
  starmath("50\\%%alpha + xŷz", "50\\% \\alpha +x\\hat{y}z");
  starmath("50\\%%alpha + \"50%e\u0301lan\"", "50\\% \\alpha +\\text{50\\%élan}");
  starmath("a\\\\%% \"b\n%beta\u0302", "a \\backslash \\hat{\\beta}");
  starmath("\\\\\"50%% e\u0301lan\"", "\\backslash \\text{50\\%\\% élan}");
  starmath("x\u0338", "\\cancel{x}");
  starmath("a = \u0304", "a=\\bar{}");
  starmath("a =\u0302 b", "a\\mathrel{\\hat{=}}b");
}

// Unicode has one character for some of these and not for others. A typed mark is
// that of a variable, unless a word has the letter.
void verify_variables_next_to_others() {
  starmath("A\u0304BC + AB\u0304C", "\\bar{A}BC+A\\bar{B}C");
  starmath("mx\u0307y + m\u1E8Bt", "m\\dot{x}y+m\\dot{x}t");
  starmath("xy\u0302z", "x\\hat{y}z");
  starmath("r\u0307\u20D7", "\\vec{\\dot{r}}");
  starmath("\"x\u0307 is\"", "\\dot{x}\\text{ is}");
  starmath("\"vārds\"", "\\text{vārds}");
  starmath("%beta\u0302 = %omega\u20D7", "\\hat{\\beta}=\\vec{\\omega}");
  // The letters before a mark are no word of the core.
  starmath("P = maẋ", "P=ma\\dot{x}");
  starmath("wp\u0302", "w\\hat{p}");
  starmath("2gt\u0307 + e^{in\u0302}", "2g\\dot{t}+e^{i\\hat{n}}");
  starmath("Ångstrom", "\\text{Ångstrom}");
  starmath("hız = ħk", "\\text{hız}= \\hbar k");
}

// Math fonts have other letters in the places of these.
void verify_signs_of_text() {
  starmath("P(“heads”) = 0.5", "P(\\text{“}heads\\text{”})=0.5");
  starmath("«oui»", "\\text{«}oui\\text{»}");
  starmath("₩5000", "\\text{₩}5000");
  starmath("₱5000", "\\text{₱}5000");
}

// Autocorrection turns a typed apostrophe into a curly one.
void verify_curly_apostrophes_are_primes() {
  starmath("f’(x)", "f'(x)");
  starmath("f’’(x) = 2", "f''(x)=2");
  starmath("x’_1^2", "x_{1}^{\\prime2}");
  starmath("\"don’t stop\"", "\\text{don’t stop}");
}

// A word has no length limit.
void verify_a_long_word_takes_no_time() {
  for (const std::string letter : {"a", "ð", "ä", "a\u0304", "\u0304"}) {
    std::string word;
    for (int i = 0; i < 100'000; i++) word += letter;
    const auto begin = std::chrono::steady_clock::now();
    require(!grparse::office_fold::starmath_to_latex(word).empty(), "the word is kept");
    require(std::chrono::steady_clock::now() - begin < std::chrono::seconds(5),
            "100,000 times " + letter + " takes too long");
  }
}

void verify_names_of_functions() {
  starmath("erf {x}", "\\operatorname{erf}(x)");
  starmath("rank A = n", "\\operatorname{rank} A=n");
  starmath("tr A B", "\\operatorname{tr} AB");
  starmath("Var X", "\\operatorname{Var} X");
  starmath("x_rank", "x_{rank}");
}

// Signs that need a package get it, each in a document by itself.
void verify_the_packages_of_signs() {
  for (const std::string sign : {"⊴", "⊵", "⊲", "⊳", "↝", "⇝", "◊", "≴", "∴"}) {
    grparse::render::LatexPackages packages;
    packages.add_formula(starmath_to_latex("a " + sign + " b"));
    require(packages.preamble().contains("amssymb"), sign + " has no package");
  }
}

void verify_an_unfilled_equation() {
  using grparse::office_fold::starmath_is_unfilled;
  require(starmath_is_unfilled("size 12 {\" \"}") && starmath_is_unfilled("bold {\" \"}") &&
              starmath_is_unfilled("nitalic {{} {}}"),
          "settings and blanks show nothing");
  require(!starmath_is_unfilled("size 12 {x}") && !starmath_is_unfilled("{\" x\"}") &&
              !starmath_is_unfilled("%% a comment") && !starmath_is_unfilled("<?>"),
          "a letter, a comment and a gap are something");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("office_formula_signs_test", "ok", {
      verify_the_gallery_has_commands,
      verify_signs,
      verify_blanks_beside_signs,
      verify_blanks_beside_brackets,
      verify_letters_with_accents,
      verify_combining_marks,
      verify_variables_next_to_others,
      verify_the_packages_of_signs,
      verify_signs_of_text,
      verify_curly_apostrophes_are_primes,
      verify_a_long_word_takes_no_time,
      verify_names_of_functions,
      verify_an_unfilled_equation,
  });
}
