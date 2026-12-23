// Whatever a formula object's StarMath command says, the LaTeX made of it
// parses: a small reader of LaTeX math checks the conversion of a table of
// commands and of many generated ones. A long command converts in time that
// grows with its length.

#include <cctype>
#include <cstdint>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "grparse/office_fold/starmath_latex.h"
#include "grparse/office_fold/starmath_tokens.h"
#include "support/check.h"

namespace {

using grparse::office_fold::starmath_to_latex;
using grparse_test::require;

bool letter(char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; }

// Reads LaTeX math the way TeX groups it and keeps the first thing wrong.
class LatexReader {
 public:
  explicit LatexReader(std::string_view latex) : latex_(latex) {}

  std::string problem() {
    check_characters();
    items(End::kFormula, false);
    return problem_;
  }

 private:
  enum class End { kFormula, kBrace, kRight, kEnvironment };

  void fail(const std::string& what) {
    if (problem_.empty()) problem_ = what + " at byte " + std::to_string(at_);
  }
  bool at_end() const { return at_ >= latex_.size(); }
  char next() const { return at_end() ? '\0' : latex_[at_]; }
  bool take(std::string_view text) {
    if (!latex_.substr(at_).starts_with(text)) return false;
    at_ += text.size();
    return true;
  }

  // Valid UTF-8 without control characters.
  void check_characters() {
    for (size_t i = 0; i < latex_.size() && problem_.empty();) {
      const auto lead = static_cast<unsigned char>(latex_[i]);
      const size_t length = lead < 0x80 ? 1 : lead < 0xC2 ? 0 : lead < 0xE0 ? 2
                            : lead < 0xF0 ? 3 : lead < 0xF5 ? 4 : 0;
      if (length == 0 || i + length > latex_.size() || lead < 0x20 || lead == 0x7F) {
        fail("a byte that is no text");
        return;
      }
      uint32_t c = length == 1 ? lead : lead & (0xFFu >> (length + 1));
      for (size_t k = 1; k < length; k++) {
        const auto byte = static_cast<unsigned char>(latex_[i + k]);
        if ((byte & 0xC0) != 0x80) fail("a cut character");
        c = (c << 6) | (byte & 0x3F);
      }
      const bool shortest = length < 3 || c >= (length == 3 ? 0x800u : 0x10000u);
      if (!shortest || (c >= 0xD800 && c < 0xE000) || c > 0x10FFFF ||
          (c >= 0x80 && c < 0xA0)) {
        fail("a character that is none");
      }
      i += length;
    }
  }

  // The items of one group. Only the cells of an environment take "&" and a
  // row break.
  void items(End end, bool cells) {
    bool base = false;    // Whether something stands before a script.
    bool sub = false;     // The scripts the base has.
    bool super = false;
    bool row_start = cells;
    while (problem_.empty()) {
      if (at_end()) {
        if (end != End::kFormula) fail("the source breaks off in a group");
        return;
      }
      const char c = next();
      if (c == ' ') {
        at_++;
        continue;
      }
      if (row_start && (c == '[' || c == '*')) return fail("a row that starts in an argument");
      row_start = false;
      if (c == '}') {
        if (end != End::kBrace) return fail("a brace that closes nothing");
        at_++;
        return;
      }
      if (std::string_view("$#%~").contains(c)) return fail("a reserved character");
      if (c == '&') {
        if (!cells) return fail("a cell mark outside of an environment");
        at_++;
        base = false;
        continue;
      }
      if (c == '^' || c == '_' || c == '\'') {
        if (!base) return fail("a script without a base");
        bool& taken = c == '_' ? sub : super;
        if (taken) return fail("a second script of one kind");
        taken = true;
        if (c == '\'') {
          while (take("'")) continue;
        } else {
          at_++;
          argument("a script");
        }
        continue;
      }
      if (take("\\\\")) {
        if (!cells) return fail("a row break outside of an environment");
        base = false;
        row_start = true;
        continue;
      }
      if (latex_.substr(at_).starts_with("\\right") && !letter(after(6))) {
        if (end != End::kRight) return fail("a right without its left");
        return;
      }
      if (latex_.substr(at_).starts_with("\\middle") && !letter(after(7))) {
        if (end != End::kRight) return fail("a middle outside of left and right");
        at_ += 7;
        delimiter();
        base = false;
        continue;
      }
      if (take("\\end{")) {
        if (end != End::kEnvironment) return fail("an end without its begin");
        return;
      }
      base = true;
      sub = super = false;
      if (c == '{') {
        at_++;
        items(End::kBrace, false);
      } else if (c == '\\') {
        command();
      } else {
        at_++;
      }
    }
  }

  char after(size_t bytes) const {
    return at_ + bytes < latex_.size() ? latex_[at_ + bytes] : '\0';
  }

  void argument(const std::string& of) {
    if (!take("{")) return fail(of + " without its group");
    items(End::kBrace, false);
  }

  void delimiter() {
    static constexpr std::string_view kNames[] = {
        "\\langle", "\\rangle", "\\lceil", "\\rceil", "\\lfloor", "\\rfloor",
        "\\{", "\\}", "\\|", "(", ")", "[", "]", "|", "/", "."};
    for (const std::string_view name : kNames) {
      if (take(name)) {
        if (letter(name.back()) && letter(next())) fail("a delimiter that runs on");
        return;
      }
    }
    fail("no delimiter");
  }

  // Upright text, where only escapes are special.
  void text() {
    if (!take("{")) return fail("a text without its group");
    static constexpr std::string_view kEscapes[] = {
        "\\#", "\\$", "\\%", "\\&", "\\_", "\\{", "\\}", "\\textbackslash{}",
        "\\textasciicircum{}", "\\textasciitilde{}", "\\textasciicircum}"};
    while (problem_.empty()) {
      if (at_end()) return fail("a text that breaks off");
      if (take("}")) return;
      bool escaped = false;
      for (const std::string_view escape : kEscapes) {
        if (!latex_.substr(at_).starts_with(escape)) continue;
        // A closing brace right behind the name is the text's own.
        at_ += escape.size() - (escape.ends_with("m}") ? 1 : 0);
        escaped = true;
        break;
      }
      if (escaped) continue;
      if (std::string_view("\\#$%&_{^~").contains(next())) {
        return fail("a reserved character in text");
      }
      at_++;
    }
  }

  void environment() {
    const size_t close = latex_.find('}', at_);
    if (close == std::string_view::npos) return fail("a begin that breaks off");
    const std::string name(latex_.substr(at_, close - at_));
    if (name != "aligned" && name != "matrix") return fail("the environment " + name);
    at_ = close + 1;
    items(End::kEnvironment, true);
    if (problem_.empty() && !take(name + "}")) fail("an end of another environment");
  }

  void command() {
    // Commands with arguments, by the number of groups that must follow.
    static const std::map<std::string_view, int> kArguments = {
        {"frac", 2}, {"overset", 2}, {"underset", 2}, {"genfrac", 6},
        {"hat", 1}, {"widehat", 1}, {"tilde", 1}, {"widetilde", 1},
        {"bar", 1}, {"vec", 1}, {"dot", 1}, {"ddot", 1}, {"dddot", 1},
        {"acute", 1}, {"grave", 1}, {"breve", 1}, {"check", 1},
        {"mathring", 1}, {"overrightarrow", 1}, {"overleftarrow", 1},
        {"overline", 1}, {"underline", 1}, {"cancel", 1}, {"phantom", 1},
        {"overbrace", 1}, {"underbrace", 1}, {"boldsymbol", 1}, {"mathbb", 1},
        {"mathbf", 1}, {"mathcal", 1}, {"mathfrak", 1}, {"mathsf", 1},
        {"mathtt", 1}, {"mathrm", 1}, {"operatorname", 1}};
    static const std::set<std::string_view> kSymbols = {
        "aleph", "alpha", "angle", "approx", "arccos", "arcsin", "arctan", "arg",
        "ast", "backepsilon", "backslash", "beta", "cap", "cdot", "cdots", "chi",
        "circ", "coprod", "cos", "cosh", "cot", "coth", "csc", "cup", "ddots",
        "deg", "Delta", "delta", "det", "dim", "div", "downarrow", "ell",
        "emptyset", "epsilon", "equiv", "eta", "exists", "exp", "forall", "Gamma",
        "gamma", "gcd", "geq", "geqslant", "gg", "hbar", "hom", "iiint", "iint",
        "Im", "in", "inf", "infty", "int", "iota", "kappa", "ker", "Lambda",
        "lambda", "langle", "lceil", "ldots", "Leftarrow", "leftarrow",
        "leftharpoonup", "Leftrightarrow", "leq", "leqslant", "lfloor", "lg",
        "lim", "liminf", "limsup", "ll", "ln", "log", "max", "mid", "min", "mp",
        "mu", "nabla", "neg", "neq", "nexists", "ni", "nmid", "not", "notin",
        "nprec", "nsubseteq", "nsucc", "nsupseteq", "nu", "odot", "oiiint",
        "oiint", "oint", "Omega", "omega", "ominus", "oplus", "oslash", "otimes",
        "parallel", "partial", "perp", "Phi", "phi", "Pi", "pi", "pm", "Pr",
        "prec", "preccurlyeq", "precsim", "prime", "prod", "propto", "Psi", "psi",
        "rangle", "rceil", "Re", "rfloor", "rho", "Rightarrow", "rightarrow",
        "rightharpoonup", "sec", "setminus", "Sigma", "sigma", "sim", "simeq",
        "sin", "sinh", "subset", "subseteq", "succ", "succcurlyeq", "succsim",
        "sum", "sup", "supset", "supseteq", "surd", "tan", "tanh", "tau", "Theta",
        "theta", "times", "triangleq", "uparrow", "Upsilon", "upsilon",
        "varepsilon", "varphi", "varpi", "varrho", "varsigma", "vartheta",
        "vdots", "vee", "wedge", "wp", "Xi", "xi", "zeta"};
    at_++;
    const size_t begin = at_;
    while (!at_end() && letter(next())) at_++;
    const std::string_view name = latex_.substr(begin, at_ - begin);
    if (name.empty()) {
      if (!std::string_view("{}#$%&_|,! ").contains(next()) || at_end()) {
        return fail("a backslash that escapes nothing");
      }
      at_++;
    } else if (name == "left") {
      delimiter();
      items(End::kRight, false);
      if (problem_.empty() && take("\\right")) delimiter();
    } else if (name == "begin") {
      if (!take("{")) return fail("a begin without its name");
      environment();
    } else if (name == "text") {
      text();
    } else if (name == "sqrt") {
      root();
    } else if (const auto found = kArguments.find(name); found != kArguments.end()) {
      for (int i = 0; i < found->second; i++) {
        // The thickness of a line, the one argument that is no math.
        if (name == "genfrac" && i == 2 && take("{0pt}")) continue;
        argument("the command " + std::string(name));
      }
    } else if (!kSymbols.contains(name)) {
      fail("the command " + std::string(name));
    }
  }

  // The degree ends at the first closing bracket outside of a group. Inside a
  // row its cell marks would end the cell around the root, unless two groups
  // hold them: the root takes the outer one off.
  void root() {
    if (take("[")) {
      int depth = 0;
      size_t end = at_;
      for (; end < latex_.size() && (depth > 0 || latex_[end] != ']'); end++) {
        if (latex_[end] == '\\') {
          end++;
        } else if (latex_[end] == '{') {
          depth++;
        } else if (latex_[end] == '}') {
          depth--;
        } else if (latex_[end] == '&' && depth < 2) {
          return fail("a cell mark in the open degree of a root");
        }
      }
      LatexReader degree(latex_.substr(at_, end - at_));
      const std::string wrong = degree.problem();
      if (!wrong.empty()) return fail("in the degree of a root, " + wrong);
      at_ = end + 1;
    }
    argument("a root");
  }

  std::string_view latex_;
  size_t at_ = 0;
  std::string problem_;
};

void require_parses(const std::string& command) {
  const std::string latex = starmath_to_latex(command);
  const std::string problem = LatexReader(latex).problem();
  require(problem.empty(), problem + " in '" + latex + "' from '" + command + "'");
}

// The reader itself tells what does not parse.
void verify_the_reader_rejects_broken_latex() {
  static const std::vector<std::string> kBroken = {
      "{a", "a}", "a^2", "^{2}", "x^{2}^{3}", "x'^{2}", "x^{2}'", "x_{1}_{2}",
      "a&b", "a\\\\b", "\\left(a", "\\left(a)", "a\\right)", "\\leftax\\right.",
      "\\left\\sim x\\right.", "\\middle|", "\\left(a\\right.b\\right)",
      "\\begin{matrix}a", "\\begin{matrix}a\\end{aligned}",
      "\\begin{aligned}a\\\\[b]\\end{aligned}", "\\sqrt[[n]]{x}", "\\frac{a}b",
      "\\sqrt[{\\begin{matrix}a&b\\end{matrix}}]{x}",
      "\\text{a$b}", "\\text{a{b}}", "\\text{a", "a#b", "a%", "a$b", "\\nosuch",
      "a\\", "\\lbracex", "\xff", "a\xc3", "\xc0\x80", "\xed\xa0\x80",
      "\xf7\xbf\xbf\xbf", std::string("a\0b", 3), "\\operatorname{f^2}"};
  for (const std::string& latex : kBroken) {
    require(!LatexReader(latex).problem().empty(), "'" + latex + "' passes as LaTeX");
  }
  for (const std::string& latex : std::vector<std::string>{
           "", "a_{1}^{2}", "x''_{0}", "{}^{2}a", "\\sqrt[{[n]}]{x}",
           "\\sqrt[{{\\begin{matrix}a&b\\end{matrix}}}]{x}",
           "\\left(\\begin{matrix}a&b\\\\{}[c]\\end{matrix} \\middle| x\\right.",
           "\\text{100\\% \\textasciicircum{} a}", "\\alpha β"}) {
    require(LatexReader(latex).problem().empty(),
            "'" + latex + "' does not pass: " + LatexReader(latex).problem());
  }
}

void verify_a_table_of_commands_parses() {
  static const std::vector<std::string> kCommands = {
      "", " ", "{}", "<?>", "%% only a comment", "\"", "\"\"", "\\", "%", "$", "^",
      "_", "#", "##", "&", "|", "{", "}", "(", ")", "left", "right", "mline",
      "newline", "over", "from", "to", "matrix", "stack {", "matrix { a # b ## c",
      "a boper { b", "a boper } b", "uoper \"}\" x", "a boper \\", "a boper & b",
      "a boper \"&\" b", "a boper # b", "a boper % b", "a boper", "uoper",
      "oper", "func", "func {", "func }", "func \"^\" x", "color", "size",
      "font", "{ color } + x", "\"^\"", "a \"^\" b", "\"a ^\"", "\\^", "\"\\\"\"",
      "%alpha csub a _ b", "%alpha csup a ^ b", "A rightarrow csup {f} ^ 2",
      "{x'}^2", "x'^2", "{x\u2032}^2", "f'_0^2", "{f'_0}^2", "{x} ^ {2} '",
      "x' '", "' x", "{T} ^ {i} {} ^ {j}", "{} ^ {2}", "x ^ '", "x ^ {'} '",
      "sin^2^3 x", "log_2 _3 x", "oper {f^2} to 1 x", "oper {a + b} from 0 to 1 x",
      "10\u00b2\u00b3", "a\u2081\u2082", "90\u00b0\u00b2", "\u00b2", "\u00b2\u2081\u00b2",
      "{matrix {a # b ## c # d}} ^ T", "{int {x dx}} ^ 2", "left \\( x right \\)",
      "left a x right b", "left \"hello\" x right \"world\"", "left + x right -",
      "left ~ x right ~", "left \u2225 x right \u2225", "left langle x right rangle",
      "left . a right |", "left ( a mline b", "left ( a newline b right )",
      "nroot {[n]} x", "nroot {left [ n right ]} x", "nroot {nroot 3 2} x",
      "~\u03b1' \"\u00b2+\"", "~ {a over b} {\u00b2}",
      "nroot {{a over b}^2} x", "stack { nroot {matrix { a # b }} x # y }",
      "nroot {abs {matrix { a # b }}} x", "a newline [0, 1]", "a newline * b",
      "[a] newline b", "stack { x # [y] }", "matrix { a # b ## [c] # d }",
      "x ^ a ^ b", "x lsub a lsub b", "x csub a csub b", "sum from a from b x",
      "{x lsub a} ^ b", "(0, 1]", "]0, 1[", "a ## b", "{a # b}", "matrix {{a # b}}",
      "a\xff" "b", "\"hello \xff world\"", "%foo\xff", "a\xC0\x80" "b",
      "a\xED\xA0\x80" "b", "a\xF7\xBF\xBF\xBF" "b", std::string("a\0b", 3),
      std::string("\"a\0b\"", 5), "\"a\nb\"", "\"ab\tcd\"", "a\x7f\xc2\x85" "b",
      "a uoper \"}$ **out** $\" b", "a uoper \\input b", "\\input{a}"};
  for (const std::string& command : kCommands) require_parses(command);
}

// A small generator with the same sequence everywhere.
class Numbers {
 public:
  explicit Numbers(uint32_t seed) : state_(seed) {}
  uint32_t below(uint32_t limit) {
    state_ = state_ * 1103515245u + 12345u;
    return (state_ >> 16) % limit;
  }

 private:
  uint32_t state_;
};

// Words of the language, each with a syntax the others can break.
const std::vector<std::string>& words() {
  static const std::vector<std::string> kWords = {
      "{", "}", "{", "}", "{", "}", "(", ")", "[", "]", "left", "right", "left (",
      "right )", "left lbrace", "right none", "mline", "#", "##", "newline",
      "matrix {", "stack {", "over", "over", "frac", "wideslash", "widebslash",
      "overbrace", "underbrace", "boper", "uoper", "oper", "func", "sum", "int",
      "lim", "lllint", "from", "to", "^", "_", "^", "_", "lsub", "lsup", "csub",
      "csup", "rsub", "rsup", "sub", "sup", "sqrt", "nroot", "abs", "norm",
      "fact", "neg", "binom", "evaluate", "bold", "ital", "nospace", "alignl",
      "sin", "log", "max", "arcosh", "hat", "vec", "harpoon", "widevec",
      "overstrike", "\"", "\"ab\"", "\"a$b\"", "\"$\"", "\"^\"", "\"}\"", "\"{\"",
      "\"a b\"", "$", "%", "%alpha", "%iBETA", "%foo", "\\", "\\{", "\\)", "\\$",
      "\\langle", "&", "|", "~", "`", "<?>", "<<", "<-", "->", "+-", "-", "+", "*",
      "/", "=", "<", ">", "<=", "in", "transl", "csup def", "1", "1,5", "2.", "a",
      "xy", "\u03b1", "\u2264", "\u2081", "\u00b2", "\u00b0", "\u2032", "'", "''",
      "\u00bd", "\u2103", "\U0001d465", "!", "@", ",", "none", "lbrace", "langle",
      "rangle", "lline", "rline", "lrline", "\"\u00b2+\"", "{\u00b2}", "{a over b}",
      "ldbracket", "rdbracket", "setN", "infinity", "circ", "times",
      "and", "\n"};
  return kWords;
}

std::string generated(Numbers* numbers, const std::vector<std::string>& more) {
  const auto known = static_cast<uint32_t>(words().size());
  const auto all = known + static_cast<uint32_t>(more.size());
  std::string command;
  for (uint32_t left = 1 + numbers->below(24); left > 0; left--) {
    const uint32_t word = numbers->below(all);
    command += word < known ? words()[word] : more[word - known];
    if (numbers->below(4) != 0) command += ' ';
  }
  return command;
}

void verify_generated_commands_parse() {
  static const std::vector<std::string> kMore = {
      "color", "color red", "color rgb", "color hex", "color hex 0FF0", "size",
      "size +", "font", "font sans", "hex", "%%", "\xff", "\xc3", "\xe2\x89",
      "\xc0\x80", "\xed\xa0\x80", std::string(1, '\0'), "\r", "\x1b",
      "matrix { a # b }", "nroot {matrix { a # b ## c # d }}"};
  Numbers numbers(618);
  for (int i = 0; i < 40000; i++) require_parses(generated(&numbers, kMore));
}

// The words of a command that no rule reads stay: each Q, a letter nothing
// else brings, is in the LaTeX as often as in the command.
void verify_generated_commands_keep_their_letters() {
  static const std::vector<std::string> kLetters(40, "Q");
  Numbers numbers(28);
  for (int i = 0; i < 20000; i++) {
    const std::string command = generated(&numbers, kLetters);
    if (command.contains("%%")) continue;  // A comment says nothing.
    const std::string latex = starmath_to_latex(command);
    size_t written = 0;
    size_t kept = 0;
    for (const char c : command) written += c == 'Q' ? 1 : 0;
    for (const char c : latex) kept += c == 'Q' ? 1 : 0;
    require(written == kept, "'" + command + "' lost a letter in '" + latex + "'");
  }
}

std::string repeated(std::string_view unit, int times) {
  std::string out;
  for (int i = 0; i < times; i++) out += unit;
  return out;
}

// What nests deeper than the converter follows still parses and keeps the
// letter inside.
void verify_deep_nesting_parses() {
  for (const std::string_view unit :
       {"{ ", "{ sqrt ", "( ", "left ( ", "sqrt ", "bold ", "- ", "x^", "{x ^ ",
        "sum from ", "matrix { ", "stack { a # ", "abs ", "binom a ", "evaluate ",
        "fact ", "uoper + ", "func { "}) {
    const std::string command = repeated(unit, 3000) + "Q";
    require_parses(command);
    require(starmath_to_latex(command).contains('Q'),
            "the letter inside of '" + std::string(unit) + "' is lost");
  }
}

// Any word may stand in front of a group, with an operand before it or not,
// and each group is one more level.
void verify_every_word_can_nest_deeply() {
  for (const std::string& word : words()) {
    for (const std::string& unit : {word + " { ", "a " + word + " { ", "{ x " + word + " "}) {
      const std::string command = repeated(unit, 10000) + "Q";
      const std::string latex = starmath_to_latex(command);
      const std::string problem = LatexReader(latex).problem();
      require(problem.empty(), problem + " from nested '" + unit + "'");
    }
  }
}

void verify_tokens_know_their_place() {
  const std::string command = "%alpha 10%beta \\langle \"a b\" x";
  size_t end = 0;
  for (const auto& token : grparse::office_fold::starmath_tokens(command)) {
    require(token.begin >= end && token.end >= token.begin &&
                token.end <= command.size(),
            "'" + std::string(token.text) + "' begins at " + std::to_string(token.begin));
    end = token.end;
  }
}

// Processor time, which other programs on the machine do not add to. The
// limit is far above the time a pass over the command takes and far below
// that of a pass for every operator.
void verify_long_commands_take_linear_time() {
  constexpr int kRepeats = 60000;
  constexpr double kSeconds = 6;
  for (const std::string_view unit :
       {" over a", " overbrace a", " underbrace a", " wideslash a", " widebslash a",
        " + a", " cdot a", "^a", " lsub a", " newline a", " a", " left ( a right )",
        " boper + a", " \"a b\"", " %alpha", " {", " }", " (", " )", "'", "\u00b2",
        " '", " \u00b2", " ' \u00b2", " ' lsub 1", "\u00b2 over a", " lsub a ^ b",
        " {\u00b2}", " \"\u00b2+\"", " csup a", " sin {a}"}) {
    const std::string command = "a" + repeated(unit, kRepeats);
    const std::clock_t start = std::clock();
    const std::string latex = starmath_to_latex(command);
    const double seconds =
        static_cast<double>(std::clock() - start) / static_cast<double>(CLOCKS_PER_SEC);
    require(seconds < kSeconds, "a chain of '" + std::string(unit) + "' took " +
                                    std::to_string(seconds) + " s");
    require_parses(command);
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("office_formula_structure_test", "ok", {
      verify_the_reader_rejects_broken_latex,
      verify_a_table_of_commands_parses,
      verify_generated_commands_parse,
      verify_generated_commands_keep_their_letters,
      verify_deep_nesting_parses,
      verify_every_word_can_nest_deeply,
      verify_tokens_know_their_place,
      verify_long_commands_take_linear_time,
  });
}
