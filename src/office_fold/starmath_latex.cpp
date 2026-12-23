#include "grparse/office_fold/starmath_latex.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "grparse/office_fold/latex_scripts.h"
#include "grparse/office_fold/latex_symbols.h"
#include "grparse/office_fold/starmath_tokens.h"

namespace grparse::office_fold {

namespace {

using Group = StarMathGroup;
using Kind = StarMathKind;

// How deep groups and operands may nest; what lies deeper stays as written.
constexpr int kMaxFormulaDepth = 200;

// How deep fractions, braces and slashes may nest. The ones past that follow
// in a row, so that a chain of them takes no time or depth of its own.
constexpr int kMaxChainNesting = 64;

bool letters_only(std::string_view latex) {
  return !latex.empty() && std::ranges::all_of(latex, [](char c) {
    return std::isalpha(static_cast<unsigned char>(c)) != 0;
  });
}

// The LaTeX of a keyword: a command stands between spaces.
LatexPiece symbol_piece(std::string_view latex) {
  LatexPiece piece;
  const bool command = latex.size() > 1 && latex.front() == '\\' &&
                       letters_only(latex.substr(1, 1));
  piece.text = command ? " " + std::string(latex) + " " : std::string(latex);
  piece.limits = takes_limits(latex);
  return piece;
}

// The core reads a raised digit after a number as one of its digits, so later
// scripts belong to the whole number. After a name it is a sign of its own.
LatexPiece number_piece(std::string_view digits) {
  LatexPiece piece = as_item(math_piece(digits));
  piece.unit = true;
  return piece;
}

LatexPiece function_piece(const std::string& name) {
  LatexPiece piece;
  piece.text = function_command(name);
  if (piece.text.empty()) {
    piece = wrapped("\\operatorname{", math_piece(name), "}");
  }
  piece.limits = takes_limits(piece.text);
  piece.function = true;
  return piece;
}

// %alpha, %OMEGA, or a symbol of the core's own catalogue.
LatexPiece named_symbol(std::string_view name) {
  static const std::map<std::string_view, std::string_view> kSymbols = {
      {"alpha", "α"}, {"beta", "β"}, {"gamma", "γ"}, {"delta", "δ"},
      {"epsilon", "ϵ"}, {"zeta", "ζ"}, {"eta", "η"}, {"theta", "θ"},
      {"iota", "ι"}, {"kappa", "κ"}, {"lambda", "λ"}, {"mu", "μ"},
      {"nu", "ν"}, {"xi", "ξ"}, {"omicron", "ο"}, {"pi", "π"},
      {"rho", "ρ"}, {"sigma", "σ"}, {"tau", "τ"}, {"upsilon", "υ"},
      {"phi", "ϕ"}, {"chi", "χ"}, {"psi", "ψ"}, {"omega", "ω"},
      {"varepsilon", "ε"}, {"vartheta", "ϑ"}, {"varpi", "ϖ"},
      {"varrho", "ϱ"}, {"varsigma", "ς"}, {"varphi", "φ"},
      {"ALPHA", "Α"}, {"BETA", "Β"}, {"GAMMA", "Γ"}, {"DELTA", "Δ"},
      {"EPSILON", "Ε"}, {"ZETA", "Ζ"}, {"ETA", "Η"}, {"THETA", "Θ"},
      {"IOTA", "Ι"}, {"KAPPA", "Κ"}, {"LAMBDA", "Λ"}, {"MU", "Μ"},
      {"NU", "Ν"}, {"XI", "Ξ"}, {"OMICRON", "Ο"}, {"PI", "Π"},
      {"RHO", "Ρ"}, {"SIGMA", "Σ"}, {"TAU", "Τ"}, {"UPSILON", "Υ"},
      {"PHI", "Φ"}, {"CHI", "Χ"}, {"PSI", "Ψ"}, {"OMEGA", "Ω"},
      {"and", "∧"}, {"or", "∨"}, {"infinite", "∞"}, {"noelement", "∉"},
      {"element", "∈"}, {"strictlylessthan", "≪"},
      {"strictlygreaterthan", "≫"}, {"notequal", "≠"}, {"identical", "≡"},
      {"tendto", "→"}, {"angle", "∠"}, {"perthousand", "‰"}};
  auto found = kSymbols.find(name);
  // An italic symbol has an "i" in front of its name.
  if (found == kSymbols.end() && name.starts_with('i')) {
    found = kSymbols.find(name.substr(1));
  }
  return found == kSymbols.end() ? text_piece(name) : math_piece(found->second);
}

// Reads the grammar of the core's parser (starmath/source/parse5.cxx): each
// level below is the function of that name there, and binds as tightly. What
// the core reports as an error keeps its words here.
class StarMathConverter {
 public:
  explicit StarMathConverter(std::string_view command)
      : command_(command), tokens_(starmath_tokens(command)) {}

  std::string convert() { return closed_text(lines(0)); }

 private:
  // The constructs open around the current token, which decide what ends it.
  struct Scope {
    bool cell = false;     // "#" and "##" end it.
    bool scaled = false;   // "right" ends it.
    bool bracket = false;  // A closing bracket ends it.
    bool limit = false;    // "from" and "to" end it.
  };

  const StarMathToken& token() const { return tokens_[at_]; }
  bool at(Kind kind) const { return token().kind == kind; }
  bool at(Group group) const { return token().group == group; }
  bool at(std::string_view key) const { return token().key == key; }
  void advance() {
    if (token().kind != Kind::kEnd) at_++;
  }
  bool take(std::string_view key) {
    if (!at(key)) return false;
    advance();
    return true;
  }

  // Whether the token ends the expression around it.
  bool closes() const {
    if (token().kind == Kind::kEnd || at("}") || at("newline")) return true;
    if (at("#") || at("##")) return scope_.cell;
    if (at("right")) return scope_.scaled;
    if (at("mline")) return scope_.scaled || scope_.bracket;
    if (at(Group::kLimit)) return scope_.limit;
    return scope_.bracket &&
           (at(Group::kRightBracket) || at(Group::kEitherBracket));
  }

  // What a script with "from" or "to" holds, and whose it is.
  enum class Limits {
    kLoose,     // A relation, unless the construct around it waits for one.
    kOperator,  // A relation, always of the operator in front.
    kLine,      // One operand, of the line behind "evaluate".
  };

  bool at_script(Limits limits = Limits::kLoose) const {
    return (at(Group::kPower) && limits != Limits::kLine) ||
           (at(Group::kLimit) && (limits != Limits::kLoose || !scope_.limit));
  }

  // Characters that are scripts or primes of what they are written after.
  static bool script_characters(const StarMathToken& token) {
    return (token.kind == Kind::kCharacter || token.kind == Kind::kText) &&
           only_script_characters(token.text);
  }
  bool at_script_character() const { return script_characters(token()); }

  // Whether the token stands between two operands.
  bool at_operator() const {
    return at(Group::kRelation) || at(Group::kSum) || at(Group::kProduct);
  }

  // Lines under each other.
  LatexPiece lines(int depth) {
    LatexPiece line = expression(depth);
    if (!at("newline")) return line;
    LatexPiece rows;
    append_row_start(line, &rows.text);
    int nesting = line.nesting;
    while (take("newline")) {
      line = expression(depth);
      rows.text += "\\\\";
      append_row_start(line, &rows.text);
      nesting = std::max(nesting, line.nesting);
    }
    rows.nesting = nesting;
    return environment("aligned", rows);
  }

  static LatexPiece environment(const std::string& name, const LatexPiece& rows) {
    LatexPiece piece;
    piece.text = "\\begin{" + name + "}" + rows.text + "\\end{" + name + "}";
    piece.nesting = rows.nesting + 1;
    piece.unit = false;
    return piece;
  }

  // Relations side by side.
  LatexPiece expression(int depth) {
    LatexPiece out;
    while (!closes()) {
      const size_t before = at_;
      // A group right after the name of a function is its operand, unless it
      // is empty or holds nothing but scripts of the name.
      const bool named = function_end_ == at_;
      while (at(Group::kFont)) skip_font();
      if (named && at("{")) function_operand_ = at_;
      LatexPiece next = relation(depth);
      if (named && (next.text.empty() || (next.hanging != 0 && next.tail == 0))) {
        function_end_ = at_;
      }
      append_piece(std::move(next), &out);
      if (at_ == before) append_piece(literal(), &out);
    }
    return out;
  }

  LatexPiece relation(int depth) {
    LatexPiece out = sum(depth);
    while (at(Group::kRelation)) {
      append_operator(operator_sign(depth), &out);
      append_piece(sum(depth), &out);
    }
    return out;
  }

  LatexPiece sum(int depth) {
    LatexPiece out = product(depth);
    while (at(Group::kSum) || at(Group::kSign)) {
      append_operator(operator_sign(depth), &out);
      append_piece(product(depth), &out);
    }
    return out;
  }

  LatexPiece product(int depth) {
    LatexPiece out = operand(depth);
    for (bool first = true; at(Group::kProduct); first = false) {
      const StarMathToken& sign = token();
      if (sign.key == "boper") {
        advance();
        append_operator(glyph(depth), &out);
        append_piece(operand(depth), &out);
      } else if (sign.key == "over") {
        advance();
        out = fraction(std::move(out), operand(depth), first);
      } else if (sign.key == "wideslash" || sign.key == "widebslash") {
        advance();
        out = slanted(std::move(out), operand(depth), sign, first);
      } else if (sign.key == "overbrace" || sign.key == "underbrace") {
        advance();
        out = labelled(std::move(out), operand(depth), sign);
        function_end_ = std::string::npos;
      } else {
        append_operator(operator_sign(depth), &out);
        append_piece(operand(depth), &out);
      }
    }
    return out;
  }

  // Operands of a product in a row, where nesting one more would go too deep.
  // Several terms need parentheses there; what comes before the sign needs
  // none when it is a row itself.
  static LatexPiece in_a_row(LatexPiece left, std::string_view sign,
                             LatexPiece right, bool first) {
    if (first) left = in_parentheses(std::move(left));
    append_operator(symbol_piece(sign), &left);
    append_piece(in_parentheses(std::move(right)), &left);
    return left;
  }

  static LatexPiece in_parentheses(LatexPiece piece) {
    if (piece.unit || piece.bracketed) return piece;
    LatexPiece out = wrapped("(", piece, ")");
    out.nesting = piece.nesting;
    return out;
  }

  static LatexPiece fraction(LatexPiece above, LatexPiece below, bool first) {
    const int nesting = std::max(above.nesting, below.nesting);
    if (nesting >= kMaxChainNesting) {
      return in_a_row(std::move(above), "/", std::move(below), first);
    }
    LatexPiece out;
    out.text = "\\frac{" + closed_text(above) + "}{" + closed_text(below) + "}";
    out.nesting = nesting + 1;
    out.unit = false;
    return out;
  }

  // Two operands on either side of a slanted line, one raised and one
  // lowered, so that each stays whole.
  static LatexPiece slanted(LatexPiece left, LatexPiece right,
                            const StarMathToken& sign, bool first) {
    const int nesting = std::max(left.nesting, right.nesting);
    if (nesting >= kMaxChainNesting) {
      return in_a_row(std::move(left), sign.latex, std::move(right), first);
    }
    const bool rising = sign.key == "wideslash";
    LatexPiece out;
    out.text = std::string(rising ? "{}^{" : "{}_{") + closed_text(left) + "}" +
               std::string(sign.latex) + (rising ? "_{" : "^{") +
               closed_text(right) + "}";
    out.nesting = nesting + 1;
    out.taken = kBothScripts;
    out.unit = false;
    return out;
  }

  static LatexPiece labelled(LatexPiece base, LatexPiece label,
                             const StarMathToken& sign) {
    const bool above = sign.key == "overbrace";
    const int nesting = std::max(base.nesting, label.nesting);
    LatexPiece script = wrapped(above ? "^{" : "_{", label, "}");
    if (nesting >= kMaxChainNesting) {
      script.hanging = script.taken = above ? kSuperscript : kSubscript;
      if (!label.text.empty()) append_piece(std::move(script), &base);
      return base;
    }
    LatexPiece out = wrapped("\\" + std::string(sign.key) + "{", base, "}");
    out.unit = false;
    if (label.text.empty()) return out;
    out.text += script.text;
    out.nesting = std::max(out.nesting, script.nesting);
    out.taken = kBothScripts;
    return out;
  }

  // An operator, which can have scripts of its own.
  LatexPiece operator_sign(int depth) {
    LatexPiece sign = symbol_piece(token().latex);
    advance();
    if (!at(Group::kPower)) return sign;
    return scripted(std::move(sign), depth);
  }

  // A power with the script characters written after it. The core draws those
  // as characters of their own, so "over" there takes them from the letter
  // they belong to. In LaTeX they stay with it.
  LatexPiece operand(int depth) { return with_characters(power(depth), depth); }

  LatexPiece with_characters(LatexPiece out, int depth) {
    const bool named = function_end_ == at_;
    while (at_script_character()) {
      append_piece(literal(), &out);
      if (!at_script()) continue;
      // In a long chain the scripts get an empty base, which takes no time.
      LatexPiece last;
      if (out.nesting < kMaxChainNesting) last = take_last(&out);
      append_piece(scripted(std::move(last), depth), &out);
    }
    if (named) function_end_ = at_;
    return out;
  }

  // A term with the scripts that follow it.
  LatexPiece power(int depth) {
    const bool of_function = function_operand_ == at_;
    LatexPiece base = term(depth);
    if (of_function && needs_brackets(base)) base = wrapped("(", base, ")");
    if (at_script()) base = scripted(std::move(base), depth);
    if (base.function) function_end_ = at_;
    return base;
  }

  // Whether the group after a function needs brackets to show where it ends.
  // One item with scripts shows that, and so does a fraction or a brace that
  // goes on with the group.
  bool needs_brackets(const LatexPiece& group) const {
    if (group.bracketed || group.hanging != 0 || group.text.empty()) return false;
    if (at_script() || at_script_character()) return !group.unit;
    return !at("over") && !at("wideslash") && !at("widebslash") &&
           !at("overbrace") && !at("underbrace");
  }

  LatexPiece scripted(LatexPiece base, int depth, Limits limits = Limits::kLoose) {
    LatexPiece out;
    LatexScripts scripts;
    int again = 0;
    bool of_limits = false;
    while (at_script(limits)) {
      const bool limit = at(Group::kLimit);
      const std::string_view place = token().latex;
      // The limits of a line stand beside it, not under it.
      std::optional<LatexPiece>& slot =
          script_slot(limits != Limits::kLine ? place : place == "under" ? "_" : "^",
                      &scripts);
      if (slot.has_value()) {
        // A construct around this one may still wait for the limit.
        if (limit && scope_.limit) break;
        // The core has no place for a second script of one kind. It goes to
        // the base with the first one, or in a long chain to an empty one.
        base = with_scripts(std::move(base), std::move(scripts));
        scripts = LatexScripts();
        if (++again > kMaxChainNesting) {
          append_piece(std::move(base), &out);
          base = LatexPiece();
        }
      }
      advance();
      if (!limit) {
        slot = script_operand(depth + 1);
      } else if (limits == Limits::kLine) {
        slot = up_to_limit([&] { return script_operand(depth + 1); });
        of_limits = of_limits || limit_after_scripts();
        if (of_limits) {
          slot = up_to_limit([&] {
            return with_characters(scripted(std::move(*slot), depth + 1), depth + 1);
          });
        }
      } else {
        slot = up_to_limit([&] { return relation(depth + 1); });
      }
      // The function that ends a script has no group after it.
      function_end_ = std::string::npos;
    }
    append_piece(with_scripts(std::move(base), std::move(scripts)), &out);
    return out;
  }

  static std::optional<LatexPiece>& script_slot(std::string_view place,
                                                LatexScripts* scripts) {
    if (place == "_") return scripts->sub;
    if (place == "^") return scripts->super;
    if (place == "under") return scripts->under;
    if (place == "over") return scripts->over;
    return place == "left_" ? scripts->left_sub : scripts->left_super;
  }

  LatexPiece script_operand(int depth) { return term(depth, true); }

  // What is read up to the next limit, which belongs to a construct around it.
  template <typename Read>
  LatexPiece up_to_limit(const Read& read) {
    const Scope around = scope_;
    scope_.limit = true;
    LatexPiece operand = read();
    scope_ = around;
    return operand;
  }

  // Whether the scripts here end at another limit of the line. The core gives
  // a script after a limit to the line and its limits, and has no reading for
  // a limit after that. The scripts are the limit's own then.
  bool limit_after_scripts() const {
    if (scope_.limit) return false;
    const auto word = [this](size_t at) {
      return tokens_[at].kind == Kind::kNumber || tokens_[at].kind == Kind::kIdentifier;
    };
    size_t at = at_;
    while (true) {
      if (script_characters(tokens_[at])) {
        at++;
        continue;
      }
      if (tokens_[at].group != Group::kPower) break;
      // One operand: a group, or a word behind its signs.
      at++;
      while (tokens_[at].group == Group::kSign || tokens_[at].group == Group::kUnary ||
             tokens_[at].group == Group::kAttribute) {
        at++;
      }
      if (tokens_[at].key == "{") at = tokens_[at].partner;
      while (word(at) && word(at + 1) && tokens_[at].end == tokens_[at + 1].begin) at++;
      if (tokens_[at].kind != Kind::kEnd) at++;
    }
    return at > at_ && tokens_[at].group == Group::kLimit;
  }

  // One operand without the scripts after it; empty where an operator or the
  // end of the expression stands in its place.
  LatexPiece term(int depth, bool in_script = false) {
    while (at(Group::kAlignment) || at("nospace") ||
           (at("right") && !scope_.scaled)) {
      advance();
    }
    if (closes() || at_script()) return {};
    if (at_operator()) {
      // A sign may be all there is to a script, as in A^*.
      if (!in_script || token().latex.empty()) return {};
      return literal();
    }
    if (depth > kMaxFormulaDepth) return beyond_depth();
    if (in_script && at_letters()) return word(true);
    switch (token().kind) {
      case Kind::kNumber:
      case Kind::kIdentifier: return word(false);
      case Kind::kKeyword: return keyword(depth);
      case Kind::kText:
      case Kind::kSymbolName:
      case Kind::kBracket:
      case Kind::kCharacter: return literal();
      case Kind::kEnd: break;
    }
    return {};
  }

  // Whether the core reads the token as plain letters or a number. It has no
  // words for the three names here, which are clear in front of an operand
  // but only the letters of a name in a script, as in v_max.
  bool at_letters() const {
    return token().kind == Kind::kNumber || token().kind == Kind::kIdentifier ||
           at("max") || at("min") || at("norm") || at_script_digit();
  }

  // Raised and lowered digits, which are numbers to the core.
  bool at_script_digit() const {
    if (token().kind != Kind::kCharacter) return false;
    size_t at = 0;
    const auto script = script_character(next_code_point(token().text, &at));
    return script.has_value() && script->latex.size() == 1 &&
           std::isalnum(static_cast<unsigned char>(script->latex.front())) != 0;
  }

  // Letters or a number. In a script the core takes the numbers and letters
  // that follow without a space for one operand.
  LatexPiece word(bool in_script) {
    LatexPiece out;
    size_t end = 0;
    do {
      append_piece(at(Group::kFunction) ? function_piece(std::string(token().key))
                   : at(Kind::kNumber)  ? number_piece(token().text)
                                        : math_piece(token().text),
                   &out);
      end = token().end;
      advance();
    } while (in_script && token().begin == end && at_letters());
    return out;
  }

  // The token by itself, whatever it does elsewhere.
  LatexPiece literal() {
    const StarMathToken current = token();
    advance();
    switch (current.kind) {
      case Kind::kText: return quoted_piece(unquoted(current.text));
      case Kind::kSymbolName: return named_symbol(current.text);
      case Kind::kBracket: return symbol_piece(current.latex);
      case Kind::kNumber: return number_piece(current.text);
      case Kind::kIdentifier:
      case Kind::kCharacter: return math_piece(current.text);
      case Kind::kKeyword: return literal_keyword(current);
      case Kind::kEnd: break;
    }
    return {};
  }

  static LatexPiece literal_keyword(const StarMathToken& word) {
    // What these stand for in the table is no symbol of its own.
    const bool symbol = word.group != Group::kPower && word.group != Group::kLimit &&
                        word.group != Group::kAttribute;
    if (symbol && !word.latex.empty()) return symbol_piece(word.latex);
    if (word.key == "<?>" || word.key == "none") return {};
    return letters_only(word.text) ? text_piece(word.text)
                                   : as_item(math_piece(word.text));
  }

  // Too deep to follow: a group stays as its source, anything else as itself.
  LatexPiece beyond_depth() {
    if (take("left")) return {};
    if (!at("{")) return literal();
    const size_t begin = token().begin;
    at_ = token().partner;
    const size_t end = token().end;
    advance();
    return text_piece(command_.substr(begin, end - begin));
  }

  LatexPiece keyword(int depth) {
    switch (token().group) {
      case Group::kSign: return signed_operand(depth);
      case Group::kUnary: return unary(depth);
      case Group::kLargeOperator: return large_operator(depth);
      case Group::kAttribute: {
        const std::string open = std::string(token().latex) + "{";
        advance();
        return wrapped(open, power(depth + 1), "}");
      }
      case Group::kFont:
        while (at(Group::kFont)) skip_font();
        return power(depth + 1);
      case Group::kFunction: return function(depth);
      case Group::kLeftBracket: return bracket(depth);
      case Group::kEitherBracket:
        return at("none") ? literal() : bracket(depth);
      case Group::kNone: return construct(depth);
      default: return literal();
    }
  }

  // The words with a syntax of their own.
  LatexPiece construct(int depth) {
    if (at("{")) return group(depth);
    if (at("left")) return scaled_brackets(depth);
    if (at("stack") || at("matrix")) return grid(depth);
    if (take("frac")) {
      LatexPiece above = sum(depth + 1);
      return fraction(std::move(above), sum(depth + 1), true);
    }
    if (take("binom")) {
      const LatexPiece above = sum(depth + 1);
      const LatexPiece below = sum(depth + 1);
      LatexPiece out;
      out.text = "\\genfrac{}{}{0pt}{}{" + closed_text(above) + "}{" +
                 closed_text(below) + "}";
      out.nesting = std::max(above.nesting, below.nesting) + 1;
      out.unit = false;
      return out;
    }
    if (take("evaluate")) {
      LatexPiece out = wrapped(
          "\\left.", up_to_limit([&] { return operand(depth + 1); }), "\\right|");
      if (!at(Group::kLimit)) return out;
      out = scripted(std::move(out), depth, Limits::kLine);
      // A later script in the place of a limit that is not there would be it.
      out.taken = kBothScripts;
      return out;
    }
    if (at("hex")) {
      const std::string_view name = token().text;
      advance();
      return at(Kind::kNumber) ? word(false) : text_piece(name);
    }
    return literal();
  }

  // What stands between braces, which are no part of the formula.
  LatexPiece group(int depth) {
    const Scope around = std::exchange(scope_, Scope());
    advance();
    LatexPiece inside = lines(depth + 1);
    take("}");
    scope_ = around;
    return as_item(std::move(inside));
  }

  LatexPiece signed_operand(int depth) {
    LatexPiece out;
    append_operator(operator_sign(depth), &out);
    append_piece(power(depth + 1), &out);
    out.unit = false;
    return out;
  }

  LatexPiece unary(int depth) {
    if (at("neg")) return signed_operand(depth);
    if (at("fact")) {
      LatexPiece sign = operator_sign(depth);
      LatexPiece out = power(depth + 1);
      append_piece(std::move(sign), &out);
      out.unit = false;
      return as_item(std::move(out));
    }
    if (take("uoper")) {
      LatexPiece out;
      append_operator(glyph(depth), &out);
      append_piece(power(depth + 1), &out);
      out.unit = false;
      return out;
    }
    if (take("abs")) return wrapped("\\left|", power(depth + 1), "\\right|");
    if (take("norm")) return wrapped("\\left\\|", power(depth + 1), "\\right\\|");
    std::string open = "\\sqrt";
    int nesting = 0;
    if (take("nroot")) {
      const LatexPiece piece = operand(depth + 1);
      std::string degree = closed_text(piece);
      nesting = piece.nesting;
      // Inside a row the cell marks of a matrix need a group that stays.
      if (degree.contains('&')) degree = "{" + degree + "}";
      // The first closing bracket would end the degree, and readers drop the
      // braces of an argument that starts and ends in one.
      if (degree.contains(']') || degree.starts_with('{')) {
        open += "[{" + degree + "}]";
      } else if (!degree.empty()) {
        open += "[" + degree + "]";
      }
    } else {
      advance();
    }
    LatexPiece out = wrapped(open + "{", power(depth + 1), "}");
    out.nesting = std::max(out.nesting, nesting + 1);
    out.unit = false;
    return out;
  }

  // The sign of an operator the command brings along: one token, or a group.
  // A single character is that character, not the operator it writes.
  LatexPiece glyph(int depth) {
    if (at("{")) return depth > kMaxFormulaDepth ? beyond_depth() : group(depth + 1);
    if (closes()) return {};
    if (token().kind != Kind::kKeyword || token().text.size() != 1) return literal();
    LatexPiece sign = math_piece(token().text);
    advance();
    return sign;
  }

  // Limits belong to the operator in front of them, before its operand.
  LatexPiece large_operator(int depth) {
    LatexPiece out;
    if (take("oper")) {
      out = glyph(depth);
    } else {
      out = literal();
    }
    if (at_script(Limits::kOperator)) {
      out = scripted(std::move(out), depth, Limits::kOperator);
    } else {
      out.text = std::string(trim_latex(out.text)) + " ";
      out.limits = false;
    }
    append_piece(power(depth + 1), &out);
    out.unit = false;
    return out;
  }

  // The name of a function. The core gives it no operand.
  LatexPiece function(int depth) {
    if (!take("func")) {
      const std::string name(token().key);
      advance();
      return function_piece(name);
    }
    if (closes()) return {};
    if (at("{")) {
      LatexPiece name = group(depth + 1);
      if (letters_only(name.text)) return function_piece(name.text);
      name.function = true;
      return name;
    }
    const StarMathToken name = token();
    const bool named = name.kind == Kind::kIdentifier ||
                       (name.kind == Kind::kKeyword && letters_only(name.text));
    LatexPiece out = literal();
    if (named) out = function_piece(std::string(name.text));
    out.function = true;
    return out;
  }

  // A bracket with everything up to a closing one. The core wants the partner
  // of the first; a half-open interval has another.
  LatexPiece bracket(int depth) {
    const StarMathToken open = token();
    const Scope around = scope_;
    LatexPiece out = literal();
    scope_.bracket = true;
    scope_.limit = false;
    append_piece(expression(depth + 1), &out);
    while (at("mline")) {
      append_operator(literal(), &out);
      append_piece(expression(depth + 1), &out);
    }
    scope_ = around;
    out.function = false;
    if (!at(Group::kRightBracket) && !at(Group::kEitherBracket)) {
      out.unit = false;
      return out;
    }
    const StarMathToken close = token();
    LatexPiece sign = literal();
    if (sign.text.empty()) return out;
    append_operator(std::move(sign), &out);
    out.tail = 0;
    out.taken = 0;
    out.unit = true;
    out.bracketed = brackets_match(open.key, close.key);
    return out;
  }

  static bool brackets_match(std::string_view open, std::string_view close) {
    if (open == "(") return close == ")";
    if (open == "[") return close == "]";
    return open == close ||
           (open.starts_with('l') && close.starts_with('r') &&
            open.substr(1) == close.substr(1));
  }

  // Brackets as high as what they enclose.
  LatexPiece scaled_brackets(int depth) {
    advance();
    const std::string open = fence();
    std::string body;
    const Scope around = scope_;
    scope_.scaled = true;
    scope_.bracket = scope_.limit = false;
    int nesting = 0;
    while (true) {
      const LatexPiece inside = lines(depth + 1);
      join_latex(closed_text(inside), &body);
      nesting = std::max(nesting, inside.nesting);
      if (!take("mline")) break;
      body += " \\middle| ";
    }
    scope_ = around;
    // Every \left needs its \right, also where the command breaks off.
    const std::string close = take("right") ? fence() : ".";
    const size_t open_gap = open.find("\\!");
    const size_t close_gap = close.find("\\!");
    LatexPiece out;
    if (open_gap == std::string::npos && close_gap == std::string::npos) {
      out.text = "\\left" + open;
      join_latex(body, &out.text);
      join_latex("\\right" + close, &out.text);
    } else {
      // A double bracket is two signs, each of them in a pair of its own.
      out.text = open_gap == std::string::npos
                     ? "\\left" + open + "\\left."
                     : "\\left" + open.substr(0, open_gap) + "\\!\\left" +
                           open.substr(open_gap + 2);
      join_latex(body, &out.text);
      join_latex(close_gap == std::string::npos
                     ? "\\right.\\right" + close
                     : "\\right" + close.substr(0, close_gap) + "\\!\\right" +
                           close.substr(close_gap + 2),
                 &out.text);
    }
    out.nesting = nesting + 1;
    out.bracketed = true;
    return out;
  }

  // The delimiter after "left" or "right"; a dot, which draws nothing, where
  // no bracket follows.
  std::string fence() {
    static const std::map<std::string_view, std::string_view> kSigns = {
        {"|", "|"}, {"<", "\\langle"}, {">", "\\rangle"}, {"/", "/"},
        {"∣", "|"}, {"‖", "\\|"}, {"∥", "\\|"}, {"⌈", "\\lceil"},
        {"⌉", "\\rceil"}, {"⌊", "\\lfloor"}, {"⌋", "\\rfloor"},
        {"⟨", "\\langle"}, {"⟩", "\\rangle"}, {"〈", "\\langle"},
        {"⟦", "[\\!["}, {"⟧", "]\\!]"}, {"〉", "\\rangle"}, {"\u2329", "\\langle"}, {"\u232a", "\\rangle"}};
    const StarMathToken& next = token();
    std::string_view latex;
    if (at(Group::kLeftBracket) || at(Group::kRightBracket) ||
        at(Group::kEitherBracket) || next.kind == Kind::kBracket) {
      latex = next.latex.empty() ? "." : next.latex;
    } else if (const auto found = kSigns.find(next.text);
               found != kSigns.end() && next.kind != Kind::kText) {
      latex = found->second;
    }
    if (latex.empty()) return ".";
    advance();
    return std::string(latex);
  }

  // The cells of "stack" under each other, those of "matrix" in rows.
  LatexPiece grid(int depth) {
    const bool matrix = at("matrix");
    LatexPiece name = literal();
    if (!at("{")) return name;
    const Scope around = std::exchange(scope_, Scope());
    scope_.cell = true;
    LatexPiece rows;
    LatexPiece cell;
    bool starts_row = true;
    int cells = 0;
    do {
      const bool beside = matrix && at("#");
      if (cells > 0) rows.text += beside ? "&" : "\\\\";
      starts_row = cells == 0 || !beside;
      advance();
      cell = lines(depth + 1);
      if (starts_row) {
        append_row_start(cell, &rows.text);
      } else {
        rows.text += closed_text(cell);
      }
      rows.nesting = std::max(rows.nesting, cell.nesting);
      cells++;
    } while (at("#") || at("##"));
    take("}");
    scope_ = around;
    if (matrix) return environment("matrix", rows);
    return cells == 1 ? cell : environment("aligned", rows);
  }

  // A colour, a size or a font: how a formula is set, not what it says.
  void skip_font() {
    const std::string_view key = token().key;
    advance();
    if (key == "size") {
      const size_t sign = at_;
      if (at("+") || at("-") || at("*") || at("/")) advance();
      if (!skip_number()) at_ = sign;
    } else if (key == "font") {
      const std::string name = lowered(token().text);
      if (name == "serif" || name == "sans" || name == "fixed") advance();
    } else if (key == "color") {
      skip_color();
    }
  }

  void skip_color() {
    if (at("hex") || at("#")) {
      while (at("hex") || at("#")) advance();
      skip_number();
      return;
    }
    if (!at_color_name()) return;
    const std::string name = lowered(token().text);
    advance();
    if (name == "dvip" && at_color_name()) advance();
    const int values = name == "rgb" ? 3 : name == "rgba" ? 4 : 0;
    for (int i = 0; i < values && skip_number(); i++) {
      if (i + 1 < values && token().text == ",") advance();
    }
  }

  // The one colour that is a function elsewhere is tan.
  bool at_color_name() const {
    return token().kind == Kind::kIdentifier || at("tan");
  }

  static std::string lowered(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
  }

  // A number of a size or a colour, with a dot at its end.
  bool skip_number() {
    if (!at(Kind::kNumber)) return false;
    const size_t end = token().end;
    advance();
    if (token().begin == end && token().text == ".") advance();
    return true;
  }

  std::string_view command_;
  std::vector<StarMathToken> tokens_;
  size_t at_ = 0;
  // Where the name of a function and its scripts ended last, also where the
  // name is the operand of what stands before it.
  size_t function_end_ = std::string::npos;
  // The group that stands there.
  size_t function_operand_ = std::string::npos;
  Scope scope_;
};

}  // namespace

std::string starmath_to_latex(std::string_view command) {
  const std::string clean = clean_utf8(command);
  return StarMathConverter(clean).convert();
}

}  // namespace grparse::office_fold
