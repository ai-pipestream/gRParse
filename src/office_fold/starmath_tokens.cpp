#include "grparse/office_fold/starmath_tokens.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <utility>

#include "grparse/office_fold/latex_accents.h"
#include "grparse/office_fold/latex_symbols.h"

namespace grparse::office_fold {

namespace {

using Group = StarMathGroup;
using Kind = StarMathKind;

struct Keyword {
  Group group;
  std::string_view latex;
};

// The keyword table of the core's parser. The core compares names without
// regard to case.
const std::map<std::string_view, Keyword>& keywords() {
  static const std::map<std::string_view, Keyword> table = {
      // Relations
      {"=", {Group::kRelation, "="}}, {"<", {Group::kRelation, "<"}},
      {">", {Group::kRelation, ">"}}, {"<>", {Group::kRelation, "\\neq"}},
      {"<=", {Group::kRelation, "\\leq"}}, {">=", {Group::kRelation, "\\geq"}},
      {"<<", {Group::kRelation, "\\ll"}}, {">>", {Group::kRelation, "\\gg"}},
      {"neq", {Group::kRelation, "\\neq"}}, {"lt", {Group::kRelation, "<"}},
      {"gt", {Group::kRelation, ">"}}, {"le", {Group::kRelation, "\\leq"}},
      {"ge", {Group::kRelation, "\\geq"}}, {"ll", {Group::kRelation, "\\ll"}},
      {"gg", {Group::kRelation, "\\gg"}},
      {"leslant", {Group::kRelation, "\\leqslant"}},
      {"geslant", {Group::kRelation, "\\geqslant"}},
      {"approx", {Group::kRelation, "\\approx"}},
      {"sim", {Group::kRelation, "\\sim"}},
      {"simeq", {Group::kRelation, "\\simeq"}},
      {"equiv", {Group::kRelation, "\\equiv"}},
      {"prop", {Group::kRelation, "\\propto"}},
      {"parallel", {Group::kRelation, "\\parallel"}},
      {"ortho", {Group::kRelation, "\\perp"}},
      {"divides", {Group::kRelation, "\\mid"}},
      {"ndivides", {Group::kRelation, "\\nmid"}},
      {"toward", {Group::kRelation, "\\rightarrow"}},
      {"prec", {Group::kRelation, "\\prec"}},
      {"succ", {Group::kRelation, "\\succ"}},
      {"preccurlyeq", {Group::kRelation, "\\preccurlyeq"}},
      {"succcurlyeq", {Group::kRelation, "\\succcurlyeq"}},
      {"precsim", {Group::kRelation, "\\precsim"}},
      {"succsim", {Group::kRelation, "\\succsim"}},
      {"nprec", {Group::kRelation, "\\nprec"}},
      {"nsucc", {Group::kRelation, "\\nsucc"}},
      {"def", {Group::kRelation, "\\triangleq"}},
      // Characters without a LaTeX name.
      {"transl", {Group::kRelation, "⊷"}}, {"transr", {Group::kRelation, "⊶"}},
      {"in", {Group::kRelation, "\\in"}}, {"notin", {Group::kRelation, "\\notin"}},
      {"ni", {Group::kRelation, "\\ni"}}, {"owns", {Group::kRelation, "\\ni"}},
      {"subset", {Group::kRelation, "\\subset"}},
      {"subseteq", {Group::kRelation, "\\subseteq"}},
      {"supset", {Group::kRelation, "\\supset"}},
      {"supseteq", {Group::kRelation, "\\supseteq"}},
      {"nsubset", {Group::kRelation, "\\not\\subset"}},
      {"nsubseteq", {Group::kRelation, "\\nsubseteq"}},
      {"nsupset", {Group::kRelation, "\\not\\supset"}},
      {"nsupseteq", {Group::kRelation, "\\nsupseteq"}},
      // Sums
      {"+", {Group::kSign, "+"}}, {"-", {Group::kSign, "-"}},
      {"+-", {Group::kSign, "\\pm"}}, {"-+", {Group::kSign, "\\mp"}},
      {"plusminus", {Group::kSign, "\\pm"}}, {"minusplus", {Group::kSign, "\\mp"}},
      {"or", {Group::kSum, "\\vee"}}, {"|", {Group::kSum, "\\vee"}},
      {"union", {Group::kSum, "\\cup"}}, {"oplus", {Group::kSum, "\\oplus"}},
      {"ominus", {Group::kSum, "\\ominus"}},
      // Products
      {"*", {Group::kProduct, "\\ast"}}, {"cdot", {Group::kProduct, "\\cdot"}},
      {"times", {Group::kProduct, "\\times"}}, {"/", {Group::kProduct, "/"}},
      {"slash", {Group::kProduct, "/"}}, {"setquotient", {Group::kProduct, "/"}},
      {"div", {Group::kProduct, "\\div"}}, {"and", {Group::kProduct, "\\wedge"}},
      {"&", {Group::kProduct, "\\wedge"}},
      {"intersection", {Group::kProduct, "\\cap"}},
      {"setminus", {Group::kProduct, "\\setminus"}},
      {"bslash", {Group::kProduct, "\\setminus"}},
      {"odot", {Group::kProduct, "\\odot"}}, {"odivide", {Group::kProduct, "\\oslash"}},
      {"otimes", {Group::kProduct, "\\otimes"}},
      // Products the converter sets in ways of their own.
      {"over", {Group::kProduct, ""}}, {"wideslash", {Group::kProduct, "/"}},
      {"widebslash", {Group::kProduct, "\\backslash"}},
      {"overbrace", {Group::kProduct, ""}}, {"underbrace", {Group::kProduct, ""}},
      {"boper", {Group::kProduct, ""}},
      // Scripts, each under one name.
      {"_", {Group::kPower, "_"}}, {"sub", {Group::kPower, "_"}},
      {"rsub", {Group::kPower, "_"}}, {"^", {Group::kPower, "^"}},
      {"sup", {Group::kPower, "^"}}, {"rsup", {Group::kPower, "^"}},
      {"csub", {Group::kPower, "under"}}, {"csup", {Group::kPower, "over"}},
      {"lsub", {Group::kPower, "left_"}}, {"lsup", {Group::kPower, "left^"}},
      {"from", {Group::kLimit, "under"}}, {"to", {Group::kLimit, "over"}},
      // Large operators
      {"sum", {Group::kLargeOperator, "\\sum"}},
      {"prod", {Group::kLargeOperator, "\\prod"}},
      {"coprod", {Group::kLargeOperator, "\\coprod"}},
      {"int", {Group::kLargeOperator, "\\int"}},
      {"intd", {Group::kLargeOperator, "\\int"}},
      {"iint", {Group::kLargeOperator, "\\iint"}},
      {"iiint", {Group::kLargeOperator, "\\iiint"}},
      {"lint", {Group::kLargeOperator, "\\oint"}},
      {"llint", {Group::kLargeOperator, "\\oiint"}},
      {"lllint", {Group::kLargeOperator, "\\oiiint"}},
      {"lim", {Group::kLargeOperator, "\\lim"}},
      {"liminf", {Group::kLargeOperator, "\\liminf"}},
      {"limsup", {Group::kLargeOperator, "\\limsup"}},
      {"hadd", {Group::kLargeOperator, "\\sum"}},
      {"maj", {Group::kLargeOperator, "\\sum"}},
      {"oper", {Group::kLargeOperator, ""}},
      // Signs in front of an operand
      {"abs", {Group::kUnary, ""}},
      {"sqrt", {Group::kUnary, ""}}, {"nroot", {Group::kUnary, ""}},
      {"fact", {Group::kUnary, "!"}}, {"neg", {Group::kUnary, "\\neg"}},
      {"uoper", {Group::kUnary, ""}},
      // Attributes
      {"acute", {Group::kAttribute, "\\acute"}},
      {"grave", {Group::kAttribute, "\\grave"}},
      {"breve", {Group::kAttribute, "\\breve"}},
      {"circle", {Group::kAttribute, "\\mathring"}},
      {"dot", {Group::kAttribute, "\\dot"}}, {"ddot", {Group::kAttribute, "\\ddot"}},
      {"dddot", {Group::kAttribute, "\\dddot"}},
      {"check", {Group::kAttribute, "\\check"}},
      {"tilde", {Group::kAttribute, "\\tilde"}}, {"hat", {Group::kAttribute, "\\hat"}},
      {"bar", {Group::kAttribute, "\\bar"}}, {"vec", {Group::kAttribute, "\\vec"}},
      {"leftvec", {Group::kAttribute, "\\overleftarrow"}},
      {"harpoon", {Group::kAttribute, "\\overset{\\rightharpoonup}"}},
      {"leftharpoon", {Group::kAttribute, "\\overset{\\leftharpoonup}"}},
      {"widehat", {Group::kAttribute, "\\widehat"}},
      {"widetilde", {Group::kAttribute, "\\widetilde"}},
      {"widevec", {Group::kAttribute, "\\overrightarrow"}},
      {"wideleftvec", {Group::kAttribute, "\\overleftarrow"}},
      {"wideharpoon", {Group::kAttribute, "\\overset{\\rightharpoonup}"}},
      {"wideleftharpoon", {Group::kAttribute, "\\overset{\\leftharpoonup}"}},
      {"overline", {Group::kAttribute, "\\overline"}},
      {"underline", {Group::kAttribute, "\\underline"}},
      {"overstrike", {Group::kAttribute, "\\cancel"}},
      {"bold", {Group::kAttribute, "\\boldsymbol"}},
      {"phantom", {Group::kAttribute, "\\phantom"}},
      // How a formula is set, not what it says
      {"ital", {Group::kFont, ""}}, {"italic", {Group::kFont, ""}},
      {"nitalic", {Group::kFont, ""}}, {"nbold", {Group::kFont, ""}},
      {"size", {Group::kFont, ""}}, {"font", {Group::kFont, ""}},
      {"color", {Group::kFont, ""}}, {"alignl", {Group::kAlignment, ""}},
      {"alignc", {Group::kAlignment, ""}}, {"alignr", {Group::kAlignment, ""}},
      {"alignt", {Group::kAlignment, ""}}, {"alignm", {Group::kAlignment, ""}},
      {"alignb", {Group::kAlignment, ""}},
      // Functions. The core has no word for the last two and sets them as
      // variables; they are functions in any formula.
      {"sin", {Group::kFunction, ""}}, {"cos", {Group::kFunction, ""}},
      {"tan", {Group::kFunction, ""}}, {"cot", {Group::kFunction, ""}},
      {"sinh", {Group::kFunction, ""}}, {"cosh", {Group::kFunction, ""}},
      {"tanh", {Group::kFunction, ""}}, {"coth", {Group::kFunction, ""}},
      {"arcsin", {Group::kFunction, ""}}, {"arccos", {Group::kFunction, ""}},
      {"arctan", {Group::kFunction, ""}}, {"arccot", {Group::kFunction, ""}},
      {"arsinh", {Group::kFunction, ""}}, {"arcosh", {Group::kFunction, ""}},
      {"artanh", {Group::kFunction, ""}}, {"arcoth", {Group::kFunction, ""}},
      {"ln", {Group::kFunction, ""}}, {"exp", {Group::kFunction, ""}},
      {"log", {Group::kFunction, ""}}, {"func", {Group::kFunction, ""}},
      {"max", {Group::kFunction, ""}}, {"min", {Group::kFunction, ""}},
      // Symbols
      {"infinity", {Group::kSymbol, "\\infty"}}, {"infty", {Group::kSymbol, "\\infty"}},
      {"partial", {Group::kSymbol, "\\partial"}}, {"nabla", {Group::kSymbol, "\\nabla"}},
      {"exists", {Group::kSymbol, "\\exists"}},
      {"notexists", {Group::kSymbol, "\\nexists"}},
      {"forall", {Group::kSymbol, "\\forall"}}, {"hbar", {Group::kSymbol, "\\hbar"}},
      {"lambdabar", {Group::kSymbol, "ƛ"}}, {"re", {Group::kSymbol, "\\Re"}},
      {"im", {Group::kSymbol, "\\Im"}}, {"wp", {Group::kSymbol, "\\wp"}},
      {"circ", {Group::kSymbol, "\\circ"}},
      {"leftarrow", {Group::kSymbol, "\\leftarrow"}},
      {"<-", {Group::kSymbol, "\\leftarrow"}},
      {"rightarrow", {Group::kSymbol, "\\rightarrow"}},
      {"->", {Group::kSymbol, "\\rightarrow"}},
      {"uparrow", {Group::kSymbol, "\\uparrow"}},
      {"downarrow", {Group::kSymbol, "\\downarrow"}},
      {"dlarrow", {Group::kSymbol, "\\Leftarrow"}},
      {"dlrarrow", {Group::kSymbol, "\\Leftrightarrow"}},
      {"drarrow", {Group::kSymbol, "\\Rightarrow"}},
      {"emptyset", {Group::kSymbol, "\\emptyset"}},
      {"aleph", {Group::kSymbol, "\\aleph"}}, {"setn", {Group::kSymbol, "\\mathbb{N}"}},
      {"setz", {Group::kSymbol, "\\mathbb{Z}"}},
      {"setq", {Group::kSymbol, "\\mathbb{Q}"}},
      {"setr", {Group::kSymbol, "\\mathbb{R}"}},
      {"setc", {Group::kSymbol, "\\mathbb{C}"}},
      {"dotslow", {Group::kSymbol, "\\ldots"}},
      {"dotsaxis", {Group::kSymbol, "\\cdots"}},
      {"dotsvert", {Group::kSymbol, "\\vdots"}},
      {"dotsdown", {Group::kSymbol, "\\ddots"}}, {"dotsup", {Group::kSymbol, "⋰"}},
      {"dotsdiag", {Group::kSymbol, "⋰"}},
      {"backepsilon", {Group::kSymbol, "\\backepsilon"}},
      {"laplace", {Group::kSymbol, "\\mathcal{L}"}},
      {"fourier", {Group::kSymbol, "\\mathcal{F}"}},
      {"~", {Group::kSymbol, "\\ "}}, {"`", {Group::kSymbol, "\\,"}},
      {"<?>", {Group::kSymbol, ""}},
      // Brackets
      {"(", {Group::kLeftBracket, "("}}, {"[", {Group::kLeftBracket, "["}},
      {"lbrace", {Group::kLeftBracket, "\\{"}},
      {"langle", {Group::kLeftBracket, "\\langle"}},
      {"lceil", {Group::kLeftBracket, "\\lceil"}},
      {"lfloor", {Group::kLeftBracket, "\\lfloor"}},
      {"lline", {Group::kLeftBracket, "|"}}, {"ldline", {Group::kLeftBracket, "\\|"}},
      {"ldbracket", {Group::kLeftBracket, "[\\!["}},
      {")", {Group::kRightBracket, ")"}}, {"]", {Group::kRightBracket, "]"}},
      {"rbrace", {Group::kRightBracket, "\\}"}},
      {"rangle", {Group::kRightBracket, "\\rangle"}},
      {"rceil", {Group::kRightBracket, "\\rceil"}},
      {"rfloor", {Group::kRightBracket, "\\rfloor"}},
      {"rline", {Group::kRightBracket, "|"}}, {"rdline", {Group::kRightBracket, "\\|"}},
      {"rdbracket", {Group::kRightBracket, "]\\!]"}},
      {"lrline", {Group::kEitherBracket, "|"}},
      {"lrdline", {Group::kEitherBracket, "\\|"}},
      {"none", {Group::kEitherBracket, ""}},
      // Words with a syntax of their own
      {"{", {Group::kNone, "\\{"}}, {"}", {Group::kNone, "\\}"}},
      {"#", {Group::kNone, "\\#"}}, {"##", {Group::kNone, "\\#\\#"}},
      {"left", {Group::kNone, ""}}, {"right", {Group::kNone, ""}},
      {"mline", {Group::kNone, "|"}}, {"newline", {Group::kNone, ""}},
      {"stack", {Group::kNone, ""}}, {"matrix", {Group::kNone, ""}},
      {"binom", {Group::kNone, ""}}, {"frac", {Group::kNone, ""}},
      {"evaluate", {Group::kNone, ""}}, {"nospace", {Group::kNone, ""}},
      {"hex", {Group::kNone, ""}},
  };
  return table;
}

bool ascii_digit(char c) { return c >= '0' && c <= '9'; }

bool ascii_letter(char c) {
  return std::isalpha(static_cast<unsigned char>(c)) != 0;
}

// Whether the character is a letter of a name rather than a sign of its own.
// The core counts raised and lowered letters to the name; they are scripts.
bool name_letter(char32_t c) {
  if (c < 0x80) return ascii_letter(static_cast<char>(c));
  if (script_character(c).has_value()) return false;
  if (combining_mark(c)) return false;
  // The letters among the letterlike symbols; the Weierstrass p is a sign.
  if (std::u32string_view(U"ℂℇℊℋℌℍℎℏℐℑℒℓℕℙℚℛℜℝℤ\u2126ℨ\u212A\u212BℬℭℯℰℱℳℴℵℶℷℸℹℲⅎℼℽℾℿⅅⅆⅇⅈⅉ").contains(c)) return true;
  return (c >= 0xC0 && c < 0x2000 && c != U'×' && c != U'÷') ||
         (c >= 0x3040 && c < 0xE000) || c >= 0x1D400;
}

std::string lowered(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

class Scanner {
 public:
  explicit Scanner(std::string_view command) : command_(command) {}

  std::vector<StarMathToken> scan() {
    while (skip_blanks()) {
      next_token();
      hex_digits();
    }
    add(Kind::kEnd, at_, at_);
    pair_braces();
    return std::move(tokens_);
  }

 private:
  // Moves past spaces, comments and what draws nothing; false at the end.
  bool skip_blanks() {
    while (at_ < command_.size()) {
      size_t next = at_;
      if (command_.substr(at_).starts_with("%%")) {
        at_ = std::min(command_.find('\n', at_), command_.size());
      } else {
        const char32_t c = next_code_point(command_, &next);
        if (!is_space(c) && !draws_nothing(c)) return true;
        at_ = next;
      }
    }
    return false;
  }

  StarMathToken& add(Kind kind, size_t begin, size_t end) {
    StarMathToken& token = tokens_.emplace_back();
    token.kind = kind;
    token.text = command_.substr(begin, end - begin);
    token.begin = begin;
    token.end = end;
    at_ = end;
    return token;
  }

  bool add_keyword(const std::string& key, size_t end) {
    const auto found = keywords().find(key);
    if (found == keywords().end()) return false;
    StarMathToken& token = add(Kind::kKeyword, at_, end);
    token.key = found->first;
    token.group = found->second.group;
    token.latex = found->second.latex;
    return true;
  }

  // The end of the letters from here, and of the digits among them when a
  // name may hold those.
  size_t end_of_name(size_t at, bool digits) const {
    while (at < command_.size()) {
      size_t next = at;
      const char32_t c = next_code_point(command_, &next);
      if (!name_letter(c) && !(digits && c < 0x80 && ascii_digit(static_cast<char>(c)))) {
        break;
      }
      at = next;
    }
    return at;
  }

  // The end of the marks from here, which are drawn on what they follow.
  size_t end_of_marks(size_t at) const {
    for (size_t next = at; next < command_.size(); at = next) {
      if (!combining_mark(next_code_point(command_, &next))) break;
    }
    return at;
  }

  // The end of the letters that go on from here after a mark on one of them.
  size_t end_of_letters(size_t at) const {
    for (size_t end = end_of_marks(at); end > at; end = end_of_marks(at)) {
      at = end_of_name(end, false);
    }
    return at;
  }

  bool digit_at(size_t at) const {
    return at < command_.size() && ascii_digit(command_[at]);
  }

  // The end of the number from here; the same place when there is none. It has
  // one dot, which may be its first or last character, and commas between
  // digits. The core reads several dots at the start as a number too.
  size_t end_of_number() const {
    size_t end = at_;
    if (command_.substr(at_).starts_with("..")) {
      while (end < command_.size() && (command_[end] == '.' || digit_at(end))) end++;
      return end;
    }
    bool dot = false;
    bool digits = false;
    for (; end < command_.size(); end++) {
      if (digit_at(end)) {
        digits = true;
      } else if (command_[end] == '.' && !dot) {
        dot = true;
      } else if (command_[end] != ',' || !digits || !digit_at(end + 1)) {
        break;
      }
    }
    if (!digits) return at_;
    if (end < command_.size() &&
        (command_[end] == 'e' || command_[end] == 'E')) {
      size_t exponent = end + 1;
      const bool sign = exponent < command_.size() &&
                        (command_[exponent] == '+' || command_[exponent] == '-');
      if (sign) exponent++;
      if (digit_at(exponent)) {
        end = exponent;
        while (digit_at(end)) end++;
      } else if (sign) {
        // In front of a sign the letter alone is a part of the number.
        end++;
      }
    }
    return end;
  }

  bool hex_digit_at(size_t at) const {
    return at < command_.size() &&
           std::isxdigit(static_cast<unsigned char>(command_[at])) != 0;
  }

  // The digits after "hex", which the words after them may touch. The core
  // takes every capital and digit there is, and reports an error where those
  // are no hexadecimal number of a colour. The colour is six digits then,
  // which may be small letters, and also where no other digit follows six.
  void hex_digits() {
    const std::string_view key = tokens_.back().key;
    const bool mark = key == "hex" || key == "#";
    const bool of_color = std::exchange(in_color_, key == "color" || (in_color_ && mark));
    if (key != "hex" && !(of_color && mark)) return;
    if (!skip_blanks()) return;
    size_t end = at_;
    bool hexadecimal = true;
    while (digit_at(end) || (end < command_.size() && command_[end] >= 'A' &&
                             command_[end] <= 'Z')) {
      hexadecimal = hexadecimal && hex_digit_at(end);
      end++;
    }
    if (of_color) {
      size_t six = at_;
      while (six < at_ + 6 && hex_digit_at(six)) six++;
      const bool read = hexadecimal && end > at_;
      if (six == at_ + 6 && (!read || !hex_digit_at(six))) {
        end = six;
      } else if (!read) {
        end = at_;
      }
    }
    if (end == at_) return;
    add(Kind::kNumber, at_, end);
    in_color_ = false;
  }

  void quoted_text() {
    const size_t begin = at_;
    size_t end = at_ + 1;
    while (end < command_.size() &&
           (command_[end] != '"' || (end > begin + 1 && command_[end - 1] == '\\'))) {
      end++;
    }
    add(Kind::kText, begin + 1, end);
    at_ = std::min(end + 1, command_.size());
    tokens_.back().begin = begin;
    tokens_.back().end = at_;
  }

  // A backslash makes the bracket after it one that needs no partner, and
  // any other sign itself. In front of anything else it is a backslash.
  void escaped() {
    static constexpr std::array<std::string_view, 6> kSigns = {"(", ")", "[",
                                                               "]", "{", "}"};
    const size_t begin = at_++;
    if (skip_blanks()) {
      const size_t word = end_of_name(at_, false);
      const std::string key = word > at_ ? lowered(command_.substr(at_, word - at_))
                                         : std::string(1, command_[at_]);
      const auto found = keywords().find(key);
      const bool bracket =
          found != keywords().end() &&
          (std::ranges::find(kSigns, key) != kSigns.end() ||
           found->second.group == Group::kLeftBracket ||
           found->second.group == Group::kRightBracket ||
           (found->second.group == Group::kEitherBracket && key != "none"));
      if (bracket) {
        const size_t end = word > at_ ? word : at_ + 1;
        StarMathToken& token = add(Kind::kBracket, begin, end);
        token.latex = found->second.latex;
        return;
      }
    }
    const size_t sign = begin + 1;
    if (sign < command_.size() &&
        std::ispunct(static_cast<unsigned char>(command_[sign])) != 0) {
      add(Kind::kCharacter, sign, sign + 1).begin = begin;
      return;
    }
    add(Kind::kCharacter, begin, begin + 1);
  }

  void next_token() {
    static constexpr std::array<std::string_view, 11> kLongSigns = {
        "<?>", "<<", "<=", "<-", "<>", ">=", ">>", "+-", "-+", "->", "##"};
    const char c = command_[at_];
    if (c == '"') return quoted_text();
    if (c == '\\') return escaped();
    if (c == '%') {
      size_t end = at_ + 1;
      if (end_of_name(end, false) > end) {
        end = end_of_name(end, true);
        while (end + 1 < command_.size() && command_[end] == '.' &&
               end_of_name(end + 1, true) > end + 1) {
          end = end_of_name(end + 1, true);
        }
        const size_t begin = at_;
        add(Kind::kSymbolName, begin + 1, end_of_marks(end)).begin = begin;
        return;
      }
      add(Kind::kCharacter, at_, at_ + 1);
      return;
    }
    if (const size_t end = end_of_number(); end > at_) {
      add(Kind::kNumber, at_, end_of_marks(end));
      return;
    }
    if (const size_t end = end_of_name(at_, false); end > at_) {
      const std::string_view name = command_.substr(at_, end - at_);
      const std::string key = lowered(name);
      // The words that are not the core's own have one spelling.
      const bool own = key != "max" && key != "min";
      // With a mark on its last letter or the next it is no word of the core.
      const size_t whole = end_of_letters(end);
      if (whole == end && (own || key == name) && add_keyword(key, end)) return;
      add(Kind::kIdentifier, at_, whole);
      return;
    }
    for (const std::string_view sign : kLongSigns) {
      if (command_.substr(at_).starts_with(sign)) {
        add_keyword(std::string(sign), at_ + sign.size());
        return;
      }
    }
    if (add_keyword(std::string(1, c), at_ + 1)) return;
    // Script characters side by side are one script.
    size_t end = at_;
    const auto script = script_character(next_code_point(command_, &end));
    for (size_t next = end; script.has_value() && next < command_.size(); end = next) {
      const auto more = script_character(next_code_point(command_, &next));
      if (!more.has_value() || more->kind != script->kind) break;
    }
    add(Kind::kCharacter, at_, script.has_value() ? end : end_of_marks(end));
  }

  // Finds the partner of every brace. A closing one that has none does
  // nothing in a formula and goes.
  void pair_braces() {
    std::vector<size_t> open;
    size_t kept = 0;
    for (size_t i = 0; i < tokens_.size(); i++) {
      const bool closes = tokens_[i].key == "}";
      if (closes && open.empty()) continue;
      if (closes) {
        tokens_[open.back()].partner = kept;
        open.pop_back();
      } else if (tokens_[i].key == "{") {
        open.push_back(kept);
      }
      tokens_[kept] = tokens_[i];
      kept++;
    }
    tokens_.resize(kept);
    for (const size_t i : open) tokens_[i].partner = kept - 1;
  }

  std::string_view command_;
  size_t at_ = 0;
  // Whether nothing but "color" and the marks of a hexadecimal number came
  // before.
  bool in_color_ = false;
  std::vector<StarMathToken> tokens_;
};

}  // namespace

std::vector<StarMathToken> starmath_tokens(std::string_view command) {
  return Scanner(command).scan();
}

std::string unquoted(std::string_view text) {
  std::string out;
  for (size_t i = 0; i < text.size(); i++) {
    if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '"') continue;
    out += text[i];
  }
  return out;
}

}  // namespace grparse::office_fold
