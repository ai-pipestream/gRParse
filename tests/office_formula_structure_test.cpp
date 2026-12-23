// Whatever a formula object's StarMath command says, the LaTeX made of it
// parses: a small reader of LaTeX math checks the conversion of a table of
// commands and of many generated ones. A long command converts in time that
// grows with its length.

#include <cctype>
#include <cstdint>
#include <ctime>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "grparse/office_fold/latex_scripts.h"
#include "grparse/office_fold/latex_symbols.h"
#include "grparse/office_fold/starmath_latex.h"
#include "grparse/office_fold/starmath_tokens.h"
#include "support/check.h"

namespace {

using grparse::office_fold::LatexPiece;
using grparse::office_fold::LatexScripts;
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

  // The items outside of any group, each with its scripts. Letters and digits
  // side by side are one.
  int count() const { return count_; }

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

  // What a group leaves for the scripts after it. TeX drops the braces around
  // a lone accent, whose scripts are then those of the item.
  struct Group {
    bool accent = false;
    bool sub = false;
    bool super = false;
  };

  // The items of one group. Only the cells of an environment take "&" and a
  // row break.
  void items(End end, bool cells) {
    bool base = false;    // Whether something stands before a script.
    bool sub = false;     // The scripts the base has.
    bool super = false;
    bool accent = false;  // Whether the base is an accent.
    bool word = false;    // Whether the base is a letter or a digit.
    int count = 0;
    bool row_start = cells;
    while (problem_.empty()) {
      if (at_end()) {
        if (end != End::kFormula) fail("the source breaks off in a group");
        count_ = count;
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
        group_ = {.accent = accent && count == 1, .sub = sub, .super = super};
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
        word = false;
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
      sub = super = accent = false;
      const bool goes_on = word;
      word = std::isalnum(static_cast<unsigned char>(c)) != 0;
      if (!word || !goes_on) count++;
      if (c == '{') {
        at_++;
        items(End::kBrace, false);
        accent = group_.accent;
        sub = accent && group_.sub;
        super = accent && group_.super;
      } else if (c == '\\') {
        accent = command();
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

  // Whether the command is an accent.
  bool command() {
    static const std::set<std::string_view> kAccents = {
        "hat", "widehat", "tilde", "widetilde", "bar", "vec", "dot", "ddot",
        "acute", "grave", "breve", "check", "mathring"};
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
        fail("a backslash that escapes nothing");
        return false;
      }
      at_++;
    } else if (name == "left") {
      delimiter();
      items(End::kRight, false);
      if (problem_.empty() && take("\\right")) delimiter();
    } else if (name == "begin") {
      if (take("{")) {
        environment();
      } else {
        fail("a begin without its name");
      }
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
    return kAccents.contains(name);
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
  int count_ = 0;
  Group group_;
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
      "\xf7\xbf\xbf\xbf", std::string("a\0b", 3), "\\operatorname{f^2}",
      "{\\hat{x}^{2}}'", "a{{\\bar{x}}_{1}}_{2}", "{\\vec{x}'}^{2}"};
  for (const std::string& latex : kBroken) {
    require(!LatexReader(latex).problem().empty(), "'" + latex + "' passes as LaTeX");
  }
  for (const std::string& latex : std::vector<std::string>{
           "", "a_{1}^{2}", "x''_{0}", "{}^{2}a", "\\sqrt[{[n]}]{x}",
           "\\sqrt[{{\\begin{matrix}a&b\\end{matrix}}}]{x}",
           "\\left(\\begin{matrix}a&b\\\\{}[c]\\end{matrix} \\middle| x\\right.",
           "\\text{100\\% \\textasciicircum{} a}", "\\alpha β", "{\\hat{x}^{2}{}}'",
           "{\\hat{x}_{1}}^{2}", "{\\hat{x}^{2}a}'", "\\boldsymbol{\\hat{x}^{2}}^{3}"}) {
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

// Under the sanitizer each command takes some thirty times as long, so the
// tests that generate commands try fewer of them there.
#if defined(__SANITIZE_ADDRESS__)
constexpr int kShare = 8;
#else
constexpr int kShare = 1;
#endif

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
      "and", "\n", "\"\u00b2a\"", "\"\u2081'\"", "\"a+x'\"", "oper \u00b3",
      "10\u00b2"};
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
  for (int i = 0; i < 40000 / kShare; i++) require_parses(generated(&numbers, kMore));
}

// The words of a command that no rule reads stay: each Q, a letter nothing
// else brings, is in the LaTeX as often as in the command.
void verify_generated_commands_keep_their_letters() {
  static const std::vector<std::string> kLetters(40, "Q");
  Numbers numbers(28);
  for (int i = 0; i < 20000 / kShare; i++) {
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

// A script goes to all of its base: the source of the base is in the result as
// it was, or it ended in primes that went into the superscript right after it.
void require_whole_base(const LatexPiece& base, const LatexPiece& out) {
  const std::string text(grparse::office_fold::trim_latex(base.text));
  if (out.text.contains(text)) return;
  const std::string rest = text.substr(0, text.size() - static_cast<size_t>(base.primes));
  require(base.primes > 0 && out.text.starts_with(rest) &&
              (out.text.substr(rest.size()).starts_with('_') ||
               out.text.substr(rest.size()).starts_with("^{\\prime")),
          "'" + text + "' is in parts in '" + out.text + "'");
}

// Any piece the rules of joining can make of these, in this many steps.
LatexPiece generated_piece(Numbers* numbers, uint32_t steps) {
  using namespace grparse::office_fold;
  static const std::vector<std::string> kTexts = {
      "x", "\u03b1", "10", "ab", "\u00b2", "\u2081", "'", "\u00b2a", "\u2081'",
      "a+x'", "x\u00b2", "for x\u2084 \u2265 0", "=", "\u2211", " ", "' ",
      " \u00b2", "x'", "x\u2081'"};
  LatexPiece piece = quoted_piece(kTexts[numbers->below(static_cast<uint32_t>(kTexts.size()))]);
  if (numbers->below(8) == 0) {
    piece = math_piece("f");
    piece.function = true;
  }
  while (steps > 0) {
    const uint32_t rest = numbers->below(steps);
    LatexPiece other = generated_piece(numbers, rest);
    steps -= rest + 1;
    switch (numbers->below(8)) {
      case 0: append_operator(std::move(other), &piece); break;
      case 1: piece = as_item(std::move(piece)); break;
      case 2: piece = wrapped("\\hat{", piece, "}"); break;
      case 3: {
        LatexScripts scripts;
        std::optional<LatexPiece>* const places[] = {
            &scripts.sub, &scripts.super, &scripts.under,
            &scripts.over, &scripts.left_sub, &scripts.left_super};
        const uint32_t first = numbers->below(6);
        *places[first] = std::move(other);
        // Several places of one base may have a script.
        for (uint32_t i = 0; i < 6; i++) {
          if (i != first && numbers->below(i < 2 ? 2 : 6) == 0) {
            *places[i] = generated_piece(numbers, 0);
          }
        }
        const bool beside = !scripts.under && !scripts.over && !scripts.left_sub &&
                            !scripts.left_super;
        const LatexPiece base = piece;
        piece = with_scripts(std::move(piece), std::move(scripts));
        if (beside) require_whole_base(base, piece);
        break;
      }
      default: append_piece(std::move(other), &piece);
    }
  }
  return piece;
}

// The kinds of scripts the source starts with.
unsigned scripts_at_start(std::string_view latex) {
  unsigned kinds = 0;
  for (size_t at = 0; at < latex.size();) {
    if (latex[at] == '\'') {
      kinds |= grparse::office_fold::kSuperscript;
      at++;
      continue;
    }
    if (latex[at] != '^' && latex[at] != '_') break;
    kinds |= latex[at] == '^' ? grparse::office_fold::kSuperscript
                              : grparse::office_fold::kSubscript;
    int depth = 0;
    do {
      at++;
      if (latex[at] == '\\') {
        at++;
      } else if (latex[at] == '{') {
        depth++;
      } else if (latex[at] == '}') {
        depth--;
      }
    } while (depth > 0);
    at++;
  }
  return kinds;
}

// What a piece says of its text is so: the places it names are whole parts,
// the scripts at its start are the ones it has there, and any script after it
// goes to all of its last item and to nothing before that.
void require_consistent(const LatexPiece& piece) {
  using namespace grparse::office_fold;
  const std::string about = " in '" + piece.text + "'";
  const auto parses = [](const std::string& latex) {
    const std::string closed = (scripts_at_start(latex) != 0 ? "{}" : "") + latex;
    return LatexReader(closed).problem().empty();
  };
  require(parses(piece.text), "a piece that does not parse" + about);
  require(piece.hanging == scripts_at_start(piece.text), "unknown scripts at the start" + about);
  require(piece.text.empty() || !grparse::office_fold::trim_latex(piece.text).empty(),
          "a piece of nothing but spaces" + about);
  require(piece.primes <= 0 ||
              piece.text.ends_with(std::string(static_cast<size_t>(piece.primes), '\'')),
          "primes that are not at the end" + about);
  if (piece.tail == kNoTail) return;
  const std::string before = piece.text.substr(0, piece.tail);
  std::string last = piece.text.substr(piece.tail);
  require(parses(before) && parses(last), "a last item that starts inside of another" + about);
  for (const std::string_view script : {"'", "\u00b2", "\u2081"}) {
    LatexPiece more = piece;
    append_piece(math_piece(script), &more);
    require(parses(more.text), "a script that does not fit, '" + more.text + "'," + about);
  }
  // Cutting the last item off and putting it back changes nothing.
  LatexPiece row = piece;
  append_piece(take_last(&row), &row);
  require(row.text == piece.text && row.taken == piece.taken && row.primes == piece.primes &&
              row.function == piece.function && row.tail == piece.tail,
          "a last item that is not the same after it was cut off" + about);
  // Primes go into the script of the one item they stand on, which may have
  // left scripts on an empty base in front of it.
  if (piece.tail == 0 && piece.primes > 0) {
    last.resize(last.size() - static_cast<size_t>(piece.primes));
    if (last.empty() || scripts_at_start(last) != 0) last.insert(0, "{}");
    LatexReader base(last);
    require(base.problem().empty() && (base.count() == 1 || last.starts_with("{}")),
            "primes of the last item that count for all" + about);
  }
}

void verify_pieces_know_their_parts() {
  Numbers numbers(618);
  for (int i = 0; i < 60000 / kShare; i++) {
    require_consistent(generated_piece(&numbers, numbers.below(8)));
  }
}

// An operand that is one to the core: a group, a quoted text or a number.
std::string generated_operand(Numbers* numbers) {
  static const std::vector<std::string> kWhole = {
      "10", "3.14", "1,5", "10\u00b2", "\"a+x'\"", "\"a+b\"", "\"for x\u2084\"",
      "\"a \u2264 b\"", "x", "{x}", "{hat x}", "{x'}", "{a+x'}", "{sin}"};
  while (numbers->below(3) != 0) {
    const std::string group = "{" + generated(numbers, {}) + "}";
    // Only when the outer braces are a pair. Scripts that start a group are
    // those of what stands before it, so it is not whole.
    const auto tokens = grparse::office_fold::starmath_tokens(group);
    const std::string latex = starmath_to_latex(group);
    if (tokens[0].partner + 2 == tokens.size() && tokens[tokens.size() - 2].key == "}" &&
        !latex.empty() && !latex.starts_with("{}")) {
      return group;
    }
  }
  return kWhole[numbers->below(static_cast<uint32_t>(kWhole.size()))];
}

// Scripts after an operand reach all of it, whatever it holds and also when a
// raised digit came between.
void verify_scripts_reach_all_of_an_operand() {
  Numbers numbers(3);
  for (int i = 0; i < 20000 / kShare; i++) {
    const std::string operand = generated_operand(&numbers);
    for (const std::string& base : {operand, operand + " \u00b2"}) {
      const std::string plain = starmath_to_latex(base);
      const std::string centred = starmath_to_latex(base + " csup Q");
      // An operator takes the script as its limit.
      require(centred == "\\overset{Q}{" + plain + "}" || centred == plain + "^{Q}" ||
                  centred == "{" + plain + "}^{Q}",
              "'" + centred + "' is not all of '" + plain + "' under its script");
    }
    const std::string plain = starmath_to_latex(operand);
    const std::string raised = starmath_to_latex(operand + " ^ Q");
    require(raised == plain + "^{Q}" || raised == "{" + plain + "}^{Q}" ||
                raised == "{" + plain + "{}}^{Q}",
            "'" + raised + "' is not '" + plain + "' with a script");
  }
}

// A script after a limit of "evaluate" is one of the limit when another limit
// follows, whatever it holds.
void verify_limits_keep_their_scripts() {
  static const std::vector<std::string> kOperands = {
      "(n+1)", "left ( n right )", "color red 0", "nroot 3 n", "2max", "sqrt n",
      "bold hat x", "- y", "frac 1 2", "evaluate y from c to d", "nospace 2n", "lim x", "%alpha"};
  Numbers numbers(5);
  for (int i = 0; i < 20000 / kShare; i++) {
    const std::string operand =
        numbers.below(3) == 0
            ? kOperands[numbers.below(static_cast<uint32_t>(kOperands.size()))]
            : generated_operand(&numbers);
    const std::string limit = std::string(numbers.below(2) == 0 ? "a_" : "a ^ ") + operand;
    const std::string line = "\\left.x\\right|_{" + starmath_to_latex(limit) + "}^{b}";
    const std::string command = "evaluate x from " + limit + " to b";
    require(starmath_to_latex(command) == line,
            "'" + command + "' gives '" + starmath_to_latex(command) + "', not '" + line + "'");
    const std::string inside = starmath_to_latex("sum from " + command + " to n y");
    require(inside == "\\sum_{" + line + "}^{n}y",
            "'" + command + "' is parted in the sum '" + inside + "'");
  }
}

// A command the core has a reading for, and the same with braces around each of
// its parts, which leave no doubt about what belongs to what.
struct Reading {
  std::string plain;
  std::string braced;
  // Whether a limit or a script written after it would be taken by its end.
  bool takes_limit = false;
  bool takes_script = false;
};

Reading generated_power(Numbers* numbers, int depth);

// What stands between two scripts: a word, or a construct that reads on.
Reading generated_term(Numbers* numbers, int depth) {
  static const std::vector<std::string> kWords = {"x", "ab", "2", "(n+1)", "%alpha", "nospace b"};
  static const std::vector<std::string> kPrefixes = {"hat ", "neg ", "sqrt "};
  const uint32_t kind = depth > 0 ? numbers->below(8) : 0;
  if (kind < 3) {
    const std::string word = kWords[numbers->below(static_cast<uint32_t>(kWords.size()))];
    return {.plain = word, .braced = "{" + word + "}"};
  }
  if (kind == 3) {
    const std::string& prefix = kPrefixes[numbers->below(3)];
    Reading inside = generated_power(numbers, depth - 1);
    return {.plain = prefix + inside.plain,
            .braced = "{" + prefix + "{" + inside.braced + "}}",
            .takes_limit = inside.takes_limit,
            .takes_script = true};
  }
  // A line takes limits until a script ends it, an operator in front of what
  // it stands for.
  const bool line = kind > 4;
  const std::string name = line ? "evaluate" : "sum";
  Reading out{.plain = name, .braced = "{" + name, .takes_limit = true, .takes_script = true};
  bool open = false;
  const auto add = [&](const std::string& word, const Reading& part) {
    out.plain += word + part.plain;
    out.braced += word + "{" + part.braced + "}";
    open = part.takes_limit;
  };
  if (line) add(" ", generated_power(numbers, depth - 1));
  const uint32_t first = numbers->below(2);
  const uint32_t limits = numbers->below(3);
  for (uint32_t i = 0; i < limits && !open; i++) {
    const Reading limit = line ? generated_term(numbers, depth - 1)
                               : generated_power(numbers, depth - 1);
    add(i == first ? " from " : " to ", limit);
    out.takes_script = limit.takes_script;
  }
  if (!line) {
    const Reading body = generated_power(numbers, depth - 1);
    add(" ", body);
    out.takes_limit = body.takes_limit;
    out.takes_script = true;
  }
  out.braced += "}";
  return out;
}

Reading generated_power(Numbers* numbers, int depth) {
  Reading out = generated_term(numbers, depth);
  const uint32_t first = numbers->below(2);
  const uint32_t scripts = numbers->below(3);
  for (uint32_t i = 0; i < scripts && !out.takes_script; i++) {
    const Reading script = generated_term(numbers, depth - 1);
    const std::string mark = i == first ? " ^ " : " _ ";
    out.plain += mark + script.plain;
    out.braced += mark + "{" + script.braced + "}";
    out.takes_limit = script.takes_limit;
    out.takes_script = script.takes_script;
  }
  return out;
}

// Limits and scripts belong to the construct the core gives them to, however
// many of them stand in each other.
void verify_nested_limits_read_as_with_braces() {
  Numbers numbers(6);
  for (int i = 0; i < 40000 / kShare; i++) {
    const Reading reading = generated_power(&numbers, 4);
    const std::string plain = starmath_to_latex(reading.plain);
    const std::string braced = starmath_to_latex(reading.braced);
    require(plain == braced, "'" + reading.plain + "' gives '" + plain + "', but '" +
                                 reading.braced + "' gives '" + braced + "'");
  }
}

// A group after the name of a function shows where it ends, whatever scripts
// the name has and wherever it stands.
void verify_functions_hold_the_group_after_them() {
  static const std::vector<std::string> kBefore = {
      "", "- ", "a + ", "1 over ", "int ", "sum from 0 to 1 ", "bold ", "sqrt ",
      "{int x} cdot ", "hat bold ", "color red "};
  static const std::vector<std::string> kNames = {"sin",    "func f",     "log",
                                                  "{sin}",  "{bold sin}", "func {g}",
                                                  "{- hat log}"};
  static const std::vector<std::string> kScripts = {
      " \u00b2", " '", " ^ 2", " _ 1", " csub a", " csup a", " lsub 3",
      " \"\u00b2\u2081\""};
  static const std::vector<std::string> kInBraces = {"", "", " {\u00b2}", " {'}"};
  static const std::vector<std::string> kBetween = {
      "", "", " nospace", " alignc", " color red", " size +2 alignl nospace", " { \" \" }",
      " {}", " bold", " nospace bold bold"};
  static const std::vector<std::string> kAfter = {"", " dx", " = 1", " ^ 2", " \u00b2", " '"};
  const auto any = [](Numbers* numbers, const std::vector<std::string>& of) {
    return of[numbers->below(static_cast<uint32_t>(of.size()))];
  };
  Numbers numbers(4);
  for (int i = 0; i < 20000 / kShare; i++) {
    std::string command = any(&numbers, kBefore) + any(&numbers, kNames);
    for (uint32_t left = numbers.below(4); left > 0; left--) command += any(&numbers, kScripts);
    command += any(&numbers, kInBraces) + any(&numbers, kBetween) + " {x + y}" +
               any(&numbers, kAfter);
    const std::string latex = starmath_to_latex(command);
    require(latex.contains("(x+y)"),
            "'" + command + "' does not show its group in '" + latex + "'");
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
      const std::string command = repeated(unit, 10000 / kShare) + "Q";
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

double seconds_for(const std::string& command) {
  const std::clock_t start = std::clock();
  require(!starmath_to_latex(command).empty(), "a long command gives nothing");
  return static_cast<double>(std::clock() - start) / static_cast<double>(CLOCKS_PER_SEC);
}

// Eight times the length takes about eight times as long, on any machine, and
// sixty-four times where every part takes a pass over the whole. It is
// processor time, which other programs still disturb, so it has three tries.
void verify_long_commands_take_linear_time() {
  constexpr int kRepeats = 4000 / kShare;
  for (const std::string_view unit :
       {" over a", " overbrace a", " underbrace a", " wideslash a", " widebslash a",
        " + a", " cdot a", "^a", " lsub a", " newline a", " a", " left ( a right )",
        " boper + a", " \"a b\"", " %alpha", " {", " }", " (", " )", "'", "\u00b2",
        " '", " \u00b2", " ' \u00b2", " ' lsub 1", "\u00b2 over a", " lsub a ^ b",
        " {\u00b2}", " \"\u00b2+\"", " csup a", " sin {a}", " evaluate x from a_",
        " evaluate x from a_1 to b", " sum from evaluate x from a_0 to sqrt",
        "\u1d43", " color hex aabbccA"}) {
    const std::string part = "a" + repeated(unit, kRepeats);
    const std::string whole = "a" + repeated(unit, 8 * kRepeats);
    bool linear = false;
    for (int tries = 0; tries < 3 && !linear; tries++) {
      linear = seconds_for(whole) < 24 * seconds_for(part) + 0.02;
    }
    require(linear, "a chain of '" + std::string(unit) + "' takes more than linear time");
    require_parses(whole);
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("office_formula_structure_test", "ok", {
      verify_the_reader_rejects_broken_latex,
      verify_a_table_of_commands_parses,
      verify_generated_commands_parse,
      verify_generated_commands_keep_their_letters,
      verify_pieces_know_their_parts,
      verify_scripts_reach_all_of_an_operand,
      verify_limits_keep_their_scripts,
      verify_nested_limits_read_as_with_braces,
      verify_functions_hold_the_group_after_them,
      verify_deep_nesting_parses,
      verify_every_word_can_nest_deeply,
      verify_tokens_know_their_place,
      verify_long_commands_take_linear_time,
  });
}
