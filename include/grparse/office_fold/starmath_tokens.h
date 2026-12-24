// The words and signs of a StarMath command, in the groups of the office
// core's own parser.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace grparse::office_fold {

enum class StarMathKind {
  kEnd,
  kKeyword,     // A word or sign of the language.
  kIdentifier,  // Letters that are no keyword.
  kNumber,
  kText,        // "text", without its quotes.
  kSymbolName,  // %name, without the percent sign.
  kBracket,     // A bracket after a backslash, which needs no partner.
  kCharacter,   // Any other character, or a run of script characters.
};

// What a keyword does.
enum class StarMathGroup {
  kNone,           // Words with a syntax of their own, such as matrix.
  kSymbol,         // Stands for one symbol.
  kRelation,       // Between sums.
  kSum,            // Between products.
  kSign,           // Between products, or in front of an operand.
  kProduct,        // Between operands with their scripts.
  kPower,          // Starts a script.
  kLimit,          // Starts a limit of a large operator.
  kLargeOperator,  // Takes limits and an operand.
  kUnary,          // In front of an operand.
  kAttribute,      // Set over, under or on an operand.
  kFont,           // How an operand is set.
  kFunction,       // The upright name of a function.
  kLeftBracket,
  kRightBracket,
  kEitherBracket,
  kAlignment,
};

struct StarMathToken {
  StarMathKind kind = StarMathKind::kEnd;
  StarMathGroup group = StarMathGroup::kNone;
  // The keyword in the spelling of the table; empty for anything else.
  std::string_view key;
  // The LaTeX the keyword or bracket stands for.
  std::string_view latex;
  // The characters in the command, without quotes and percent sign.
  std::string_view text;
  // Where the token stands in the command.
  size_t begin = 0;
  size_t end = 0;
  // For "{", the index of the "}" that closes it, or the index of the end.
  size_t partner = 0;
};

// The tokens of the command, which must be valid UTF-8 and outlive them. The
// last one is the end.
std::vector<StarMathToken> starmath_tokens(std::string_view command);

// The text between two quotes with its escaped quotes resolved.
std::string unquoted(std::string_view text);

}  // namespace grparse::office_fold
