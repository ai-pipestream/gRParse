// StarMath commands and the LaTeX they give.

#include <string>
#include <string_view>
#include <utility>
#include <vector>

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

void verify_starmath() {
  starmath("a = b", "a=b");
  starmath("A\"=\"π {r} ^ {2} \" \"", "A= \\pi r^{2}");
  starmath("%alpha + %iBETA", "\\alpha +Β");
  starmath("a over b", "\\frac{a}{b}");
  starmath("a cdot b over c", "\\frac{a \\cdot b}{c}");
  starmath("a + b over c", "a+\\frac{b}{c}");
  starmath("x = {- b ± sqrt {{b} ^ {2} \"-\"4 ac}} over {2 a}",
           "x=\\frac{-b \\pm \\sqrt{b^{2}-4ac}}{2a}");
  starmath("{{a} over {b}} ^ {2}", "{\\frac{a}{b}}^{2}");
  starmath("{N} rsub {s} rsup {P}", "N_{s}^{P}");
  starmath("C lsub 6 lsup 14", "{}_{6}^{14}C");
  starmath("sum from {k\"=\"0} to {n} {left (binom {n} {k} right ) {x} ^ {k}}",
           "\\sum_{k=0}^{n}\\left(\\genfrac{}{}{0pt}{}{n}{k}\\right)x^{k}");
  starmath("lllint from {C} to <?> {{1} over {z} dz}",
           "\\oiiint_{C}^{}\\frac{1}{z}dz");
  starmath(" from {n} to {m} {X}", "{}_{n}^{m}X");
  starmath("int {x dx}", "\\int xdx");
  starmath("lim from {n toward infinity} a_n", "\\lim_{n \\rightarrow \\infty}a_{n}");
  starmath("log {left (x right )}", "\\log\\left(x\\right)");
  starmath("cos {{nπx} over {L}}", "\\cos(\\frac{n \\pi x}{L})");
  starmath("sin^2 x + 1", "\\sin^{2} x+1");
  starmath("func f(x)", "\\operatorname{f}(x)");
  starmath("nroot 3 x + sqrt 2", "\\sqrt[3]{x}+\\sqrt{2}");
  starmath("abs {x} <= norm y", "\\left|x\\right| \\leq \\operatorname{norm} y");
  starmath("left lbrace a mline b right none", "\\left\\{a \\middle| b\\right.");
  starmath("\\(2x\"+\"1\\)", "(2x+1)");
  starmath("{x+y} underbrace {two}", "\\underbrace{x+y}_{two}");
  starmath("matrix {a # b ## c # d}", "\\begin{matrix}a&b\\\\c&d\\end{matrix}");
  starmath("stack {a # b}", "\\begin{aligned}a\\\\b\\end{aligned}");
  starmath("stack { x = 1 }", "x=1");
  starmath("stack { a + b } ^ 2", "{a+b}^{2}");
  starmath("stack { a + b } ²", "{a+b}^{2}");
  starmath("stack { a + b } '", "{a+b}'");
  starmath("stack { a + b } ' ^ 2", "{a+b}^{\\prime2}");
  starmath("stack { a + } ²", "{a+}^{2}");
  starmath("a newline b", "\\begin{aligned}a\\\\b\\end{aligned}");
  starmath("vec v + widehat {ab}", "\\vec{v}+\\widehat{ab}");
  starmath("bold color red size 12 nitalic x", "\\boldsymbol{x}");
  starmath("color rgb 1 2 3 x", "x");
  starmath("\"where it holds\" x in setR", "\\text{where it holds}x \\in \\mathbb{R}");
  starmath("a ~ b %% a comment", "a\\ b");
}

// The Word import writes a space as a quoted one, and it is drawn. Math sets
// its own space around a sign and drops the characters.
void verify_a_blank_parts_two_operands() {
  starmath("Net\" \"Profit\" \"Margin\"=\" {Net\" \"Income} over {Total\" \"Revenue}",
           "Net\\ Profit\\ Margin=\\frac{Net\\ Income}{Total\\ Revenue}");
  starmath("{5\" \"m\" \"s} ^ {\"-\"1}", "{5\\ m\\ s}^{-1}");
  starmath("x\" \"if\" \"y\">\"0", "x\\ if\\ y>0");
  starmath("x\" \"\"=\"\" \"y\" \"+\" \"z", "x=y+z");
  starmath("{x\" \"} y {\" \"z}", "x\\ y\\ z");
  starmath("%alpha\" \"\" \"x", "\\alpha\\ x");
  starmath("x\" \"^2 y", "x\\ {}^{2}y");
  starmath("sin\" \"{x+y}", "\\sin(x+y)");
  starmath("{a} over {\" \"}", "\\frac{a}{}");
  starmath("\" x\"y", "xy");
}

// The core has these for letters, but draws them apart from what follows.
void verify_functions_the_core_does_not_know() {
  starmath("sec {x} = {1} over {cos {x}}", "\\sec(x)=\\frac{1}{\\cos(x)}");
  starmath("det {A+B}", "\\det(A+B)");
  starmath("a mod n", "a\\operatorname{mod} n");
  starmath("csch^2 x", "\\operatorname{csch}^{2} x");
  starmath("x_det", "x_{det}");
  starmath("secs {x}", "secsx");
  starmath("norm = sqrt {x^2}", "\\operatorname{norm}=\\sqrt{x^{2}}");
  starmath("x over norm_2", "\\frac{x}{\\operatorname{norm}_{2}}");
}

// The core counts one dot at either end to the number, and its exponent.
void verify_a_dot_at_the_end_of_a_number() {
  starmath(".5e-2 over 3", "\\frac{.5e-2}{3}");
  starmath("x^.5e-2", "x^{.5e-2}");
  starmath("1 over 2.", "\\frac{1}{2.}");
  starmath("1.e2 over 3", "\\frac{1.e2}{3}");
  starmath("1.2.3 over 4", "1.2\\frac{.3}{4}");
  starmath("1, over 3", "1\\frac{,}{3}");
  starmath("size .5e-2 x", "x");
  starmath("size 12. x", "x");
  starmath("color rgb 255,0,0 1 + 2", "1+2");
  starmath("color rgba 255,0,0,128 5", "5");
  starmath("color rgb 255, 0, 0 5", "5");
  starmath("sin bold nitalic {x+y}", "\\sin \\boldsymbol{(x+y)}");
  starmath("sin bold color red {x+y}", "\\sin \\boldsymbol{(x+y)}");
  starmath("sin bold alignc {x+y}", "\\sin \\boldsymbol{(x+y)}");
  starmath("sin bold nospace {x+y}", "\\sin \\boldsymbol{(x+y)}");
}

// A sign takes the operand after it, scripts and all, so it never stands for
// the whole operand of what comes before.
void verify_a_sign_takes_its_operand() {
  starmath("10^-3", "10^{-3}");
  starmath("e^-x", "e^{-x}");
  starmath("x ^ +1", "x^{+1}");
  starmath("x ^ +-1", "x^{\\pm 1}");
  starmath("x^-2n", "x^{-2}n");
  starmath("a over -b", "\\frac{a}{-b}");
  starmath("-b over c", "\\frac{-b}{c}");
  starmath("a cdot -b over c", "\\frac{a \\cdot -b}{c}");
  starmath("a over neg b", "\\frac{a}{\\neg b}");
  starmath("sqrt -1", "\\sqrt{-1}");
  starmath("abs -x", "\\left|-x\\right|");
  starmath("nroot -3 x", "\\sqrt[-3]{x}");
  starmath("binom -n k", "\\genfrac{}{}{0pt}{}{-n}{k}");
  starmath("fact -n", "-n!");
  starmath("- - a", "--a");
  starmath("int from -infinity to infinity x", "\\int_{- \\infty}^{\\infty}x");
  // A sign at the end of a group has no operand, and one behind an operand
  // stands between two.
  starmath("M^{+} N^-", "M^{+}N^{-}");
  starmath("a - b", "a-b");
}

// The operand of "from" and "to" reaches over a relation.
void verify_limits_hold_relations() {
  starmath("sum from i=1 to n a_i", "\\sum_{i=1}^{n}a_{i}");
  starmath("lim from x toward 0 sin x over x",
           "\\lim_{x \\rightarrow 0}\\sin \\frac{x}{x}");
  starmath("sum from i=1 to n x_i over 2", "\\frac{\\sum_{i=1}^{n}x_{i}}{2}");
  starmath("sum_i^n x", "\\sum_{i}^{n}x");
  starmath("sum csub a _ b x", "\\underset{a}{\\sum}_{b}x");
  starmath("oper %theta from a to b x", "\\overset{b}{\\underset{a}{\\theta}}x");
  starmath("oper {a + b} from 0 x", "\\underset{0}{a+b}x");
  starmath("evaluate {x^2} from 0 to 1", "\\left.x^{2}\\right|_{0}^{1}");
  starmath("max from {x in A} f(x)", "\\max_{x \\in A} f(x)");
}

// The core gives a function no operand: what follows it binds as if it stood
// alone. Only a group behind the name is set in parentheses.
void verify_a_function_is_only_its_name() {
  starmath("sin 2 x", "\\sin 2x");
  starmath("sin x over 2", "\\sin \\frac{x}{2}");
  starmath("sin {x} over 2", "\\sin \\frac{x}{2}");
  starmath("sin {x} ^ 2", "\\sin x^{2}");
  starmath("1 over sin x", "\\frac{1}{\\sin}x");
  starmath("v_max t", "v_{\\max}t");
  starmath("v_norm t", "v_{norm}t");
  starmath("v_max2 t", "v_{\\max 2}t");
  starmath("max\\{a,b\\}", "\\max\\{a,b\\}");
  starmath("exp\\[−x\\]", "\\exp[-x]");
  starmath("sin [x]", "\\sin[x]");
  starmath("sin left [ x right ]", "\\sin\\left[x\\right]");
  starmath("sin * cos", "\\sin \\ast \\cos");
  starmath("sin <= 1", "\\sin \\leq 1");
  starmath("sin , cos", "\\sin ,\\cos");
  starmath("a = 2 cdot sin {x}", "a=2 \\cdot \\sin(x)");
  starmath("arcosh x", "\\operatorname{arcosh} x");
  starmath("func {f} {x}", "\\operatorname{f}(x)");
  starmath("func {log rsub {2}} {x}", "\\log_{2}(x)");
  starmath("func \"^\" x", "\\text{\\textasciicircum} x");
  starmath("func f_1 (x)", "\\operatorname{f}_{1}(x)");
}

void verify_scripts_have_a_base_of_their_own() {
  starmath("{x} ^ {2} '", "{x^{2}}'");
  starmath("x'^2", "x^{\\prime2}");
  starmath("{x'}^2", "{x'}^{2}");
  starmath("f'_0", "f'_{0}");
  starmath("x₁₂", "x_{12}");
  starmath("10²³", "10^{23}");
  starmath("90°²", "90^{\\circ 2}");
  starmath("{T} ^ {i} {} _ {j}", "T^{i}{}_{j}");
  starmath("{T} ^ {i} {} ^ {j}", "T^{i}{}^{j}");
  starmath("{} ^ {2}", "{}^{2}");
  starmath("x ^ a ^ b", "{x^{a}}^{b}");
  starmath("x _ a _ b", "{x_{a}}_{b}");
  starmath("sin^2^3 x", "{\\sin^{2}}^{3} x");
  starmath("sum from {i=1} from {j=1} x", "\\underset{j=1}{\\sum_{i=1}}x");
  starmath("{{a} ^ {b}} ^ {c}", "{a^{b}}^{c}");
  starmath("{{a} rsub {b}} ^ {c}", "a_{b}^{c}");
  starmath("%alpha csub a _ b", "\\underset{a}{\\alpha}_{b}");
  starmath("A rightarrow csup {f} B", "A\\overset{f}{\\rightarrow}B");
  starmath("x = csup {k} y", "x\\overset{k}{=}y");
  starmath("{a + b}^2", "{a+b}^{2}");
  starmath("{matrix {a # b}} ^ T", "{\\begin{matrix}a&b\\end{matrix}}^{T}");
  starmath("{int {x dx}} ^ 2", "{\\int xdx}^{2}");
  // Digits and letters side by side are one script, with a space they are not.
  starmath("x_2n", "x_{2n}");
  starmath("x_2 n", "x_{2}n");
  starmath("x_n+1", "x_{n}+1");
  starmath("A^*", "A^{\\ast}");
}

void verify_rows_and_degrees_keep_their_brackets() {
  starmath("a newline [0, 1]", "\\begin{aligned}a\\\\{}[0,1]\\end{aligned}");
  starmath("stack { x # [y] }", "\\begin{aligned}x\\\\{}[y]\\end{aligned}");
  starmath("matrix {\\[1\\] # 0 ## \\[0\\] # 1}",
           "\\begin{matrix}{}[1]&0\\\\{}[0]&1\\end{matrix}");
  starmath("stack { a # \"*\" }", "\\begin{aligned}a\\\\{}*\\end{aligned}");
  starmath("nroot {nroot 3 2} x", "\\sqrt[{\\sqrt[3]{2}}]{x}");
  starmath("nroot {[n]} x", "\\sqrt[{[n]}]{x}");
  starmath("nroot {{a over b}^2} x", "\\sqrt[{{\\frac{a}{b}}^{2}}]{x}");
  // The cell marks of a matrix would end the cell the root itself stands in.
  starmath("nroot {matrix {a # b}} x",
           "\\sqrt[{{\\begin{matrix}a&b\\end{matrix}}}]{x}");
  starmath("nroot {} x", "\\sqrt{x}");
}

void verify_brackets() {
  starmath("(0, 1]", "(0,1]");
  starmath("[0, 1)", "[0,1)");
  starmath("]0, 1[", "]0,1[");
  starmath("(a over b)", "(\\frac{a}{b})");
  starmath("(a + b) over c", "\\frac{(a+b)}{c}");
  starmath("langle a mline b rangle", "\\langle a|b \\rangle");
  starmath("lline x rline ldline y rdline", "|x|\\|y\\|");
  starmath("lceil x rceil lfloor y rfloor",
           "\\lceil x \\rceil \\lfloor y \\rfloor");
  starmath("ldbracket x rdbracket lbrace y rbrace", "[\\![x]\\!]\\{y\\}");
  starmath("\\lbrace x \\rbrace", "\\{x\\}");
  starmath("\\langle x \\rangle", "\\langle x \\rangle");
  starmath("\\lceil x \\rceil", "\\lceil x \\rceil");
  starmath("\\lfloor x \\rfloor", "\\lfloor x \\rfloor");
  starmath("\\lline x \\rline", "|x|");
  starmath("left \\( x right \\)", "\\left(x\\right)");
  starmath("left lceil x right rfloor", "\\left\\lceil x\\right\\rfloor");
  starmath("left langle x right rangle", "\\left\\langle x\\right\\rangle");
  starmath("left lline x right rline", "\\left|x\\right|");
  starmath("left none x right rdline", "\\left.x\\right\\|");
  starmath("left ∥ x right ∥", "\\left\\|x\\right\\|");
  // What is no bracket stays in the formula.
  starmath("left a x right b", "\\left.ax\\right.b");
  starmath("left lbrace x in (0, 1] right rbrace",
           "\\left\\{x \\in (0,1]\\right\\}");
  starmath("left ( a newline b right )",
           "\\left(\\begin{aligned}a\\\\b\\end{aligned}\\right)");
  starmath("matrix { [0, 1) # [2, 3) }",
           "\\begin{matrix}{}[0,1)&[2,3)\\end{matrix}");
}

void verify_products_group_their_operands() {
  starmath("{a+b} wideslash {c+d}", "{}^{a+b}/_{c+d}");
  starmath("{a+b} widebslash {c+d}", "{}_{a+b}\\backslash^{c+d}");
  starmath("a over b over c", "\\frac{\\frac{a}{b}}{c}");
  starmath("a over {b over c}", "\\frac{a}{\\frac{b}{c}}");
  starmath("a circ b over c", "a \\circ \\frac{b}{c}");
  starmath("a times b over c + d", "\\frac{a \\times b}{c}+d");
  starmath("a + over b", "a+\\frac{}{b}");
  starmath("{a mline b} over c", "\\frac{a|b}{c}");
  starmath("a overbrace b", "\\overbrace{a}^{b}");
  starmath("frac {a} b c", "\\frac{a}{b}c");
  starmath("a1 over b2", "a\\frac{1}{b}2");
  starmath("a boper %theta b over c", "\\frac{a \\theta b}{c}");
}

// How a formula is set is no part of it.
void verify_settings_leave_no_trace() {
  starmath("color hex 00FF00 x", "x");
  starmath("color hex 1F497D {x}", "x");
  starmath("color hex FF0000x", "x");
  starmath("color #FF0000 x", "x");
  starmath("color rgba 1 2 3 4 x", "x");
  starmath("color tan x", "x");
  starmath("{ color } + x", "+x");
  starmath("size +5 x size *1.5 y", "xy");
  starmath("font sans bold x", "\\boldsymbol{x}");
  starmath("alignl {a} over {b}", "\\frac{a}{b}");
  starmath("nospace {a + b}", "a+b");
}

// Characters LaTeX reserves mean themselves, in text and in math.
void verify_reserved_characters_are_escaped() {
  starmath("a\"^\"b", "a\\text{\\textasciicircum}b");
  starmath("\"#$%&_{}\"", "\\#\\$\\%\\&\\_\\{\\}");
  starmath("\"ab #$%&_{}^~\\c\"",
           "\\text{ab \\#\\$\\%\\&\\_\\{\\}\\textasciicircum{}"
           "\\textasciitilde{}\\textbackslash{}c}");
  starmath("$5 # 100%", "\\$5\\#100\\%");
  starmath("a\"~\"b", "a \\sim b");
  starmath("a uoper \"}$ **out** $\" b", "a\\text{\\}\\$ **out** \\$}b");
  starmath("a boper & b", "a\\&b");
  starmath("\\input{x}", "\\backslash inputx");
  starmath("%foo", "\\text{foo}");
  starmath("%foo\xff", "\\text{foo}");
  starmath("\"ab \xff\xc0\x80\xed\xa0\x80 cd\"", "\\text{ab cd}");
  starmath(std::string("a\0b", 3), "ab");
  starmath("\"если x\"", "\\text{если x}");
}

// A name ends where its letters do.
void verify_symbol_names_end_at_a_sign() {
  starmath("%alpha±1", "\\alpha \\pm 1");
  starmath("%alpha−%beta", "\\alpha - \\beta");
  starmath("%pi²", "\\pi^{2}");
  starmath("%theta′", "\\theta'");
}

void verify_the_words_of_the_language() {
  static const std::vector<std::pair<std::string_view, std::string>> kBetween = {
      {"<", "<"}, {">", ">"}, {"<>", " \\neq "}, {"<=", " \\leq "},
      {">=", " \\geq "}, {"<<", " \\ll "}, {">>", " \\gg "},
      {"neq", " \\neq "}, {"lt", "<"}, {"gt", ">"}, {"le", " \\leq "},
      {"ge", " \\geq "}, {"ll", " \\ll "}, {"gg", " \\gg "},
      {"leslant", " \\leqslant "}, {"geslant", " \\geqslant "},
      {"approx", " \\approx "}, {"sim", " \\sim "}, {"simeq", " \\simeq "},
      {"equiv", " \\equiv "}, {"prop", " \\propto "},
      {"parallel", " \\parallel "}, {"ortho", " \\perp "},
      {"divides", " \\mid "}, {"ndivides", " \\nmid "},
      {"toward", " \\rightarrow "}, {"prec", " \\prec "},
      {"succ", " \\succ "}, {"preccurlyeq", " \\preccurlyeq "},
      {"succcurlyeq", " \\succcurlyeq "}, {"precsim", " \\precsim "},
      {"succsim", " \\succsim "}, {"nprec", " \\nprec "},
      {"nsucc", " \\nsucc "}, {"def", " \\triangleq "}, {"transl", "⊷"},
      {"transr", "⊶"}, {"in", " \\in "}, {"notin", " \\notin "},
      {"ni", " \\ni "}, {"owns", " \\ni "}, {"subset", " \\subset "},
      {"subseteq", " \\subseteq "}, {"supset", " \\supset "},
      {"supseteq", " \\supseteq "}, {"nsubset", " \\not\\subset "},
      {"nsubseteq", " \\nsubseteq "}, {"nsupset", " \\not\\supset "},
      {"nsupseteq", " \\nsupseteq "}, {"+-", " \\pm "}, {"-+", " \\mp "},
      {"plusminus", " \\pm "}, {"minusplus", " \\mp "}, {"or", " \\vee "},
      {"|", " \\vee "}, {"union", " \\cup "}, {"oplus", " \\oplus "},
      {"ominus", " \\ominus "}, {"*", " \\ast "}, {"cdot", " \\cdot "},
      {"times", " \\times "}, {"/", "/"}, {"slash", "/"}, {"div", " \\div "},
      {"and", " \\wedge "}, {"&", " \\wedge "}, {"intersection", " \\cap "},
      {"setminus", " \\setminus "}, {"bslash", " \\setminus "},
      {"odot", " \\odot "}, {"odivide", " \\oslash "},
      {"otimes", " \\otimes "}, {"circ", " \\circ "}, {"->", " \\rightarrow "},
      {"<-", " \\leftarrow "}, {"dlarrow", " \\Leftarrow "},
      {"dlrarrow", " \\Leftrightarrow "}, {"drarrow", " \\Rightarrow "},
      {"uparrow", " \\uparrow "}, {"downarrow", " \\downarrow "}};
  for (const auto& [word, latex] : kBetween) {
    starmath("a " + std::string(word) + " b", "a" + latex + "b");
  }
  static const std::vector<std::pair<std::string_view, std::string_view>> kOver = {
      {"acute", "\\acute"}, {"grave", "\\grave"}, {"breve", "\\breve"},
      {"circle", "\\mathring"}, {"dot", "\\dot"}, {"ddot", "\\ddot"},
      {"dddot", "\\dddot"}, {"check", "\\check"}, {"tilde", "\\tilde"},
      {"hat", "\\hat"}, {"bar", "\\bar"}, {"vec", "\\vec"},
      {"leftvec", "\\overleftarrow"}, {"harpoon", "\\overset{\\rightharpoonup}"},
      {"leftharpoon", "\\overset{\\leftharpoonup}"}, {"widetilde", "\\widetilde"},
      {"widevec", "\\overrightarrow"}, {"overline", "\\overline"},
      {"underline", "\\underline"}, {"overstrike", "\\cancel"},
      {"phantom", "\\phantom"}};
  for (const auto& [word, latex] : kOver) {
    starmath(std::string(word) + " x^2 y", std::string(latex) + "{x^{2}}y");
  }
  starmath("%beta %gamma %epsilon %phi %varphi %OMEGA",
           "\\beta \\gamma \\epsilon \\phi \\varphi \\Omega");
  starmath("%infinite %element %and %or %perthousand",
           "\\infty \\in \\wedge \\vee ‰");
  starmath("sum x prod x coprod x int x iint x iiint x",
           "\\sum x\\prod x\\coprod x\\int x\\iint x\\iiint x");
  starmath("lint x llint x lllint x liminf x limsup x",
           "\\oint x\\oiint x\\oiiint x\\liminf x\\limsup x");
  starmath("exists x notexists y forall z", "\\exists x \\nexists y \\forall z");
  starmath("setN setZ setQ setR setC",
           "\\mathbb{N} \\mathbb{Z} \\mathbb{Q} \\mathbb{R} \\mathbb{C}");
  starmath("dotslow dotsaxis dotsvert dotsdown dotsup dotsdiag",
           "\\ldots \\cdots \\vdots \\ddots ⋰⋰");
  starmath("hbar lambdabar Re Im wp aleph emptyset partial nabla",
           "\\hbar ƛ \\Re \\Im \\wp \\aleph \\emptyset \\partial \\nabla");
  starmath("f sub 2 sup 3", "f_{2}^{3}");
  starmath("SUM FROM 1 TO 2 X", "\\sum_{1}^{2}X");
}

// The commands the core writes when it imports the equations of Word.
void verify_the_commands_of_a_word_import() {
  starmath("{10} ^ {\"-\"3}", "10^{-3}");
  starmath("{a\"+\"b} over {c\"+\"d}", "\\frac{a+b}{c+d}");
  starmath("{a} / {b}", "a/b");
  starmath("left lbrace stack { x\"&\"\"=\"1 # y\"=\"2 } right none",
           "\\left\\{\\begin{aligned}x\\&=1\\\\y=2\\end{aligned}\\right.");
  starmath("int from {\"-\"∞} to {∞} {xdx}", "\\int_{- \\infty}^{\\infty}xdx");
  starmath("sum from <?> to <?> {<?>}", "\\sum_{}^{}");
  starmath("sin {x}", "\\sin(x)");
  starmath("{\"sin\"} ^ {2} {x}", "\\text{sin}^{2}x");
  starmath("lim from {n→∞} {f\\(n\\)}", "\\lim_{n \\rightarrow \\infty}f(n)");
  starmath("\"max\" csub {x} {f\\(x\\)}", "\\underset{x}{\\text{max}}f(x)");
  starmath("{a\"+\"b} underbrace <?>", "\\underbrace{a+b}");
  starmath("{ab} csup {→}", "\\overset{\\rightarrow}{ab}");
  starmath("A csub {b}", "\\underset{b}{A}");
  starmath("{X} lsub {a} lsup {b}", "{}_{a}^{b}X");
  starmath("nroot <?> {x}", "\\sqrt{x}");
  starmath("<?> ^ {2}", "{}^{2}");
  starmath("{v} rsub {max} t", "v_{\\max}t");
  starmath("bold nitalic {v} bold ital {w}", "\\boldsymbol{v}\\boldsymbol{w}");
  starmath("color red {x} color hex FF0000 {\"a b\"}", "x\\text{a b}");
  starmath("{left ({a} over {b} right )} ^ {2}", "\\left(\\frac{a}{b}\\right)^{2}");
  starmath("{sqrt {x}} ^ {2}", "{\\sqrt{x}}^{2}");
  starmath("⌈a right )", "\\lceil a)");
  starmath("\"where \\\"x\\\" is\"", "\\text{where \"x\" is}");
}

// The core draws raised and lowered digits and primes as characters of their
// own. In LaTeX they need what they are written after as their base.
void verify_script_characters_stay_with_their_base() {
  starmath("x² over y", "\\frac{x^{2}}{y}");
  starmath("x² over y²", "\\frac{x^{2}}{y^{2}}");
  starmath("1 over x²", "\\frac{1}{x^{2}}");
  starmath("1 over x \"²\"", "\\frac{1}{x^{2}}");
  starmath("x₁ over x₂", "\\frac{x_{1}}{x_{2}}");
  starmath("f' over g'", "\\frac{f'}{g'}");
  starmath("x '' over y", "\\frac{x''}{y}");
  starmath("90° over 2", "\\frac{90^{\\circ}}{2}");
  starmath("a cdot x² over y", "\\frac{a \\cdot x^{2}}{y}");
  starmath("sin² over y", "\\frac{\\sin^{2}}{y}");
  starmath("binom a² b", "\\genfrac{}{}{0pt}{}{a^{2}}{b}");
  starmath("frac a² b", "\\frac{a^{2}}{b}");
  starmath("nroot x² y", "\\sqrt[x^{2}]{y}");
  starmath("x² overbrace n", "\\overbrace{x^{2}}^{n}");
  starmath("x² wideslash y", "{}^{x^{2}}/_{y}");
  starmath("a boper + x² over y", "\\frac{a+x^{2}}{y}");
  starmath("evaluate x² from 0 to 1", "\\left.x^{2}\\right|_{0}^{1}");
  starmath("sum from i₀ to n² x", "\\sum_{i_{0}}^{n^{2}}x");
  // The core ends the operand of these before the character, which then
  // belongs to all of what is drawn.
  starmath("abs x²", "\\left|x\\right|^{2}");
  starmath("sqrt x²", "{\\sqrt{x}}^{2}");
  starmath("nroot 3 x²", "{\\sqrt[3]{x}}^{2}");
  starmath("bar x'", "\\bar{x}'");
  starmath("fact n²", "{n!}^{2}");
  starmath("e^f'", "{e^{f}}'");
  starmath("-b²", "-b^{2}");
  starmath("sum x²", "\\sum x^{2}");
  // In a script the digits go with the letters they touch.
  starmath("e ^ x²", "e^{x^{2}}");
  starmath("a _ x₁", "a_{x_{1}}");
  starmath("e^x²y", "e^{x^{2}y}");
  starmath("e^x ²", "{e^{x}}^{2}");
}

void verify_scripts_reach_all_of_their_base() {
  starmath("{a + b}²", "{a+b}^{2}");
  starmath("{a + b}'", "{a+b}'");
  starmath("{a over b}²", "{\\frac{a}{b}}^{2}");
  starmath("{int {x dx}}²", "{\\int xdx}^{2}");
  starmath("{matrix {a # b ## c # d}}²",
           "{\\begin{matrix}a&b\\\\c&d\\end{matrix}}^{2}");
  starmath("{matrix {a # b ## c # d}}'",
           "{\\begin{matrix}a&b\\\\c&d\\end{matrix}}'");
  starmath("\"a+b\"²", "{a+b}^{2}");
  starmath("{x over y} {²}", "{\\frac{x}{y}}^{2}");
  starmath("a + {x over y} {²}", "a+{\\frac{x}{y}}^{2}");
  starmath("{a b}²", "ab^{2}");
  starmath("x' lsub 1 ^ 2", "{}_{1}x^{\\prime2}");
  starmath("x' csup a ^ 2", "\\overset{a}{x'}^{2}");
  starmath("- x' ^ 2 + y", "-x^{\\prime2}+y");
  starmath("x²^3", "{x^{2}}^{3}");
  starmath("x²'", "{x^{2}}'");
  starmath("x_1 ' + y₁", "x_{1}'+y_{1}");
  starmath("{² + x} ^ 2", "{{}^{2}+x}^{2}");
  // The brace goes behind the space sign, which is a backslash and a space.
  starmath("~α' \"²+\"", "\\ {\\alpha'}^{2}+");
  // The primes of one term are not those of the whole text.
  starmath("\"a+x'\" ^ 2", "{a+x'}^{2}");
  starmath("\"a+b'\" ' ^ 2", "{a+b'}^{\\prime2}");
}

// A script that stands alone goes on what is before it, together with the
// ones that follow it there.
void verify_scripts_alone_join_the_ones_after_them() {
  starmath("x^2 {₁ \"²a\"}", "{x^{2}}_{1}^{2}a");
  starmath("x' {₁ \"²+\"}", "{x'}_{1}^{2}+");
  starmath("x^2 {₁ \"'a\"}", "{x^{2}}_{1}'a");
  starmath("x^2 {₁ oper ³ y}", "{x^{2}}_{1}^{3} y");
  starmath("x_1 {² \"₁a\"}", "{x_{1}}^{2}_{1}a");
  starmath("y {₁ \"²a\"}", "y_{1}^{2}a");
  starmath("{² ^ 2} _ 1", "{{}^{2}{}^{2}}_{1}");
}

// The core reads a raised digit after a number as one of its digits. After a
// letter it is a sign of its own.
void verify_a_number_is_one_base() {
  starmath("10²^3", "{10^{2}}^{3}");
  starmath("10²'", "{10^{2}}'");
  starmath("10² lsub a", "{}_{a}10^{2}");
  starmath("10² csup a", "\\overset{a}{10^{2}}");
  starmath("10.5²'", "{10.5^{2}}'");
  starmath("b + 3.14² csup a", "b+\\overset{a}{3.14^{2}}");
  starmath("ab² csup c", "a\\overset{c}{b^{2}}");
  starmath("ρgh²", "\\rho gh^{2}");
}

// TeX drops the braces around a lone accent, which would leave two scripts of
// one kind on it.
void verify_an_accent_keeps_its_scripts() {
  starmath("{hat x}^2 '", "{\\hat{x}^{2}{}}'");
  starmath("bar x² ^ 3", "{\\bar{x}^{2}{}}^{3}");
  starmath("{hat x}_1 _2", "{\\hat{x}_{1}{}}_{2}");
  starmath("a + {circle x}^2 ' ^ 3", "a+{\\mathring{x}^{2}{}}^{\\prime3}");
  starmath("{hat {x^2}}^2 _1 ^3", "{\\hat{x^{2}}_{1}^{2}{}}^{3}");
  starmath("{hat x}_1 ' _ 2 ^ 3", "{\\hat{x}_{1}'{}}_{2}^{3}");
  // Braces hold these.
  starmath("{hat x}_1 ^2", "\\hat{x}_{1}^{2}");
  starmath("{{hat x}^2 + 1} ^ 3", "{\\hat{x}^{2}+1}^{3}");
  starmath("{{hat x}^2 y^2} '", "{\\hat{x}^{2}y^{2}}'");
  starmath("{{hat x}^2 \\}^2} '", "{\\hat{x}^{2}\\}^{2}}'");
  starmath("{hat \\}}^2 '", "{\\hat{\\}}^{2}{}}'");
  starmath("{overline x}^2 '", "{\\overline{x}^{2}}'");
}

// Primes share the superscript of their base only where nothing parts the two.
void verify_primes_stay_on_their_base() {
  starmath("x_1 ' ^ 3", "x_{1}^{\\prime3}");
  starmath("x_1 ' _ 2 ^ 3", "{x_{1}'}_{2}^{3}");
  starmath("x {₁' _ 2 ^ 3}", "x_{1}'{}_{2}^{3}");
  starmath("x {₁' ^ 3}", "x_{1}^{\\prime3}");
  starmath("x' lsub a ^ 2", "{}_{a}x^{\\prime2}");
  starmath("x' lsub a lsub b ^ 2", "{}_{b}{{}_{a}x'}^{2}");
  // A space beside them is nothing to the script.
  starmath("x ^ \"' \"", "x^{\\prime}");
  starmath("x ^ {' \" \"}", "x^{\\prime}");
  starmath("oper <?> \"²a\"", "{}^{2}a");
}

// Braces draw nothing, so the brackets show what the function holds.
void verify_a_function_holds_the_group_after_it() {
  starmath("sin {x+y} = 1", "\\sin(x+y)=1");
  starmath("sin {x+y} + 1", "\\sin(x+y)+1");
  starmath("sin {x+y} cdot 2", "\\sin(x+y) \\cdot 2");
  starmath("cos {a+b} - cos {a-b}", "\\cos(a+b)-\\cos(a-b)");
  starmath("ln {x-1} + {1} over {2}", "\\ln(x-1)+\\frac{1}{2}");
  starmath("exp {-x} + 1", "\\exp(-x)+1");
  starmath("func f {x + y} = 0", "\\operatorname{f}(x+y)=0");
  starmath("sin^2 {x+y}", "\\sin^{2}(x+y)");
  starmath("sin² {x+y}", "\\sin^{2}(x+y)");
  starmath("log_2 {a+b} = 1", "\\log_{2}(a+b)=1");
  starmath("sin {(x)} = 0", "\\sin(x)=0");
  // The group is only a part of the operand where a fraction goes on with it.
  starmath("sin {x} over 2", "\\sin \\frac{x}{2}");
  // One item with scripts shows its end, and several need the brackets.
  starmath("sin {x + y} ^ 2", "\\sin(x+y)^{2}");
  starmath("sin {x + y} ²", "\\sin(x+y)^{2}");
  starmath("sin {10} ^ 2", "\\sin 10^{2}");
  starmath("sin {x} ²", "\\sin x^{2}");
  starmath("sin {} + 1", "\\sin +1");
  // The brackets of the core's own stay the only ones where they match.
  starmath("sin {[x]}", "\\sin[x]");
  starmath("sin {[x)}", "\\sin([x))");
  // The operator in front ends at the name, and the group is a term after it.
  starmath("int sin {x dx}", "\\int \\sin(xdx)");
  starmath("int from 0 to 1 sin {x+y} dx", "\\int_{0}^{1}\\sin(x+y)dx");
  starmath("sum prod cos^2 {x+y}", "\\sum \\prod \\cos^{2}(x+y)");
  starmath("bold sin {x+y}", "\\boldsymbol{\\sin}(x+y)");
  starmath("1 over sin² {x+y}", "\\frac{1}{\\sin^{2}}(x+y)");
  starmath("sin color red {x+y} dx", "\\sin(x+y)dx");
  starmath("sin nospace {x+y}", "\\sin(x+y)");
  starmath("sin alignc color red {x+y}", "\\sin(x+y)");
  starmath("sin bold {x+y} + 1", "\\sin \\boldsymbol{(x+y)}+1");
  starmath("sin { \" \" } {x+y}", "\\sin(x+y)");
  starmath("sin { \" \" }", "\\sin");
  starmath("{bold sin} {x+y}", "\\boldsymbol{\\sin}(x+y)");
  starmath("{bold sin}^2 {x+y}", "\\boldsymbol{\\sin}^{2}(x+y)");
  starmath("bold x {x+y}", "\\boldsymbol{x}x+y");
  starmath("evaluate sin {x+y}", "\\left.\\sin\\right|(x+y)");
  starmath("binom a sin {x+y}", "\\genfrac{}{}{0pt}{}{a}{\\sin}(x+y)");
  // Here the group is the operand of something else.
  starmath("x^-sin {y+z}", "x^{-\\sin}y+z");
  starmath("int from sin {x+y} dx", "\\int_{\\sin}x+ydx");
  starmath("a overbrace sin {x+y}", "\\overbrace{a}^{\\sin}x+y");
  starmath("nroot sin {x+y}", "\\sqrt[\\sin]{x+y}");
}

void verify_scripts_leave_the_function_its_group() {
  starmath("sin {²}", "\\sin^{2}");
  starmath("sin {'}", "\\sin'");
  starmath("sin {²} {x+y}", "\\sin^{2}(x+y)");
  starmath("sin {² a} {x+y}", "\\sin^{2}ax+y");
  starmath("sin { } {x+y}", "\\sin(x+y)");
  starmath("- sin ² _ 1 {x + y}", "-\\sin^{2}_{1}(x+y)");
  starmath("- sin ' ^ 2 {x + y}", "-\\sin^{\\prime2}(x+y)");
  starmath("- func f ² _ 1 {x + y}", "-\\operatorname{f}^{2}_{1}(x+y)");
  starmath("sin csub a {x + y}", "\\underset{a}{\\sin}(x+y)");
}

void verify_limits_end_where_the_core_ends_them() {
  starmath("evaluate {F(x)} from {a} to {b} = F(b) - F(a)",
           "\\left.F(x)\\right|_{a}^{b}=F(b)-F(a)");
  starmath("evaluate {x^2} from 0 to 1 + 3", "\\left.x^{2}\\right|_{0}^{1}+3");
  starmath("evaluate x from -1 to 1", "\\left.x\\right|_{-1}^{1}");
  starmath("sum from i=1 to prod from j=1 to n j x",
           "\\sum_{i=1}^{\\prod_{j=1}^{n}j}x");
  starmath("int from 0 to lim from {n} n f", "\\int_{0}^{\\lim_{n}n}f");
  starmath("sum from evaluate x from 0 to 1 to n y",
           "\\sum_{\\left.x\\right|_{0}^{1}}^{n}y");
}

// The core gives a script after the limits to the line with them.
void verify_scripts_after_the_limits_of_a_line() {
  starmath("evaluate {F(x)} from {a} to {b} ^ 2", "{\\left.F(x)\\right|_{a}^{b}}^{2}");
  starmath("evaluate {F(x)} from a to b_1", "{\\left.F(x)\\right|_{a}^{b}}_{1}");
  starmath("evaluate x from 0 to 1 _ 2", "{\\left.x\\right|_{0}^{1}}_{2}");
  starmath("evaluate x^2 from a^2", "{\\left.x^{2}\\right|_{a}}^{2}");
  starmath("evaluate x to b _ 2", "{\\left.x\\right|^{b}}_{2}");
  starmath("evaluate x from a ²", "{\\left.x\\right|_{a}}^{2}");
  starmath("evaluate x from 0 csup 2", "\\overset{2}{\\left.x\\right|_{0}}");
  starmath("evaluate x from 0 from 1", "{\\left.x\\right|_{0}}_{1}");
  starmath("sum from evaluate x from a_0 to n y",
           "\\sum_{{\\left.x\\right|_{a}}_{0}}^{n}y");
  // It has no reading for a limit after such a script, which shows that the
  // scripts are those of the limits.
  starmath("evaluate x from a_0 to a_1", "\\left.x\\right|_{a_{0}}^{a_{1}}");
  starmath("evaluate x^2 from a^2 to b^2", "\\left.x^{2}\\right|_{a^{2}}^{b^{2}}");
  starmath("evaluate x from a' to b'", "\\left.x\\right|_{a'}^{b'}");
  starmath("evaluate x from a ² to b ²", "\\left.x\\right|_{a^{2}}^{b^{2}}");
  starmath("evaluate x from 2a_-1 to b", "\\left.x\\right|_{2a_{-1}}^{b}");
  starmath("evaluate x to b_2i from a", "\\left.x\\right|_{a}^{b_{2i}}");
  starmath("evaluate x from a_{n+1} to b", "\\left.x\\right|_{a_{n+1}}^{b}");
  starmath("evaluate x from a_bold sqrt n to b",
           "\\left.x\\right|_{a_{\\boldsymbol{\\sqrt{n}}}}^{b}");
  starmath("evaluate x from a_(n+1) to b", "\\left.x\\right|_{a_{(n+1)}}^{b}");
  starmath("evaluate x from a_left ( n right ) to b",
           "\\left.x\\right|_{a_{\\left(n\\right)}}^{b}");
  starmath("evaluate x from a_color red 0 to b", "\\left.x\\right|_{a_{0}}^{b}");
  starmath("evaluate x from a_nroot 3 n to b", "\\left.x\\right|_{a_{\\sqrt[3]{n}}}^{b}");
  starmath("evaluate x from a_2max to b", "\\left.x\\right|_{a_{2\\max}}^{b}");
  starmath("evaluate x from a_(n+1)", "{\\left.x\\right|_{a}}_{(n+1)}");
  // A limit after the script is that of the sum when it has none yet, as the
  // core reads it, and of the line when one more follows or the sum has both.
  starmath("sum from evaluate x from a_0 to n y",
           "\\sum_{{\\left.x\\right|_{a}}_{0}}^{n}y");
  starmath("sum from evaluate x from a_0 to a_1 to n y",
           "\\sum_{\\left.x\\right|_{a_{0}}^{a_{1}}}^{n}y");
  starmath("sum from evaluate x from a to b_1 to n y",
           "\\sum_{{\\left.x\\right|_{a}^{b}}_{1}}^{n}y");
  starmath("sum to k from evaluate x from a_0 to a_1 y",
           "\\sum_{\\left.x\\right|_{a_{0}}^{a_{1}}}^{k}y");
  // The lines around it take the limits that follow, one after the other.
  starmath("evaluate evaluate x from a_1 to b", "\\left.{\\left.x\\right|_{a}}_{1}\\right|^{b}");
  starmath("evaluate evaluate y from 0 to evaluate x from a_1 to n from m",
           "\\left.{\\left.y\\right|_{0}^{\\left.x\\right|_{a}}}_{1}\\right|_{m}^{n}");
  starmath("evaluate evaluate y from 0 to nospace evaluate x from a_1 to n",
           "\\left.{\\left.y\\right|_{0}^{\\left.x\\right|_{a}}}_{1}\\right|^{n}");
  starmath("evaluate evaluate evaluate x from a_1 to b_2 from d to c",
           "\\left.{\\left.{\\left.x\\right|_{a}}_{1}\\right|^{b}}_{2}\\right|_{d}^{c}");
  starmath("evaluate evaluate evaluate x from a_1 to nospace evaluate y from b_2 to n",
           "\\left.{\\left.{\\left.x\\right|_{a}}_{1}\\right|^{\\left.y\\right|_{b}}}_{2}\\right|^{n}");
  starmath("evaluate evaluate x from d to a_evaluate z from b^2 to c",
           "\\left.{\\left.x\\right|_{d}^{a}}_{\\left.z\\right|_{b}}^{2}\\right|^{c}");
  starmath("evaluate x from hat evaluate y from a_1 to n",
           "\\left.x\\right|_{\\hat{{\\left.y\\right|_{a}}_{1}}}^{n}");
  // Where none of them has the place, the script is that of the limit.
  starmath("evaluate x from 0 to b_1 to n", "{\\left.x\\right|_{0}^{b_{1}}}^{n}");
  starmath("evaluate sum from 0 to evaluate x from a_1 to n",
           "\\left.\\sum_{0}^{\\left.x\\right|_{a_{1}}^{n}}\\right|");
  starmath("evaluate evaluate evaluate x from a_1 to b to c",
           "\\left.\\left.\\left.x\\right|_{a_{1}}^{b}\\right|^{c}\\right|");
  starmath("evaluate evaluate x from a_1 to b_sqrt n from m",
           "\\left.\\left.x\\right|_{a_{1}}^{b_{\\sqrt{n}}}\\right|_{m}");
  starmath("evaluate x from hat evaluate y to a_1 from n",
           "\\left.x\\right|_{\\hat{\\left.y\\right|_{n}^{a_{1}}}}");
  starmath("evaluate x from 0 to hat evaluate y to a_1 from n",
           "\\left.x\\right|_{0}^{\\hat{\\left.y\\right|_{n}^{a_{1}}}}");
  // Nothing waits for a limit in brackets.
  starmath("sum from (a from b) to c y", "\\sum_{(\\underset{b}{a})}^{c}y");
  starmath("sum from left ( a from b right ) to c y",
           "\\sum_{\\left(\\underset{b}{a}\\right)}^{c}y");
  // What was read to find the limit counts where it stands.
  starmath("sum from evaluate x from a_0 to sqrt n^2 y",
           "\\sum_{{\\left.x\\right|_{a}}_{0}}^{\\sqrt{n^{2}}}y");
  starmath("sum from evaluate x from a_1 to 2a^2 y",
           "\\sum_{{\\left.x\\right|_{a}}_{1}}^{2}a^{2}y");
  starmath("sum from evaluate x from a_1 to * b y",
           "\\sum_{{\\left.x\\right|_{a}}_{1}}^{\\ast b}y");
}

void verify_settings_take_only_their_numbers() {
  starmath("size 10%alpha", "\\alpha");
  starmath("size +1%alpha", "\\alpha");
  starmath("color hex FF0000%alpha", "\\alpha");
  starmath("color rgb 1 2 3%alpha", "\\alpha");
  starmath("hex 10%alpha", "10 \\alpha");
  starmath("color hex 00ff00 x", "x");
  starmath("color #1f497d x", "x");
  starmath("size 12A", "A");
  starmath("size 12ABCD", "ABCD");
  starmath("size -A", "-A");
  starmath("size 12,5 x", "x");
  starmath("size 12. x", "x");
  starmath("size 12, y", ",y");
  starmath("size 12ABS x", "\\left|x\\right|");
  starmath("size 12COS x", "\\cos x");
  starmath("color rgb 1 2 3A", "A");
  starmath("color rgb 1, 2, 3 x", "x");
  starmath("color dvip tan x", "x");
  // What touches a number is still a word of the language.
  starmath("color hex FF00FFsin x", "\\sin x");
  starmath("color hex aabbccsqrt x", "\\sqrt{x}");
  starmath("color hex FF00FFover b", "\\frac{}{b}");
  starmath("hex FFsqrt x", "FF\\sqrt{x}");
  starmath("size 12sqrt x", "\\sqrt{x}");
  // The exponent is a part of the number.
  starmath("size 12e5 x", "x");
  starmath("size 12.3e+4 over 2", "\\frac{}{2}");
  starmath("color rgb 1e2 3 4 x", "x");
  starmath("size 12 . x", ".x");
  starmath("font sans x font y", "xy");
  // Small letters are digits only as the six of a colour.
  starmath("hex abcdef", "\\text{hex}abcdef");
  starmath("color hex abcdefa x", "ax");
  starmath("color hex aabbcccos x", "\\cos x");
  starmath("color hex aabbccfrac 1 2", "\\frac{1}{2}");
  // The core reports an error where the capitals are no number, so the colour
  // is six digits.
  starmath("color hex FF00FFCOS x", "\\cos x");
  starmath("color hex FF00FFABS x", "\\left|x\\right|");
  starmath("color hex 12COS x", "\\cos x");
  // Where they are one, it reads all of them and nothing else.
  starmath("color hex FF00FFA", "");
  starmath("color hex FF00FFA x", "x");
  starmath("color hex 00ff00a", "ff00a");
  starmath("color hex abcde", "abcde");
  starmath("color hex FFFab x", "abx");
  starmath("color #00ff00a", "ff00a");
  starmath("color hex 00ff00cos x", "ff00\\cos x");
  // Without a colour the capitals are what the formula shows.
  starmath("hex FFA + 1", "FFA+1");
  starmath("hex 1E5cos x", "1E5\\cos x");
  starmath("hex FFSIN x", "FFSINx");
  // A mark that parts cells is none of a colour.
  starmath("matrix {color hex FF0000 # ABsin}", "\\begin{matrix}&ABsin\\end{matrix}");
  starmath("matrix {color #FF0000 a # ABsin}", "\\begin{matrix}a&ABsin\\end{matrix}");
}

// The core reads a number with its exponent as one, as "2e3" and "2e+1" are.
// An "e" in front of a sign is its last letter, any other one a name.
void verify_an_exponent_is_part_of_its_number() {
  starmath("1 over 2e3", "\\frac{1}{2e3}");
  starmath("2e+1 over 3", "\\frac{2e+1}{3}");
  starmath("2E-1 over 2", "\\frac{2E-1}{2}");
  starmath("x ^ 2e+1", "x^{2e+1}");
  starmath("sqrt 2e+1", "\\sqrt{2e+1}");
  starmath("1 over 2e+x", "\\frac{1}{2e}+x");
  starmath("1 over 2.5e-", "\\frac{1}{2.5e}-");
  starmath("1 over 2e x", "\\frac{1}{2}ex");
  starmath("1 over 2 e+1", "\\frac{1}{2}e+1");
  starmath("2 e + 1 over 3", "2e+\\frac{1}{3}");
  starmath("size 12e+x over 2", "\\frac{+x}{2}");
}

void verify_double_brackets() {
  // Only "right" ends what "left" begins.
  starmath("left ( a ) b right )", "\\left(a)b\\right)");
  starmath("left ldbracket a over b right rdbracket",
           "\\left[\\!\\left[\\frac{a}{b}\\right]\\!\\right]");
  starmath("left ldbracket x right rdbracket ^ 2",
           "\\left[\\!\\left[x\\right]\\!\\right]^{2}");
  starmath("left ldbracket x right )", "\\left[\\!\\left[x\\right.\\right)");
  starmath("left ( x right rdbracket", "\\left(\\left.x\\right]\\!\\right]");
  starmath("\\lrline x \\lrline", "|x|");
  starmath("\\lrdline x \\lrdline", "\\|x\\|");
}

// Every raised and lowered letter there is, also where the core counts it to
// the name in front.
void verify_raised_and_lowered_letters() {
  starmath("xᵃᵇᶜᵈᵉᶠᵍʰⁱʲᵏˡᵐⁿᵒᵖ\U000107a5ʳˢᵗᵘᵛʷˣʸᶻ", "x^{abcdefghijklmnopqrstuvwxyz}");
  starmath("xᴬᴮ\ua7f2ᴰᴱ\ua7f3ᴳᴴᴵᴶᴷᴸᴹᴺᴼᴾ\ua7f4ᴿᵀᵁⱽᵂ", "x^{ABCDEFGHIJKLMNOPQRTUVW}");
  starmath("xₐₑₕᵢⱼₖₗₘₙₒₚᵣₛₜᵤᵥₓ", "x_{aehijklmnoprstuvx}");
  starmath("xᵅᵝᵞᵟᵋᶿᶥᶷᶲᵠᵡ",
           "x^{\\alpha \\beta \\gamma \\delta \\varepsilon \\theta \\iota \\upsilon "
           "\\phi \\varphi \\chi}");
  starmath("xᵦᵧᵨᵩᵪ", "x_{\\beta \\gamma \\rho \\varphi \\chi}");
  starmath("xᶢ + 1ª + 1º", "x^{g}+1^{a}+1^{o}");
  starmath("xₙ₊₁", "x_{n+1}");
  starmath("xᵢ₂", "x_{i2}");
  starmath("Aᵀ²", "A^{T2}");
  starmath("\"Aᵀ\"", "A^{T}");
  starmath("\"mass mᵢ\"", "\\text{mass m}_{i}");
  starmath("\"for α²′\"", "\\text{for } {\\alpha^{2}}'");
  starmath("sinₙ x", "\\sin_{n} x");
  starmath("{x+y}ᵀ", "{x+y}^{T}");
  starmath("e⁻ᵏᵗ over 2", "\\frac{e^{-kt}}{2}");
  // In a script the letters belong to the name they follow there.
  starmath("x_aᵢ b", "x_{a_{i}}b");
  starmath("x_aᵝ b", "x_{a^{\\beta}}b");
  starmath("x_a° b", "x_{a}^{\\circ}b");
  starmath("x_a″ b", "x_{a}''b");
  starmath("x_a⁺ b", "x_{a}^{+}b");
}

// Math has no other spaces, and nothing at all for a mark that draws nothing.
void verify_spaces_and_marks_leave_no_character() {
  starmath("\"5\u202f000\"", "\\text{5 000}");
  starmath("\"a\u2002b\"", "\\text{a b}");
  starmath("\"5\u3000\"", "5");
  starmath("\"\u2003a\"", "\\quad a");
  starmath("5\u202f000", "5000");
  starmath("a\u2060b", "ab");
  starmath("\ufeffx + 1", "x+1");
  starmath("sin\u2061x", "\\sin x");
  starmath("x ^\u2060 2", "x^{2}");
  starmath("x\u00ady\u200e", "xy");
  starmath("a ↔\ufe0f b", "a \\leftrightarrow b");
  starmath("\"a\u2060b\"", "\\text{ab}");
  starmath("\"if\ufeff x\"", "\\text{if x}");
  // A space that keeps a line together does so in text.
  starmath("\"Fig.\u00a05 a\"", "\\text{Fig.\u00a05 a}");
  for (const std::string space : {"\t", "\u00a0", "\u1680", "\u2000", "\u200a", "\u202f",
                                  "\u205f", "\u3000"}) {
    starmath("x" + space + "+" + space + "\"5" + space + "\"", "x+5");
  }
  for (const std::string mark :
       {"\u00ad", "\u200b", "\u200e", "\u200f", "\u202a", "\u202e", "\u2060", "\u2061",
        "\u2064", "\u206f", "\ufe00", "\ufe0f", "\ufeff"}) {
    starmath("x" + mark + "+\"" + mark + "5\"", "x+5");
    starmath("\"for" + mark + " x\"", "\\text{for x}");
  }
}

void verify_quoted_words_of_other_scripts() {
  starmath("\"όπου\"", "\\text{όπου}");
  starmath("\"και\"", "\\text{και}");
  starmath("\"πr\"", "\\pi r");
  starmath("\"αβ\"", "\\alpha \\beta");
  // Some forms of the letters are those of formulas only.
  starmath("\"for ϑϕϖ\"", "\\text{for } \\vartheta \\phi \\varpi");
  starmath("\"ϰϱϵ\"", "\\varkappa \\varrho \\epsilon");
  starmath("\"αβϕ\"", "\\alpha \\beta \\phi");
  starmath("\"ϑς\"", "\\vartheta \\varsigma");
  starmath("\"ϖς\"", "\\varpi \\varsigma");
  starmath("\"ϰς\"", "\\varkappa \\varsigma");
  starmath("\"ϱς\"", "\\varrho \\varsigma");
  starmath("\"ϵς\"", "\\epsilon \\varsigma");
  // An accent makes a word of them all the same.
  starmath("\"ϕύση\"", "\\text{ϕύση}");
  // An apostrophe is one of words where the characters around it are scripts.
  starmath("\"noₙ'\"", "\\text{no}_{n}\\text{'}");
  starmath("\"αϑβ\"", "\\alpha \\vartheta \\beta");
  // Text has no large operators and no arrows.
  starmath("\"sum ∑ of ⋃\"", "\\text{sum } \\sum \\text{ of } \\bigcup");
  starmath("\"→ to\"", "\\rightarrow \\text{ to}");
}

// Text holds letters and the signs of prose. What LaTeX has in math only
// stands between two texts.
void verify_math_signs_leave_text() {
  starmath("\"for x ∈ ℝ\"", "\\text{for x } \\in \\text{ }\\mathbb{R}");
  starmath("\"for all ℏ\"", "\\text{for all } \\hbar");
  starmath("\"a ⟦b⟧ c\"", "\\text{a }[\\![\\text{b}]\\!]\\text{ c}");
  // These characters are what the words "nsubset", "nsupset", "def" and
  // "backepsilon" draw.
  starmath("a ⊄ b", "a \\not\\subset b");
  starmath("a ⊅ b", "a \\not\\supset b");
  starmath("a ≝ b", "a \\triangleq b");
  starmath("a ∍ b", "a \\backepsilon b");
  starmath("a ⟂ b", "a \\perp b");
  starmath("a ≲ b ≳ c", "a \\lesssim b \\gtrsim c");
  starmath("a ≰ b ≱ c", "a \\nleq b \\ngeq c");
  starmath("a ∌ b", "a \\not\\ni b");
  starmath("\"A ⊄ B\"", "\\text{A } \\not\\subset \\text{ B}");
  starmath("\"set ℋ or 𝔸\"", "\\text{set }\\mathcal{H}\\text{ or }\\mathbb{A}");
  // These have no command, and stay characters of the formula.
  starmath("\"a ≔ b\"", "\\text{a }≔\\text{ b}");
  starmath("\"a ⩴ b\"", "\\text{a }⩴\\text{ b}");
  // Digits side by side are one script, and scripts have the text as a base.
  starmath("\"for x₄ ≥ 0\"", "\\text{for x}_{4}\\text{ } \\geq \\text{ 0}");
  starmath("\"ab₄₅⁶\"", "\\text{ab}_{45}^{6}");
  starmath("\"5′ long\"", "\\text{5}'\\text{ long}");
  // The raised digits text has go with the scripts they touch.
  starmath("\"10¹⁰ Hz\"", "\\text{10}^{10}\\text{ Hz}");
  starmath("\"cm⁻¹\"", "\\text{cm}^{-1}");
  starmath("\"for 10²⁰\"", "\\text{for 10}^{20}");
  starmath("\"for x²⁺³\"", "\\text{for x}^{2+3}");
  starmath("\"for x⁽²⁾\"", "\\text{for x}^{(2)}");
  starmath("\"²³⁸U decay\"", "{}^{238}\\text{U decay}");
  starmath("\"SO₄²⁻ ion\"", "\\text{SO}_{4}^{2-}\\text{ ion}");
  starmath("\"10²³ m² at 30°C\"", "\\text{10²³ m² at 30°C}");
  starmath("\"the 5²'s ′\"", "\\text{the 5²'s }'");
  starmath("\"for xₙ\"", "\\text{for x}_{n}");
  starmath("\"a ⟂ b\"", "\\text{a } \\perp \\text{ b}");
  starmath("\"for x ∈ ℝ\" ^ 2",
           "{\\text{for x } \\in \\text{ }\\mathbb{R}}^{2}");
  // Text has the signs of prose and the raised digits of the first codes.
  starmath("\"• 5 µm² … § 5 ±1 °C\"", "\\text{• 5 µm² … § 5 ±1 °C}");
  starmath("\"5\u2009000\u202fkm\u200b long\"", "\\text{5 000 km long}");
  starmath("\"1\u20442 cup\"", "\\text{1\u20442 cup}");
  // A Greek letter outside of a word is a symbol, and so are capitals.
  starmath("\"angle α or β\"", "\\text{angle } \\alpha \\text{ or } \\beta");
  starmath("\"10 kΩ\"", "\\text{10 k} \\Omega");
  starmath("\"όπου α > 0\"", "\\text{όπου } \\alpha \\text{ > 0}");
  starmath("\"ΑΒΓ\"", "ΑΒ \\Gamma");
  starmath("\"Άνω\"", "\\text{Άνω}");
  starmath("\"ως x\"", "\\text{ως x}");
  starmath("\"x ή ς\"", "\\text{x ή } \\varsigma");
}

void verify_characters_and_symbol_names() {
  starmath("a ≤ b ≥ c", "a \\leq b \\geq c");
  starmath("a %tendto b", "a \\rightarrow b");
  starmath("a ⊂ b ⊃ c", "a \\subset b \\supset c");
  starmath("a %strictlylessthan b %strictlygreaterthan c", "a \\ll b \\gg c");
  // Names that are not the core's own have one spelling.
  starmath("MAX MIN NORM", "MAXMINNORM");
  starmath("%zeta %eta %RHO %SIGMA", "\\zeta \\eta Ρ \\Sigma");
  starmath("𝛂𝛃𝛀", "\\boldsymbol{\\alpha}\\boldsymbol{\\beta}\\boldsymbol{\\Omega}");
  // One letter of each alphabet of the block, in its order.
  starmath("𝐀𝐴𝑨𝒜𝓐𝔄𝔸𝕬𝖠𝗔𝘈𝘼𝙰",
           "\\mathbf{A}A\\boldsymbol{A}\\mathcal{A}\\mathcal{A}\\mathfrak{A}"
           "\\mathbb{A}\\mathfrak{A}\\mathsf{A}\\mathsf{A}\\mathsf{A}"
           "\\mathsf{A}\\mathtt{A}");
  starmath("𝐚𝑎𝒂𝒶𝓪𝔞𝕒𝖆𝖺𝗮𝘢𝙖𝚊",
           "\\mathbf{a}a\\boldsymbol{a}a\\boldsymbol{a}\\mathfrak{a}"
           "\\mathbf{a}\\mathfrak{a}\\mathsf{a}\\mathsf{a}\\mathsf{a}"
           "\\mathsf{a}\\mathtt{a}");
  starmath("𝟏𝟙𝟣𝟭𝟷", "\\mathbf{1}\\mathbf{1}\\mathsf{1}\\mathsf{1}\\mathtt{1}");
  starmath("ℯℊℴ", "ego");
}

// What does not follow the grammar still ends, and keeps what it says.
void verify_broken_starmath() {
  starmath("", "");
  starmath("{ a + ", "a+");
  starmath("a } b", "ab");
  starmath("left ( a", "\\left(a\\right.");
  starmath("a over", "\\frac{a}{}");
  starmath("right right a", "a");
  starmath("a boper", "a");
  starmath("stack a", "\\text{stack}a");
  starmath("a # b", "a\\#b");
  std::string deep;
  for (int i = 0; i < 100000; i++) deep += "{ sqrt ";
  require(starmath_to_latex(deep + "x").starts_with("\\sqrt"),
          "a command nested past the limit converts up to it");
  // Fractions past the depth of the converter stand in a row, grouped.
  std::string fraction = "x";
  for (int i = 0; i < 64; i++) fraction = "{1 over " + fraction + "}";
  const std::string row = starmath_to_latex("{a+b} over " + fraction);
  require(row.starts_with("(a+b)/(\\frac{1}{\\frac{1}{"),
          "a fraction in a row keeps its groups: " + row);
  std::string chain = "a";
  for (int i = 0; i < 70; i++) chain += " over b";
  require(starmath_to_latex(chain).ends_with("}{b}/b/b/b/b/b/b"),
          "a chain of fractions goes on in a row");
  // What lies deeper stays as written.
  std::string brackets = "a";
  for (int i = 0; i < 300; i++) brackets = "{ sqrt " + brackets + " }";
  require(starmath_to_latex(brackets).contains("\\text{\\{ sqrt \\{ sqrt "),
          "the part past the limit is its own text");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("office_formula_latex_test", "ok", {
      verify_starmath,
      verify_a_blank_parts_two_operands,
      verify_functions_the_core_does_not_know,
      verify_a_dot_at_the_end_of_a_number,
      verify_a_sign_takes_its_operand,
      verify_limits_hold_relations,
      verify_a_function_is_only_its_name,
      verify_scripts_have_a_base_of_their_own,
      verify_rows_and_degrees_keep_their_brackets,
      verify_brackets,
      verify_products_group_their_operands,
      verify_settings_leave_no_trace,
      verify_reserved_characters_are_escaped,
      verify_symbol_names_end_at_a_sign,
      verify_the_words_of_the_language,
      verify_the_commands_of_a_word_import,
      verify_script_characters_stay_with_their_base,
      verify_scripts_reach_all_of_their_base,
      verify_scripts_alone_join_the_ones_after_them,
      verify_a_number_is_one_base,
      verify_an_accent_keeps_its_scripts,
      verify_primes_stay_on_their_base,
      verify_a_function_holds_the_group_after_it,
      verify_scripts_leave_the_function_its_group,
      verify_limits_end_where_the_core_ends_them,
      verify_scripts_after_the_limits_of_a_line,
      verify_settings_take_only_their_numbers,
      verify_an_exponent_is_part_of_its_number,
      verify_double_brackets,
      verify_raised_and_lowered_letters,
      verify_spaces_and_marks_leave_no_character,
      verify_quoted_words_of_other_scripts,
      verify_math_signs_leave_text,
      verify_characters_and_symbol_names,
      verify_broken_starmath,
  });
}
