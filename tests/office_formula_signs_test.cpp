// The signs of a word processor's equation gallery, and the names of functions,
// as LaTeX that every engine can set.

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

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
}

void verify_names_of_functions() {
  starmath("erf {x}", "\\operatorname{erf}(x)");
  starmath("rank A = n", "\\operatorname{rank} A=n");
  starmath("tr A B", "\\operatorname{tr} AB");
  starmath("Var X", "\\operatorname{Var} X");
  starmath("x_rank", "x_{rank}");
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
      verify_names_of_functions,
      verify_an_unfilled_equation,
  });
}
