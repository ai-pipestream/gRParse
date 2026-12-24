// The chunkers' token counters: the built-in deterministic rule set
// "wordish/1" and the HuggingFace-backed "hf/1". Internal seam of the
// chunking module (src/chunking/*); the service is the only caller besides
// the tests, and the chunking module has no public install surface.
//
// wordish/1 is the default because determinism is the contract: the same
// bytes must count to the same number forever, on every machine, with no
// model file in sight. It is a fixed, fully specified rule over Unicode code
// points:
//
//   1. Decode the input as UTF-8 into code points. A malformed byte is one
//      code point of its own (U+FFFD in effect) and never merges runs.
//   2. Whitespace separates and counts nothing.
//   3. A maximal run of alphanumeric code points counts as ONE token, which
//      is the word rule for alphabetic scripts.
//   4. A CJK ideograph or a kana code point counts as one token by itself
//      and never joins a run, which is the word rule for scripts that do not
//      space their words.
//   5. Every other non-whitespace code point (punctuation, symbols, and any
//      script outside the built-in tables) counts as one token by itself.
//
// Rule 5 is deliberate and has a visible consequence: text in a script the
// table below does not cover (Arabic, Hebrew, Devanagari, Thai, ...) counts
// one token per code point rather than one per word. That over-counts, which
// is the safe direction for a budget, and it stays exactly reproducible.
// Widening the tables would change chunk boundaries, so it must arrive as a
// new rule version ("wordish/2"), never as an edit to this one.
//
// A model's name (hybrid_options.h) counts the way hf/1 does and finds its
// tokenizer.json by that name.
//
// hf/1 counts with a real HuggingFace tokenizer.json through tokenizers-cpp
// (the Rust tokenizers crate behind a C ABI), for callers that need the
// budget measured in the embedding model's own units. The tokenizer file is
// a model, and models are this repo's sanctioned on-disk exception; it is
// resolved in this order:
//
//   1. the request's tokenizer_path option, which must name a regular file
//      inside $GRPARSE_TOKENIZER_DIR (default: the models directory below);
//      a relative path resolves against that directory,
//   2. $GRPARSE_CHUNK_TOKENIZER,
//   3. $GRPARSE_MODELS_DIR/chunk/tokenizer.json ("/models" when the variable
//      is unset, the same default server_config applies).
//
// Whatever the source, only a regular file of at most 64 MiB is read. A
// request's path that fails for any reason (outside the directory, missing,
// not a regular file, too large, unreadable, malformed) is rejected with one
// message, so the option cannot probe the server's filesystem.
//
// The file's own "padding" and "truncation" members are stripped before the
// load: a chunking counter measures the text it is given, and the
// fixed-length padding some published tokenizer.json files ship (docling.rs
// hit this with all-MiniLM-L6-v2) would report the padded length instead of
// the count. Special tokens are never added to the count.
//
// Threading: tokenizers-cpp hands out a mutable handle (its decode cache
// lives inside the instance), so a TokenCounter is never shared across
// threads; each chunk_hybrid call constructs its own. Chunking is not a hot
// path, and the per-call load is the price of never having to think about
// concurrent access.
#ifndef GRPARSE_CHUNKING_TOKEN_COUNTER_H
#define GRPARSE_CHUNKING_TOKEN_COUNTER_H

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <grpcpp/support/status.h>

namespace grparse::chunking {

// The rule-set identifiers validate_hybrid_options accepts, as they appear
// on the wire in a chunk's rules_digest and in a request's tokenizer field.
inline constexpr std::string_view kTokenizerRules = "wordish/1";
inline constexpr std::string_view kHfTokenizerRules = "hf/1";

// Decodes UTF-8 into code points. Any byte that cannot start or continue a
// well-formed sequence becomes U+FFFD, so the decode never loses position
// and never depends on the platform's locale.
std::vector<char32_t> decode_utf8(std::string_view text);

// Re-encodes a code point range as UTF-8.
std::string encode_utf8(const char32_t* begin, const char32_t* end);

// Number of code points in `text`, counted the same way decode_utf8 counts.
std::size_t codepoint_length(std::string_view text);

// The "wordish/1" token count of `text`. See the rules above.
int count_tokens(std::string_view text);

// The same count over already-decoded code points, for callers that decode
// once and measure many candidate spans.
int count_tokens(const char32_t* begin, const char32_t* end);

// True for the code points rule 2 treats as separators: the ASCII controls
// and space, NBSP, the Unicode space marks, and the line/paragraph
// separators.
bool is_wordish_whitespace(char32_t code_point);

// The largest tokenizer.json the loader reads. Published tokenizer files
// run to a few MiB; the cap keeps a misconfigured path from reading a
// device or a huge file into memory.
inline constexpr std::uintmax_t kMaximumTokenizerBytes = std::uintmax_t{64} << 20;

// Resolves the tokenizer.json an hf/1 request counts with, in the order
// documented above. `per_request_path` is the request's tokenizer_path
// option; pass an empty string when the request did not set one. A
// request's path is confined first (confine_request_tokenizer_path).
std::string resolve_hf_tokenizer_path(std::string_view per_request_path);

// The directory a request's tokenizer_path must name a file under:
// $GRPARSE_TOKENIZER_DIR, else $GRPARSE_MODELS_DIR, else "/models". The
// environment overrides (GRPARSE_CHUNK_TOKENIZER and the models default)
// are the operator's and are not confined.
std::string hf_tokenizer_dir();

// The canonical path of what a request names inside hf_tokenizer_dir(), the
// directory itself included: a relative path resolves against the directory,
// and symlinks and ".." resolve before the containment test. Absent for
// anything outside the directory or missing.
std::optional<std::filesystem::path> resolve_in_tokenizer_dir(
    const std::filesystem::path& requested);

// The same for the regular file a request's tokenizer_path names. Absent for
// anything else, with no distinction the caller could report.
std::optional<std::string> confine_request_tokenizer_path(std::string_view requested);

// Reads a file of a tokenizer's model whole. One that is not a regular file,
// is larger than kMaximumTokenizerBytes or is unreadable is an
// INVALID_ARGUMENT naming the file.
grpc::Status read_tokenizer_file(std::string_view path, std::string* out);

// Reads the tokenizer.json at `path` into `json_out` with the top-level
// "padding" and "truncation" members removed (see the header comment). A
// file read_tokenizer_file refuses, or that is not one well-formed JSON
// object, is an INVALID_ARGUMENT naming the file.
grpc::Status load_hf_tokenizer_json(std::string_view path, std::string* json_out);

// Pure counterpart for already-verified bytes. `source_name` is used only in
// diagnostics, with the same error wording as the file loader. Never opens a
// path. json_out owns the stripped JSON on success and is unchanged on failure.
grpc::Status strip_hf_tokenizer_json(std::string_view raw, std::string_view source_name,
                                     std::string* json_out);

// A tokenizer was handed a text it cannot encode: it has no token for one of
// the letters, say, and does not define its unknown token either.
class UncountableText final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// The boundary-deciding counter of the hybrid chunker. The default
// constructor is wordish/1; TokenCounter::huggingface loads hf/1. It moves
// and does not copy, because the hf/1 state is an FFI handle.
class TokenCounter {
 public:
  // wordish/1.
  TokenCounter() = default;

  // Loads the tokenizer.json at `path` (already resolved, see
  // resolve_hf_tokenizer_path) into `out`. A file that does not load is an
  // INVALID_ARGUMENT naming it; the patched tokenizers-cpp reports a parse
  // failure as a null handle rather than aborting the process. A file that
  // loads may still be unable to encode a text; that shows when it counts.
  static grpc::Status huggingface(std::string_view path, TokenCounter* out);

  // The rule-set identifier this counter counts under, for the digest.
  std::string_view rules() const { return rules_; }

  // True for wordish/1, whose at-most-one-token-per-code-point bound is what
  // the oversized split's hard cut by code point count relies on. A
  // byte-level hf/1 tokenizer can spend several tokens on one code point, so
  // the hf/1 cut measures instead.
  bool codepoint_bounded() const { return hf_ == nullptr; }

  // Throws UncountableText. wordish/1 counts everything.
  int count(std::string_view text) const;
  int count(const char32_t* begin, const char32_t* end) const;

  // How many tokens of its own the model puts around every text (CLS and SEP,
  // say). A model's input limit has them in it and count() leaves them out. 0
  // for wordish/1. Nothing when the tokenizer names one it does not define.
  std::optional<int> special_tokens() const;

 private:
  struct Free {
    void operator()(void* tokenizer) const;
  };

  std::string_view rules_ = kTokenizerRules;
  std::unique_ptr<void, Free> hf_;
};

}  // namespace grparse::chunking

#endif
