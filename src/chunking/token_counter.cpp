#include "token_counter.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include <tokenizers_c.h>

#include "grparse/json_reader.h"

namespace grparse::chunking {
namespace {

constexpr char32_t kReplacement = 0xFFFD;

// Length of the UTF-8 sequence a lead byte announces; 0 for a byte that
// cannot lead one.
int sequence_length(unsigned char lead) {
  if (lead < 0x80U) return 1;
  if ((lead & 0xE0U) == 0xC0U) return 2;
  if ((lead & 0xF0U) == 0xE0U) return 3;
  if ((lead & 0xF8U) == 0xF0U) return 4;
  return 0;
}

bool is_continuation(unsigned char byte) { return (byte & 0xC0U) == 0x80U; }

// True for the letters of the Latin-1 supplement, the Greek and Coptic
// block's letters, and the Cyrillic blocks. These are the alphabetic ranges
// rule 3 joins into words beyond ASCII.
bool is_extended_letter(char32_t code_point) {
  // Latin-1 supplement: the ordinal indicators, micro sign, and the two
  // accented letter runs (the multiplication and division signs sit inside
  // the range and are symbols, not letters).
  if (code_point == 0x00AA || code_point == 0x00B5 || code_point == 0x00BA) return true;
  if (code_point >= 0x00C0 && code_point <= 0x00FF) {
    return code_point != 0x00D7 && code_point != 0x00F7;
  }
  // Latin Extended-A and Extended-B: the accented and digraph letters the
  // European languages spell with.
  if (code_point >= 0x0100 && code_point <= 0x024F) return true;
  // Greek and Coptic: the letter runs, leaving the reserved slots out.
  if (code_point == 0x0386) return true;
  if (code_point >= 0x0388 && code_point <= 0x03FF) {
    return code_point != 0x038B && code_point != 0x038D && code_point != 0x03A2;
  }
  // Cyrillic and Cyrillic supplement.
  if (code_point >= 0x0400 && code_point <= 0x052F) return true;
  return false;
}

// True for the code points rule 4 counts one apiece: CJK unified ideographs
// (the base block and extension A), the compatibility ideographs, and the
// kana blocks.
bool is_standalone_token(char32_t code_point) {
  if (code_point >= 0x3041 && code_point <= 0x30FF) return true;   // kana
  if (code_point >= 0x3400 && code_point <= 0x4DBF) return true;   // CJK ext A
  if (code_point >= 0x4E00 && code_point <= 0x9FFF) return true;   // CJK unified
  if (code_point >= 0xF900 && code_point <= 0xFAFF) return true;   // compatibility
  return false;
}

bool is_alphanumeric(char32_t code_point) {
  if (code_point < 0x80) {
    return (code_point >= U'0' && code_point <= U'9') ||
           (code_point >= U'A' && code_point <= U'Z') ||
           (code_point >= U'a' && code_point <= U'z');
  }
  return is_extended_letter(code_point);
}

}  // namespace

bool is_wordish_whitespace(char32_t code_point) {
  if (code_point <= 0x20) return true;  // ASCII controls and space
  if (code_point == 0x7F) return true;  // DEL
  switch (code_point) {
    case 0x0085:  // NEL
    case 0x00A0:  // NBSP
    case 0x1680:  // Ogham space mark
    case 0x2028:  // line separator
    case 0x2029:  // paragraph separator
    case 0x202F:  // narrow no-break space
    case 0x205F:  // medium mathematical space
    case 0x3000:  // ideographic space
      return true;
    default:
      break;
  }
  return code_point >= 0x2000 && code_point <= 0x200A;
}

std::vector<char32_t> decode_utf8(std::string_view text) {
  std::vector<char32_t> points;
  points.reserve(text.size());
  std::size_t index = 0;
  while (index < text.size()) {
    const auto lead = static_cast<unsigned char>(text[index]);
    const int length = sequence_length(lead);
    if (length == 0 || index + static_cast<std::size_t>(length) > text.size()) {
      points.push_back(kReplacement);
      ++index;
      continue;
    }
    char32_t value = 0;
    switch (length) {
      case 1: value = lead; break;
      case 2: value = lead & 0x1FU; break;
      case 3: value = lead & 0x0FU; break;
      default: value = lead & 0x07U; break;
    }
    bool valid = true;
    for (int offset = 1; offset < length; ++offset) {
      const auto next = static_cast<unsigned char>(text[index + static_cast<std::size_t>(offset)]);
      if (!is_continuation(next)) {
        valid = false;
        break;
      }
      value = (value << 6) | (next & 0x3FU);
    }
    // Overlong forms, surrogates, and out-of-range values are as malformed as
    // a bad continuation byte and degrade the same way.
    if (!valid || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF) ||
        (length == 2 && value < 0x80) || (length == 3 && value < 0x800) ||
        (length == 4 && value < 0x10000)) {
      points.push_back(kReplacement);
      ++index;
      continue;
    }
    points.push_back(value);
    index += static_cast<std::size_t>(length);
  }
  return points;
}

std::string encode_utf8(const char32_t* begin, const char32_t* end) {
  std::string out;
  out.reserve(static_cast<std::size_t>(end - begin));
  for (const char32_t* point = begin; point != end; ++point) {
    const char32_t value = *point;
    if (value < 0x80) {
      out.push_back(static_cast<char>(value));
    } else if (value < 0x800) {
      out.push_back(static_cast<char>(0xC0U | (value >> 6)));
      out.push_back(static_cast<char>(0x80U | (value & 0x3FU)));
    } else if (value < 0x10000) {
      out.push_back(static_cast<char>(0xE0U | (value >> 12)));
      out.push_back(static_cast<char>(0x80U | ((value >> 6) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | (value & 0x3FU)));
    } else {
      out.push_back(static_cast<char>(0xF0U | (value >> 18)));
      out.push_back(static_cast<char>(0x80U | ((value >> 12) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | ((value >> 6) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | (value & 0x3FU)));
    }
  }
  return out;
}

std::size_t codepoint_length(std::string_view text) {
  return decode_utf8(text).size();
}

int count_tokens(const char32_t* begin, const char32_t* end) {
  int tokens = 0;
  bool inside_word = false;
  for (const char32_t* point = begin; point != end; ++point) {
    const char32_t value = *point;
    if (is_wordish_whitespace(value)) {
      inside_word = false;
      continue;
    }
    if (is_standalone_token(value)) {
      ++tokens;
      inside_word = false;
      continue;
    }
    if (is_alphanumeric(value)) {
      if (!inside_word) {
        ++tokens;
        inside_word = true;
      }
      continue;
    }
    ++tokens;
    inside_word = false;
  }
  return tokens;
}

int count_tokens(std::string_view text) {
  const std::vector<char32_t> points = decode_utf8(text);
  return count_tokens(points.data(), points.data() + points.size());
}

// -- hf/1 -------------------------------------------------------------------

namespace {

std::string models_dir() {
  const char* models = std::getenv("GRPARSE_MODELS_DIR");
  return (models != nullptr && *models != '\0') ? models : "/models";
}

}  // namespace

std::string resolve_hf_tokenizer_path(std::string_view per_request_path) {
  if (!per_request_path.empty()) return std::string(per_request_path);
  if (const char* env = std::getenv("GRPARSE_CHUNK_TOKENIZER");
      env != nullptr && *env != '\0') {
    return env;
  }
  return models_dir() + "/chunk/tokenizer.json";
}

std::string hf_tokenizer_dir() {
  if (const char* env = std::getenv("GRPARSE_TOKENIZER_DIR"); env != nullptr && *env != '\0') {
    return env;
  }
  return models_dir();
}

std::optional<std::filesystem::path> resolve_in_tokenizer_dir(
    const std::filesystem::path& requested) {
  namespace fs = std::filesystem;
  std::error_code error;
  const fs::path dir = fs::canonical(hf_tokenizer_dir(), error);
  if (error) return std::nullopt;
  // An absolute path takes the place of the directory here. Symlinks and ".."
  // resolve before the containment test, so none of them can step outside.
  const fs::path resolved = fs::canonical(dir / requested, error);
  if (error) return std::nullopt;
  const auto [dir_end, _] = std::mismatch(dir.begin(), dir.end(), resolved.begin(), resolved.end());
  if (dir_end != dir.end()) return std::nullopt;
  return resolved;
}

std::optional<std::string> confine_request_tokenizer_path(std::string_view requested) {
  if (requested.empty()) return std::nullopt;
  const std::optional<std::filesystem::path> resolved =
      resolve_in_tokenizer_dir(std::filesystem::path(std::string(requested)));
  std::error_code error;
  if (!resolved.has_value() || !std::filesystem::is_regular_file(*resolved, error) || error) {
    return std::nullopt;
  }
  return resolved->string();
}

namespace {

// A minimal JSON reader, just strict enough to carve the top-level members
// out of a tokenizer.json: strings with escapes, nested objects and arrays,
// and primitive runs. The tokenizers crate parses the result again and
// rejects anything this reader misjudges, so its job is member spans, not
// schema validation.
struct JsonCursor {
  std::string_view text;
  std::size_t pos = 0;

  void skip_ws() {
    while (pos < text.size() &&
           (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == '\r')) {
      ++pos;
    }
  }

  bool consume(char expected) {
    skip_ws();
    if (pos >= text.size() || text[pos] != expected) return false;
    ++pos;
    return true;
  }

  bool skip_string() {
    skip_ws();
    if (pos >= text.size() || text[pos] != '"') return false;
    ++pos;
    while (pos < text.size()) {
      const char c = text[pos++];
      if (c == '"') return true;
      if (c == '\\') {
        if (pos >= text.size()) return false;
        ++pos;
      }
    }
    return false;  // unterminated
  }

  // How deep the values of a member may nest. The tokenizers crate reads no
  // file that nests deeper, and the walk down must not run out of stack.
  static constexpr int kDeepestNesting = 128;

  bool skip_value(int nesting_left = kDeepestNesting) {
    skip_ws();
    if (pos >= text.size()) return false;
    if (text[pos] == '"') return skip_string();
    if ((text[pos] == '{' || text[pos] == '[') && nesting_left == 0) return false;
    if (text[pos] == '{') {
      ++pos;
      if (consume('}')) return true;
      while (true) {
        if (!skip_string() || !consume(':') || !skip_value(nesting_left - 1)) return false;
        if (consume(',')) continue;
        return consume('}');
      }
    }
    if (text[pos] == '[') {
      ++pos;
      if (consume(']')) return true;
      while (true) {
        if (!skip_value(nesting_left - 1)) return false;
        if (consume(',')) continue;
        return consume(']');
      }
    }
    // A primitive: a run that ends at a structural character or whitespace.
    const std::size_t start = pos;
    while (pos < text.size() &&
           std::string_view(" \t\r\n,]}").find(text[pos]) == std::string_view::npos) {
      ++pos;
    }
    return pos > start;
  }
};

grpc::Status invalid_tokenizer_json(std::string_view path, std::string_view why) {
  return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                      "tokenizer file '" + std::string(path) +
                          "' is not one well-formed JSON object: " + std::string(why));
}

}  // namespace

grpc::Status read_tokenizer_file(std::string_view path, std::string* out) {
  // Only a regular file of bounded size is read: a device, a FIFO or a
  // directory would read forever, block, or fail late.
  std::error_code error;
  const std::filesystem::path file{std::string(path)};
  if (!std::filesystem::is_regular_file(file, error) || error) {
    return grpc::Status(
        grpc::StatusCode::INVALID_ARGUMENT,
        "tokenizer file '" + std::string(path) + "' is not a readable regular file");
  }
  const std::uintmax_t size = std::filesystem::file_size(file, error);
  if (error || size > kMaximumTokenizerBytes) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "tokenizer file '" + std::string(path) + "' is larger than " +
                            std::to_string(kMaximumTokenizerBytes >> 20) + " MiB");
  }
  std::ifstream in{file, std::ios::binary};
  if (!in) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "tokenizer file '" + std::string(path) + "' is not readable");
  }
  // Read at most the size measured above, so a file growing underneath
  // cannot push the read past the cap.
  std::string raw(static_cast<std::size_t>(size), '\0');
  in.read(raw.data(), static_cast<std::streamsize>(size));
  raw.resize(static_cast<std::size_t>(in.gcount()));
  if (in.bad()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "tokenizer file '" + std::string(path) + "' failed while reading");
  }
  *out = std::move(raw);
  return grpc::Status::OK;
}

grpc::Status load_hf_tokenizer_json(std::string_view path, std::string* json_out) {
  std::string raw;
  if (grpc::Status read = read_tokenizer_file(path, &raw); !read.ok()) return read;
  return strip_hf_tokenizer_json(raw, path, json_out);
}

grpc::Status strip_hf_tokenizer_json(std::string_view raw, std::string_view path,
                                     std::string* json_out) {
  // The fixed-length padding some published tokenizer.json files ship would
  // count pads instead of text, and an embedded truncation limit would cap
  // every count at the model's window; a chunking counter measures the text
  // it is handed, so both members are stripped before the load.
  JsonCursor cursor{raw};
  if (!cursor.consume('{')) return invalid_tokenizer_json(path, "expected '{'");
  const std::string_view view = raw;
  std::vector<std::string_view> kept;
  if (!cursor.consume('}')) {
    while (true) {
      cursor.skip_ws();
      const std::size_t member_start = cursor.pos;
      if (!cursor.skip_string()) return invalid_tokenizer_json(path, "bad member name");
      // The library knows a member by its name with the escapes resolved.
      const std::string name =
          json::parse(view.substr(member_start, cursor.pos - member_start)).value.string;
      if (!cursor.consume(':')) return invalid_tokenizer_json(path, "missing ':'");
      if (!cursor.skip_value()) return invalid_tokenizer_json(path, "bad member value");
      if (name != "padding" && name != "truncation") {
        kept.push_back(view.substr(member_start, cursor.pos - member_start));
      }
      if (cursor.consume(',')) continue;
      if (!cursor.consume('}')) return invalid_tokenizer_json(path, "missing ',' or '}'");
      break;
    }
  }
  cursor.skip_ws();
  if (cursor.pos != raw.size()) {
    return invalid_tokenizer_json(path, "trailing content after the object");
  }

  std::string out = "{";
  for (std::size_t index = 0; index < kept.size(); ++index) {
    if (index != 0) out.push_back(',');
    out += kept[index];
  }
  out.push_back('}');
  *json_out = std::move(out);
  return grpc::Status::OK;
}

void TokenCounter::Free::operator()(void* tokenizer) const { tokenizers_free(tokenizer); }

grpc::Status TokenCounter::huggingface(std::string_view path, TokenCounter* out) {
  std::string json;
  grpc::Status load = load_hf_tokenizer_json(path, &json);
  if (!load.ok()) return load;
  std::unique_ptr<void, Free> tokenizer(tokenizers_new_from_str(json.data(), json.size()));
  if (tokenizer == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "tokenizer file '" + std::string(path) +
                            "' is not a HuggingFace tokenizer.json");
  }
  out->hf_ = std::move(tokenizer);
  out->rules_ = kHfTokenizerRules;
  return grpc::Status::OK;
}

namespace {

// The tokens of `text`, which must be well-formed UTF-8, with or without
// those the model puts around it. Nothing when the tokenizer cannot encode
// it; the patched library has logged why.
std::optional<int> encoded_length(void* tokenizer, const std::string& text, bool with_special) {
  TokenizerEncodeResult tokens{};
  tokenizers_encode(tokenizer, text.data(), text.size(), with_special ? 1 : 0, &tokens);
  if (tokens.token_ids == nullptr) return std::nullopt;
  const auto length = static_cast<int>(tokens.len);
  tokenizers_free_encode_results(&tokens, 1);
  return length;
}

}  // namespace

int TokenCounter::count(std::string_view text) const {
  if (hf_ == nullptr) return count_tokens(text);
  // The Rust core unwraps a UTF-8 view of the input, so a malformed byte
  // would panic across the FFI boundary and take the server down. Round-trip
  // through this module's codec first: malformed bytes become U+FFFD, the
  // same degradation wordish/1 gives them.
  const std::vector<char32_t> points = decode_utf8(text);
  return count(points.data(), points.data() + points.size());
}

int TokenCounter::count(const char32_t* begin, const char32_t* end) const {
  if (hf_ == nullptr) return count_tokens(begin, end);
  // encode_utf8 output is well-formed by construction.
  const std::optional<int> length =
      encoded_length(hf_.get(), encode_utf8(begin, end), /*with_special=*/false);
  if (!length.has_value()) {
    throw UncountableText(
        "chunking option 'tokenizer': its tokenizer.json cannot encode a text of this document; "
        "most often it lacks a token for one of the letters and its own unknown token too");
  }
  return *length;
}

std::optional<int> TokenCounter::special_tokens() const {
  if (hf_ == nullptr) return 0;
  const std::optional<int> with = encoded_length(hf_.get(), "", /*with_special=*/true);
  const std::optional<int> without = encoded_length(hf_.get(), "", /*with_special=*/false);
  if (!with.has_value() || !without.has_value()) return std::nullopt;
  return *with - *without;
}

}  // namespace grparse::chunking
