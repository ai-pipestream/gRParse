#include "hybrid_options.h"

#include <algorithm>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "grparse/json_reader.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace grparse::chunking {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kNoBudget = "hybrid chunking requires chunking option 'max_tokens'";

grpc::Status invalid(std::string message) {
  return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::move(message));
}

// A file of the model a request counts with.
struct ModelFile {
  std::string path;
  // The request named it, so it must be inside the tokenizer directory. A
  // path the deployment named may be anywhere.
  bool requested = false;

  // Where the file is, or nothing when the request may not have it.
  std::optional<std::string> resolve() const {
    return requested ? confine_request_tokenizer_path(path) : std::optional<std::string>(path);
  }

  ModelFile beside(std::string_view name) const {
    return {(fs::path(path).parent_path() / name).string(), requested};
  }
};

// The folder that holds a Hub model's files in a directory of several, or
// nothing for a name the Hub gives no model: it takes a name, or an
// organization and a name, of letters, digits, '-', '_' and '.', each
// starting and ending with a letter, a digit or '_', with no "--" and no
// "..", and not ending in ".git". Two names never share a folder.
std::optional<std::string> model_folder(std::string_view name) {
  const auto word = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
  };
  const auto well_formed = [&word](std::string_view part) {
    return !part.empty() && part.size() <= 96 && word(part.front()) && word(part.back()) &&
           std::ranges::all_of(part, [&word](char c) { return word(c) || c == '-' || c == '.'; });
  };
  if (name.contains("--") || name.contains("..") || name.ends_with(".git")) return std::nullopt;
  const size_t slash = name.find('/');
  if (slash == std::string_view::npos) {
    return well_formed(name) ? std::optional<std::string>(name) : std::nullopt;
  }
  const std::string_view organization = name.substr(0, slash);
  const std::string_view model = name.substr(slash + 1);
  if (!well_formed(organization) || !well_formed(model)) return std::nullopt;
  return std::string(organization) + "--" + std::string(model);
}

// Longer than any model's input. A tokenizer that states no limit of its own
// writes a number far beyond it.
constexpr std::int64_t kLongestInput = 1'000'000;

// The longest input the model of `tokenizer` takes, its special tokens
// included, or why that is not known.
std::expected<std::int64_t, std::string> input_limit(const ModelFile& tokenizer) {
  struct Statement {
    std::string_view file;
    std::string_view member;
  };
  for (const auto& [file, member] :
       {Statement{"sentence_bert_config.json", "max_seq_length"},
        Statement{"tokenizer_config.json", "model_max_length"}}) {
    const std::string where = "the model's " + std::string(file);
    const std::optional<std::string> path = tokenizer.beside(file).resolve();
    std::error_code error;
    const bool there = path.has_value() && fs::exists(*path, error);
    if (error) return std::unexpected(where + " cannot be read: " + error.message());
    if (!there) continue;
    std::string text;
    if (!read_tokenizer_file(*path, &text).ok()) return std::unexpected(where + " cannot be read");
    const json::Parsed parsed = json::parse(text, {.max_depth = 64, .max_values = 1'000'000});
    if (!parsed.ok) {
      return std::unexpected(where + " is not JSON: " + parsed.error + " at byte " +
                             std::to_string(parsed.offset));
    }
    const json::Value* limit = parsed.value.find(member);
    if (limit != nullptr && limit->kind == json::Value::Kind::kInteger && limit->integer > 0 &&
        limit->integer <= kLongestInput) {
      return limit->integer;
    }
  }
  return std::unexpected(
      "the model states no limit, neither as max_seq_length in sentence_bert_config.json nor as "
      "model_max_length in tokenizer_config.json");
}

// How many tokens of text fit into the model's input.
std::expected<int, std::string> room_for_text(const ModelFile& tokenizer,
                                              const TokenCounter& counter) {
  const std::expected<std::int64_t, std::string> limit = input_limit(tokenizer);
  if (!limit.has_value()) return std::unexpected(limit.error());
  const std::int64_t room = *limit - counter.special_tokens();
  if (room <= 0) {
    return std::unexpected("the model takes " + std::to_string(*limit) +
                           " tokens and none of them are left for text");
  }
  return static_cast<int>(room);
}

// The tokenizer.json a request counts with: that of the model it names, its
// own tokenizer_path, or the deployment's.
ModelFile tokenizer_file(const parsev1::HybridChunkerOptions& options) {
  if (options.tokenizer() != kHfTokenizerRules) {
    const std::optional<std::string> folder = model_folder(options.tokenizer());
    // No path at all resolves to no file.
    return {folder.has_value() ? *folder + "/tokenizer.json" : std::string(), /*requested=*/true};
  }
  if (!options.tokenizer_path().empty()) return {options.tokenizer_path(), /*requested=*/true};
  return {resolve_hf_tokenizer_path(std::string_view()), /*requested=*/false};
}

// Loads `file` into `counter`. Without one it only checks that the file is
// there to load, and leaves out building the tokenizer, the slow part.
grpc::Status load(const ModelFile& file, TokenCounter* counter) {
  const std::optional<std::string> path = file.resolve();
  if (!path.has_value()) return invalid("no such file in the tokenizer directory");
  if (counter != nullptr) return TokenCounter::huggingface(*path, counter);
  std::string json;
  return load_hf_tokenizer_json(*path, &json);
}

// Says that the tokenizer the options name did not load. Every way a file
// the request names can fail reads the same, so the options are no probe of
// the server's filesystem.
grpc::Status refuse_tokenizer(const parsev1::HybridChunkerOptions& options, const ModelFile& file,
                              const grpc::Status& loaded) {
  if (options.tokenizer() != kHfTokenizerRules) {
    return invalid("chunking option 'tokenizer' must be one of: " + std::string(kTokenizerRules) +
                   ", " + std::string(kHfTokenizerRules) +
                   ", or the name of a Hugging Face model whose tokenizer.json is in the "
                   "tokenizer directory ($GRPARSE_TOKENIZER_DIR, defaulting to "
                   "$GRPARSE_MODELS_DIR) as <organization>--<model>/tokenizer.json; '" +
                   options.tokenizer() + "' is none of them");
  }
  if (file.requested) {
    return invalid("chunking option 'tokenizer_path' must name a well-formed tokenizer.json, a "
                   "regular file of at most " +
                   std::to_string(kMaximumTokenizerBytes >> 20) +
                   " MiB, inside the tokenizer directory ($GRPARSE_TOKENIZER_DIR, defaulting to "
                   "$GRPARSE_MODELS_DIR); '" +
                   options.tokenizer_path() + "' does not");
  }
  return invalid("chunking option 'tokenizer' requested hf/1 but its tokenizer.json did not "
                 "load: " +
                 loaded.error_message() +
                 " (resolution order: the request's tokenizer_path inside "
                 "$GRPARSE_TOKENIZER_DIR, then $GRPARSE_CHUNK_TOKENIZER, then "
                 "$GRPARSE_MODELS_DIR/chunk/tokenizer.json with GRPARSE_MODELS_DIR "
                 "defaulting to /models; tried '" +
                 file.path + "')");
}

}  // namespace

grpc::Status settle_hybrid_options(parsev1::HybridChunkerOptions* options, TokenCounter* counter) {
  const bool budgeted = options->has_max_tokens();
  if (budgeted && options->max_tokens() <= 0) {
    return invalid("chunking option 'max_tokens' must be positive");
  }
  const std::string_view tokenizer =
      options->has_tokenizer() ? std::string_view(options->tokenizer()) : kTokenizerRules;
  if (!options->tokenizer_path().empty() && tokenizer != kHfTokenizerRules) {
    return invalid("chunking option 'tokenizer_path' is meaningful only with tokenizer \"hf/1\"");
  }
  if (tokenizer == kTokenizerRules) {
    if (!budgeted) return invalid(std::string(kNoBudget));
    if (counter != nullptr) *counter = TokenCounter();
    return grpc::Status::OK;
  }
  const ModelFile file = tokenizer_file(*options);
  TokenCounter loaded_counter;
  TokenCounter* const wanted = counter != nullptr || !budgeted ? &loaded_counter : nullptr;
  if (const grpc::Status loaded = load(file, wanted); !loaded.ok()) {
    return refuse_tokenizer(*options, file, loaded);
  }
  if (!budgeted) {
    const std::expected<int, std::string> room = room_for_text(file, loaded_counter);
    if (!room.has_value()) return invalid(std::string(kNoBudget) + ": " + room.error());
    options->set_max_tokens(*room);
  }
  if (counter != nullptr) *counter = std::move(loaded_counter);
  return grpc::Status::OK;
}

grpc::Status validate_hybrid_options(const parsev1::HybridChunkerOptions& options) {
  parsev1::HybridChunkerOptions settled = options;
  return settle_hybrid_options(&settled);
}

}  // namespace grparse::chunking
