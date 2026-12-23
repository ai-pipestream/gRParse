#include "grparse/office_fold/starmath_latex.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "grparse/office_fold/latex_scripts.h"
#include "grparse/office_fold/latex_symbols.h"

namespace grparse::office_fold {

namespace {

// How deep brackets and operands may nest; what lies deeper is left out.
constexpr int kMaxFormulaDepth = 256;

enum class Kind {
  kEnd,
  kWord,    // A keyword or an identifier.
  kNumber,
  kQuoted,  // "text"
  kName,    // %name, a named symbol.
  kSign,    // Punctuation, one or more characters.
};

struct Token {
  Kind kind = Kind::kEnd;
  std::string text;
};

std::string lowered(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

bool word_byte(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 ||
         static_cast<unsigned char>(c) >= 0x80;
}

// Whether the non-ASCII character is part of a name, as a letter is, rather
// than a sign of its own.
bool name_character(char32_t c) {
  return (c >= 0xC0 && c < 0x2000 && c != U'×' && c != U'÷') ||
         (c >= 0x3040 && c < 0xE000) || c >= 0x1D400;
}

std::vector<Token> tokens_of(std::string_view command) {
  static constexpr std::string_view kSigns[] = {"<?>", "<<", ">>", "<=", ">=",
                                                "<>",  "+-", "-+", "##"};
  std::vector<Token> tokens;
  for (size_t at = 0; at < command.size();) {
    const char c = command[at];
    if (std::isspace(static_cast<unsigned char>(c)) != 0) {
      at++;
      continue;
    }
    if (command.substr(at).starts_with("%%")) {  // A comment to the line's end.
      at = std::min(command.find('\n', at), command.size());
      continue;
    }
    if (c == '"') {
      std::string text;
      for (at++; at < command.size() && command[at] != '"'; at++) {
        if (command[at] == '\\' && at + 1 < command.size() &&
            (command[at + 1] == '"' || command[at + 1] == '\\')) {
          at++;
        }
        text += command[at];
      }
      at++;
      tokens.push_back({Kind::kQuoted, std::move(text)});
      continue;
    }
    if (c == '%' || c == '\\') {
      size_t end = at + 1;
      while (end < command.size() && word_byte(command[end])) end++;
      if (c == '%' && end > at + 1) {
        tokens.push_back({Kind::kName, std::string(command.substr(at + 1, end - at - 1))});
        at = end;
        continue;
      }
      // A backslash makes the bracket after it one that needs no partner.
      if (c == '\\' && end == at + 1 && end < command.size()) end++;
      tokens.push_back({c == '\\' ? Kind::kSign : Kind::kQuoted,
                        std::string(command.substr(at, end - at))});
      at = end;
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(c)) != 0) {
      size_t end = at;
      while (end < command.size() &&
             (std::isdigit(static_cast<unsigned char>(command[end])) != 0 ||
              ((command[end] == '.' || command[end] == ',') &&
               end + 1 < command.size() &&
               std::isdigit(static_cast<unsigned char>(command[end + 1])) != 0))) {
        end++;
      }
      tokens.push_back({Kind::kNumber, std::string(command.substr(at, end - at))});
      at = end;
      continue;
    }
    size_t end = at;
    while (end < command.size() && word_byte(command[end])) {
      size_t next = end;
      const char32_t character = next_code_point(command, &next);
      if (character >= 0x80 && !name_character(character)) break;
      end = next;
    }
    if (end > at) {
      tokens.push_back({Kind::kWord, std::string(command.substr(at, end - at))});
      at = end;
      continue;
    }
    std::string sign;
    for (const std::string_view longer : kSigns) {
      if (command.substr(at).starts_with(longer)) sign = longer;
      if (!sign.empty()) break;
    }
    if (sign.empty()) {
      size_t next = at;
      next_code_point(command, &next);
      sign = std::string(command.substr(at, next - at));
    }
    at += sign.size();
    tokens.push_back({Kind::kSign, std::move(sign)});
  }
  return tokens;
}

using WordTable = std::map<std::string_view, std::string_view>;

// Operators between products: a relation, an arrow, a set relation, a sum.
const WordTable& loose_operators() {
  static const WordTable table = {
      {"=", "="}, {"<", "<"}, {">", ">"}, {"<>", "\\neq"}, {"<=", "\\leq"},
      {">=", "\\geq"}, {"<<", "\\ll"}, {">>", "\\gg"}, {"neq", "\\neq"},
      {"lt", "<"}, {"gt", ">"}, {"le", "\\leq"}, {"ge", "\\geq"},
      {"ll", "\\ll"}, {"gg", "\\gg"}, {"leslant", "\\leqslant"},
      {"geslant", "\\geqslant"}, {"approx", "\\approx"}, {"sim", "\\sim"},
      {"simeq", "\\simeq"}, {"equiv", "\\equiv"}, {"prop", "\\propto"},
      {"parallel", "\\parallel"}, {"ortho", "\\perp"}, {"divides", "\\mid"},
      {"ndivides", "\\nmid"}, {"toward", "\\rightarrow"},
      {"dlarrow", "\\Leftarrow"}, {"dlrarrow", "\\Leftrightarrow"},
      {"drarrow", "\\Rightarrow"}, {"prec", "\\prec"}, {"succ", "\\succ"},
      {"preccurlyeq", "\\preccurlyeq"}, {"succcurlyeq", "\\succcurlyeq"},
      {"precsim", "\\precsim"}, {"succsim", "\\succsim"},
      {"nprec", "\\nprec"}, {"nsucc", "\\nsucc"}, {"def", "\\triangleq"},
      {"transl", "\\risingdotseq"}, {"transr", "\\fallingdotseq"},
      {"in", "\\in"}, {"notin", "\\notin"}, {"owns", "\\ni"},
      {"subset", "\\subset"}, {"subseteq", "\\subseteq"},
      {"supset", "\\supset"}, {"supseteq", "\\supseteq"},
      {"nsubset", "\\not\\subset"}, {"nsubseteq", "\\nsubseteq"},
      {"nsupset", "\\not\\supset"}, {"nsupseteq", "\\nsupseteq"},
      {"+", "+"}, {"-", "-"}, {"+-", "\\pm"}, {"-+", "\\mp"},
      {"plusminus", "\\pm"}, {"minusplus", "\\mp"}, {"or", "\\vee"},
      {"union", "\\cup"}, {"oplus", "\\oplus"}, {"ominus", "\\ominus"},
  };
  return table;
}

// Operators that bind their neighbours into one product, so that an "over"
// after them divides all of it.
const WordTable& tight_operators() {
  static const WordTable table = {
      {"*", "\\ast"}, {"cdot", "\\cdot"}, {"times", "\\times"}, {"/", "/"},
      {"div", "\\div"}, {"and", "\\wedge"}, {"&", "\\wedge"},
      {"intersection", "\\cap"}, {"setminus", "\\setminus"},
      {"bslash", "\\setminus"}, {"slash", "/"}, {"circ", "\\circ"},
      {"odot", "\\odot"}, {"odivide", "\\oslash"}, {"otimes", "\\otimes"},
  };
  return table;
}

const WordTable& large_operators() {
  static const WordTable table = {
      {"sum", "\\sum"}, {"prod", "\\prod"}, {"coprod", "\\coprod"},
      {"int", "\\int"}, {"intd", "\\int"}, {"iint", "\\iint"},
      {"iiint", "\\iiint"}, {"lint", "\\oint"}, {"llint", "\\oiint"},
      {"lllint", "\\oiiint"}, {"lim", "\\lim"}, {"liminf", "\\liminf"},
      {"limsup", "\\limsup"}, {"hadd", "\\sum"}, {"maj", "\\sum"},
  };
  return table;
}

// Words that stand for one symbol.
const WordTable& symbol_words() {
  static const WordTable table = {
      {"infinity", "\\infty"}, {"infty", "\\infty"}, {"partial", "\\partial"},
      {"nabla", "\\nabla"}, {"exists", "\\exists"}, {"nexists", "\\nexists"},
      {"forall", "\\forall"}, {"hbar", "\\hbar"},
      {"lambdabar", "\\lambdabar"}, {"re", "\\Re"}, {"im", "\\Im"},
      {"wp", "\\wp"}, {"leftarrow", "\\leftarrow"},
      {"rightarrow", "\\rightarrow"}, {"uparrow", "\\uparrow"},
      {"downarrow", "\\downarrow"}, {"emptyset", "\\emptyset"},
      {"aleph", "\\aleph"}, {"setn", "\\mathbb{N}"}, {"setz", "\\mathbb{Z}"},
      {"setq", "\\mathbb{Q}"}, {"setr", "\\mathbb{R}"},
      {"setc", "\\mathbb{C}"}, {"dotslow", "\\ldots"},
      {"dotsaxis", "\\cdots"}, {"dotsvert", "\\vdots"},
      {"dotsup", "\\iddots"}, {"dotsdiag", "\\iddots"},
      {"dotsdown", "\\ddots"}, {"backepsilon", "\\backepsilon"},
      {"laplace", "\\mathcal{L}"}, {"fourier", "\\mathcal{F}"},
  };
  return table;
}

// Attributes set over, under or on their operand.
const WordTable& attributes() {
  static const WordTable table = {
      {"acute", "acute"}, {"grave", "grave"}, {"breve", "breve"},
      {"circle", "mathring"}, {"dot", "dot"}, {"ddot", "ddot"},
      {"dddot", "dddot"}, {"check", "check"}, {"tilde", "tilde"},
      {"hat", "hat"}, {"bar", "bar"}, {"vec", "vec"},
      {"harpoon", "overset{\\rightharpoonup}"}, {"widehat", "widehat"},
      {"widetilde", "widetilde"}, {"widevec", "overrightarrow"},
      {"wideharpoon", "overset{\\rightharpoonup}"}, {"overline", "overline"},
      {"underline", "underline"}, {"overstrike", "overline"},
      {"bold", "boldsymbol"}, {"phantom", "phantom"},
  };
  return table;
}

const WordTable& bracket_words() {
  static const WordTable table = {
      {"lbrace", "\\{"}, {"rbrace", "\\}"}, {"langle", "\\langle "},
      {"rangle", "\\rangle "}, {"lceil", "\\lceil "}, {"rceil", "\\rceil "},
      {"lfloor", "\\lfloor "}, {"rfloor", "\\rfloor "}, {"lline", "|"},
      {"rline", "|"}, {"ldline", "\\| "}, {"rdline", "\\| "},
      {"ldbracket", "[\\![" }, {"rdbracket", "]\\!]"}, {"none", "."},
  };
  return table;
}

std::string_view find_word(const WordTable& table, const std::string& word) {
  auto found = table.find(word);
  return found == table.end() ? std::string_view() : found->second;
}

std::string spaced(std::string_view latex) {
  return latex.starts_with('\\') ? " " + std::string(latex) + " "
                                 : std::string(latex);
}

class StarMathConverter {
 public:
  explicit StarMathConverter(std::string_view command)
      : tokens_(tokens_of(command)) {}

  std::string convert() {
    std::string out;
    int lines = 0;
    while (!at_end()) {
      if (word() == "newline") {
        advance();
        lines++;
        out += "\\\\";
        continue;
      }
      const size_t before = at_;
      out += expression(0);
      // A closing word with nothing open: step over it, keep what follows.
      if (at_ == before) advance();
    }
    return stacked_rows(out, lines > 0);
  }

 private:
  bool at_end() const { return at_ >= tokens_.size(); }
  const Token& token() const {
    static const Token kNone;
    return at_end() ? kNone : tokens_[at_];
  }
  // The token as the key of the word tables; empty for quoted text, names
  // and numbers, which never are keywords.
  std::string word() const {
    if (token().kind != Kind::kWord && token().kind != Kind::kSign) return {};
    return lowered(token().text);
  }
  void advance() { at_++; }
  bool take(std::string_view expected) {
    if (word() != expected) return false;
    advance();
    return true;
  }

  // Whether the token ends the expression around it.
  bool closes() const {
    static const std::set<std::string_view> kClosing = {
        "}", ")", "]", "#", "##", "right", "newline", "mline"};
    return at_end() || kClosing.contains(word());
  }

  // Products side by side with the operators between them.
  std::string expression(int depth) {
    std::string out;
    while (!closes()) {
      const size_t before = at_;
      out += product(depth + 1);
      if (at_ == before) advance();
    }
    return out;
  }

  std::string product(int depth) {
    std::string out = power(depth);
    while (!at_end()) {
      const std::string key = word();
      if (key == "over") {
        advance();
        out = "\\frac{" + tidy_latex(out) + "}{" + tidy_latex(power(depth)) + "}";
      } else if (key == "wideslash") {
        advance();
        out = "{" + out + "}/{" + power(depth) + "}";
      } else if (key == "widebslash") {
        advance();
        out = "{" + out + "} \\backslash {" + power(depth) + "}";
      } else if (key == "overbrace" || key == "underbrace") {
        advance();
        const char script = key == "overbrace" ? '^' : '_';
        out = "\\" + key + "{" + tidy_latex(out) + "}" + script + "{" +
              tidy_latex(power(depth)) + "}";
      } else if (key == "boper") {
        advance();
        out += named_symbol();
        out += power(depth);
      } else if (const auto sign = find_word(tight_operators(), key);
                 !sign.empty()) {
        advance();
        out += spaced(sign);
        if (!closes()) out += power(depth);
      } else {
        break;
      }
    }
    return out;
  }

  // A term with the scripts that follow it.
  std::string power(int depth) {
    return with_scripts(term(depth), depth);
  }

  std::string with_scripts(std::string base, int depth) {
    std::string left_sub;
    std::string left_sup;
    std::string sub;
    std::string sup;
    std::string under;
    std::string over;
    bool any = false;
    bool has_sub = false;
    bool has_sup = false;
    while (true) {
      const std::string key = word();
      std::string* slot = nullptr;
      if (key == "_" || key == "rsub") slot = &sub;
      if (key == "^" || key == "rsup") slot = &sup;
      if (key == "lsub") slot = &left_sub;
      if (key == "lsup") slot = &left_sup;
      if (key == "csub") slot = &under;
      if (key == "csup") slot = &over;
      if (slot == nullptr) break;
      any = true;
      has_sub = has_sub || slot == &sub;
      has_sup = has_sup || slot == &sup;
      advance();
      *slot = tidy_latex(term(depth + 1));
    }
    if (!any) return base;
    base = script_base(base, has_sub, has_sup);
    // A command takes its limits as scripts; anything else is stacked.
    const bool operator_base = base.starts_with('\\') && !base.contains('{');
    if (operator_base) {
      if (!under.empty()) base += "_{" + under + "}";
      if (!over.empty()) base += "^{" + over + "}";
    } else {
      if (!under.empty()) base = "\\underset{" + under + "}{" + base + "}";
      if (!over.empty()) base = "\\overset{" + over + "}{" + base + "}";
    }
    if (has_sub) base += "_{" + sub + "}";
    if (has_sup) base += "^{" + sup + "}";
    if (left_sub.empty() && left_sup.empty()) return base;
    std::string left = "{}";
    if (!left_sub.empty()) left += "_{" + left_sub + "}";
    if (!left_sup.empty()) left += "^{" + left_sup + "}";
    return left + base;
  }

  // Limits belong to the operator in front of them, before its operand.
  std::string large_operator(std::string sign, int depth) {
    std::string under;
    std::string over;
    bool any = false;
    while (true) {
      const std::string key = word();
      const bool below = key == "from" || key == "_" || key == "rsub" || key == "csub";
      const bool above = key == "to" || key == "^" || key == "rsup" || key == "csup";
      if (!below && !above) break;
      any = true;
      advance();
      (below ? under : over) =
          "{" + tidy_latex(key == "from" || key == "to" ? product(depth + 1)
                                                         : term(depth + 1)) + "}";
    }
    if (!under.empty()) sign += "_" + under;
    if (!over.empty()) sign += "^" + over;
    if (!any) sign += " ";
    return closes() ? sign : sign + power(depth + 1);
  }

  std::string term(int depth) {
    if (at_end()) return {};
    if (depth > kMaxFormulaDepth) {
      advance();
      return {};
    }
    const Token current = token();
    switch (current.kind) {
      case Kind::kQuoted: advance(); return quoted(current.text);
      case Kind::kNumber: advance(); return current.text;
      case Kind::kName: return named_symbol();
      case Kind::kEnd: return {};
      case Kind::kWord:
      case Kind::kSign: break;
    }
    const std::string key = word();
    if (closes() && key != "mline") return {};
    if (key == "{") {
      advance();
      std::string inside = expression(depth + 1);
      take("}");
      return inside;
    }
    if (key == "(" || key == "[") {
      advance();
      std::string inside = expression(depth + 1);
      const std::string close = key == "(" ? ")" : "]";
      return current.text + inside + (take(close) ? close : std::string());
    }
    if (key == "left") return scaled_brackets(depth);
    if (current.kind == Kind::kSign) return sign(current.text, depth);
    return keyword(key, current.text, depth);
  }

  std::string bracket() {
    const std::string key = word();
    std::string out(find_word(bracket_words(), key));
    if (out.empty()) out = fence(token().text);
    if (!at_end()) advance();
    return out;
  }

  std::string scaled_brackets(int depth) {
    advance();
    std::string out = "\\left" + bracket();
    out += expression(depth + 1);
    while (take("mline")) out += " \\middle| " + expression(depth + 1);
    // Every \left needs its \right, also where the command breaks off.
    return out + "\\right" + (take("right") ? bracket() : std::string("."));
  }

  std::string sign(const std::string& text, int depth) {
    advance();
    if (text == "<?>") return {};
    if (text == "~") return "\\ ";
    if (text == "`") return "\\, ";
    if (text.starts_with('\\')) return math_text(std::string_view(text).substr(1));
    if (const auto known = find_word(loose_operators(), text); !known.empty()) {
      return spaced(known);
    }
    if (const auto known = find_word(tight_operators(), text); !known.empty()) {
      return spaced(known);
    }
    // A script with no base in front of it.
    if (text == "^" || text == "_") {
      return "{}" + text + "{" + tidy_latex(term(depth + 1)) + "}";
    }
    return math_text(text);
  }

  // Quoted text is upright words; the importers also quote single letters
  // and signs, which mean themselves.
  std::string quoted(const std::string& text) {
    int in_a_row = 0;
    bool words = false;
    for (const char c : text) {
      in_a_row = std::isalpha(static_cast<unsigned char>(c)) != 0 ? in_a_row + 1 : 0;
      words = words || in_a_row > 1;
    }
    if (!words) return math_text(text);
    std::string escaped;
    for (const char c : text) {
      if (std::string_view("#$%&_{}").contains(c)) escaped += '\\';
      if (c == '\\') {
        escaped += "\\textbackslash{}";
      } else if (c == '^') {
        escaped += "\\textasciicircum{}";
      } else if (c == '~') {
        escaped += "\\textasciitilde{}";
      } else {
        escaped += c;
      }
    }
    return "\\text{" + escaped + "}";
  }

  // %alpha, %OMEGA, or a symbol of the core's own catalogue.
  std::string named_symbol() {
    const std::string name = token().text;
    advance();
    static const std::map<std::string_view, char32_t> kGreek = {
        {"alpha", U'α'}, {"beta", U'β'}, {"gamma", U'γ'}, {"delta", U'δ'},
        {"epsilon", U'ϵ'}, {"zeta", U'ζ'}, {"eta", U'η'}, {"theta", U'θ'},
        {"iota", U'ι'}, {"kappa", U'κ'}, {"lambda", U'λ'}, {"mu", U'μ'},
        {"nu", U'ν'}, {"xi", U'ξ'}, {"omicron", U'ο'}, {"pi", U'π'},
        {"rho", U'ρ'}, {"sigma", U'σ'}, {"tau", U'τ'}, {"upsilon", U'υ'},
        {"phi", U'ϕ'}, {"chi", U'χ'}, {"psi", U'ψ'}, {"omega", U'ω'},
        {"varepsilon", U'ε'}, {"vartheta", U'ϑ'}, {"varpi", U'ϖ'},
        {"varrho", U'ϱ'}, {"varsigma", U'ς'}, {"varphi", U'φ'},
        {"ALPHA", U'Α'}, {"BETA", U'Β'}, {"GAMMA", U'Γ'}, {"DELTA", U'Δ'},
        {"EPSILON", U'Ε'}, {"ZETA", U'Ζ'}, {"ETA", U'Η'}, {"THETA", U'Θ'},
        {"IOTA", U'Ι'}, {"KAPPA", U'Κ'}, {"LAMBDA", U'Λ'}, {"MU", U'Μ'},
        {"NU", U'Ν'}, {"XI", U'Ξ'}, {"OMICRON", U'Ο'}, {"PI", U'Π'},
        {"RHO", U'Ρ'}, {"SIGMA", U'Σ'}, {"TAU", U'Τ'}, {"UPSILON", U'Υ'},
        {"PHI", U'Φ'}, {"CHI", U'Χ'}, {"PSI", U'Ψ'}, {"OMEGA", U'Ω'}};
    static const std::map<std::string_view, std::string_view> kSymbols = {
        {"and", "\\wedge"}, {"or", "\\vee"}, {"infinite", "\\infty"},
        {"noelement", "\\notin"}, {"element", "\\in"},
        {"strictlylessthan", "\\ll"}, {"strictlygreaterthan", "\\gg"},
        {"notequal", "\\neq"}, {"identical", "\\equiv"},
        {"tendto", "\\rightarrow"}, {"angle", "\\angle"},
        {"perthousand", "‰"}};
    // An italic symbol has an "i" in front of its name.
    std::string_view plain = name;
    if (!kGreek.contains(plain) && plain.starts_with('i') &&
        kGreek.contains(plain.substr(1))) {
      plain.remove_prefix(1);
    }
    if (auto found = kGreek.find(plain); found != kGreek.end()) {
      std::string out;
      append_math_character(found->second, &out);
      return out;
    }
    if (auto found = kSymbols.find(plain); found != kSymbols.end()) {
      return spaced(found->second);
    }
    return "\\text{" + name + "}";
  }

  std::string braced(int depth) { return "{" + tidy_latex(power(depth + 1)) + "}"; }

  std::string keyword(const std::string& key, const std::string& written,
                      int depth) {
    if (const auto name = find_word(attributes(), key); !name.empty()) {
      advance();
      return "\\" + std::string(name) + braced(depth);
    }
    if (const auto symbol = find_word(symbol_words(), key); !symbol.empty()) {
      advance();
      return spaced(symbol);
    }
    if (const auto known = find_word(loose_operators(), key); !known.empty()) {
      advance();
      return spaced(known);
    }
    if (const auto known = find_word(tight_operators(), key); !known.empty()) {
      advance();
      return spaced(known);
    }
    if (const auto bracket = find_word(bracket_words(), key); !bracket.empty()) {
      advance();
      return key == "none" ? std::string() : std::string(bracket);
    }
    if (const auto large = find_word(large_operators(), key); !large.empty()) {
      advance();
      return large_operator(std::string(large), depth);
    }
    // The core leaves out an operator it has no word for, limits and all.
    if (key == "from" || key == "to" || key == "csub" || key == "csup" ||
        key == "rsub" || key == "rsup" || key == "lsub" || key == "lsup") {
      if (key == "from" || key == "to") return large_operator("{}", depth);
      return with_scripts("{}", depth);
    }
    if (key == "oper") {
      advance();
      return large_operator(tidy_latex(term(depth + 1)), depth);
    }
    if (key == "sqrt") {
      advance();
      return "\\sqrt" + braced(depth);
    }
    if (key == "nroot") {
      advance();
      const std::string degree = tidy_latex(power(depth + 1));
      return "\\sqrt[" + degree + "]" + braced(depth);
    }
    if (key == "abs") {
      advance();
      return "\\left|" + tidy_latex(power(depth + 1)) + "\\right|";
    }
    if (key == "norm") {
      advance();
      return "\\left\\|" + tidy_latex(power(depth + 1)) + "\\right\\|";
    }
    if (key == "fact") {
      advance();
      return power(depth + 1) + "!";
    }
    if (key == "neg") {
      advance();
      return " \\neg ";
    }
    if (key == "binom") {
      advance();
      const std::string above = tidy_latex(power(depth + 1));
      return "\\genfrac{}{}{0pt}{}{" + above + "}" + braced(depth);
    }
    if (key == "evaluate") {
      advance();
      return large_operator("\\left." + tidy_latex(power(depth + 1)) + "\\right|", depth);
    }
    if (key == "stack" || key == "matrix") return grid(key == "matrix", depth);
    if (key == "uoper" || key == "boper") {
      advance();
      if (at_end()) return {};
      const std::string symbol = named_symbol();
      return symbol + power(depth + 1);
    }
    if (key == "func") {
      advance();
      const std::string name = token().text;
      if (!at_end()) advance();
      return function(name, depth);
    }
    if (key == "color") {
      skip_color();
      return power(depth + 1);
    }
    if (key == "size" || key == "font") {
      advance();
      while (word() == "+" || word() == "-" || word() == "*" || word() == "/") advance();
      if (!at_end()) advance();
      return power(depth + 1);
    }
    // How a formula is set, not what it says.
    static const std::set<std::string_view> kSetting = {
        "ital", "italic", "nitalic", "nbold", "nospace", "alignl", "alignc",
        "alignr", "alignt", "alignm", "alignb"};
    if (kSetting.contains(key)) {
      advance();
      return closes() ? std::string() : power(depth + 1);
    }
    static const std::set<std::string_view> kFunctions = {
        "sin", "cos", "tan", "cot", "sinh", "cosh", "tanh", "coth", "arcsin",
        "arccos", "arctan", "arccot", "arsinh", "arcosh", "artanh", "arcoth",
        "ln", "exp", "log", "max", "min"};
    if (kFunctions.contains(key)) {
      advance();
      return function(key, depth);
    }
    advance();
    return math_text(written);
  }

  // A function and the operand its command names. Scripts on the name come
  // before the operand, which goes in parentheses unless it has its own.
  std::string function(const std::string& name, int depth) {
    std::string command = function_command(name);
    if (command.empty()) command = "\\operatorname{" + math_text(name) + "}";
    bool scripted = false;
    for (std::string key = word();
         key == "^" || key == "_" || key == "rsub" || key == "rsup" ||
         key == "csub" || key == "csup" || key == "from" || key == "to";
         key = word()) {
      const bool above = key == "^" || key == "rsup" || key == "csup" || key == "to";
      advance();
      command += (above ? "^{" : "_{") + tidy_latex(term(depth + 1)) + "}";
      scripted = true;
    }
    static const std::set<std::string_view> kNoOperand = {
        "=", "<", ">", "+", "-", "over", ""};
    const bool value = token().kind != Kind::kWord && token().kind != Kind::kSign;
    if (closes() || (!value && kNoOperand.contains(word()))) return spaced(command);
    const std::string argument = tidy_latex(power(depth + 1));
    if (argument.empty()) return spaced(command);
    if (argument.starts_with('(') || argument.starts_with("\\left(")) {
      return command + argument;
    }
    return scripted ? command + " " + argument : command + "(" + argument + ")";
  }

  std::string grid(bool matrix, int depth) {
    advance();
    if (!take("{")) return {};
    std::string out;
    bool several = false;
    while (true) {
      out += expression(depth + 1);
      if (take("##")) {
        out += "\\\\";
        several = true;
      } else if (take("#")) {
        out += matrix ? "&" : "\\\\";
        several = true;
      } else {
        break;
      }
    }
    take("}");
    if (matrix) return "\\begin{matrix}" + out + "\\end{matrix}";
    return stacked_rows(out, several);
  }

  void skip_color() {
    advance();
    const std::string how = word();
    if (!at_end()) advance();
    int values = 0;
    if (how == "rgb") values = 3;
    if (how == "rgba") values = 4;
    if (how == "hex" || how == "dvip") values = 1;
    for (; values > 0 && !at_end(); values--) advance();
  }

  std::vector<Token> tokens_;
  size_t at_ = 0;
};

}  // namespace

std::string starmath_to_latex(std::string_view command) {
  return tidy_latex(StarMathConverter(command).convert());
}

}  // namespace grparse::office_fold
