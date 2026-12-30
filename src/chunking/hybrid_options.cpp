#include "hybrid_options.h"

#include "chunk_engine.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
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

// The longest name the Hub gives a model, an organization and a name of 96
// characters each.
constexpr std::size_t kLongestName = 193;

grpc::Status invalid(std::string message) {
  return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::move(message));
}

// `value` as a refusal repeats it. One longer than any name is left out: a
// client takes some 16 KB of status and reports a longer one as an error of
// its own, without the refusal.
std::string repeated(std::string_view value) {
  return value.size() <= kLongestName ? "'" + std::string(value) + "'" : "the one given";
}

// A file of the model a request counts with.
struct ModelFile {
  fs::path path;
  // The request named it, so it must be inside the tokenizer directory. A
  // path the deployment named may be anywhere.
  bool requested = false;

  // Where the file is, or nothing when the request may not have it.
  std::optional<std::string> resolve() const {
    return requested ? confine_request_tokenizer_path(path.string())
                     : std::optional<std::string>(path.string());
  }

  // Whether the folder has nothing by this name. A link is something,
  // wherever it leads.
  bool absent() const {
    const std::optional<fs::path> folder =
        requested ? resolve_in_tokenizer_dir(path.parent_path()) : path.parent_path();
    std::error_code error;
    return folder.has_value() &&
           fs::symlink_status(*folder / path.filename(), error).type() == fs::file_type::not_found;
  }

  ModelFile beside(std::string_view name) const { return {path.parent_path() / name, requested}; }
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

// Longer than the input of any model that embeds text. A tokenizer that knows
// no limit writes a number far beyond it.
constexpr std::int64_t kLongestInput = 1'000'000;

// A limit, nothing when none is stated, or what is wrong with the one that is.
using Limit = std::expected<std::optional<std::int64_t>, std::string>;

// What `object` states as `member`; null is nothing. Of a member that is written
// twice the last one counts, as for the tools these files are written for.
const json::Value* stated(const json::Value& object, std::string_view member) {
  const json::Value* value = nullptr;
  for (const json::Member& entry : object.members) {
    if (entry.name == member) value = &entry.value;
  }
  return value == nullptr || value->kind == json::Value::Kind::kNull ? nullptr : value;
}

// The limit that `object` states as `member`.
Limit limit_in(const json::Value& object, std::string_view member) {
  using Kind = json::Value::Kind;
  const json::Value* limit = stated(object, member);
  if (limit == nullptr) return std::nullopt;
  // A whole number may be written like any other: 512.0. The tools these files
  // are written for read a double, so what is whole as a double is whole here.
  const double tokens = limit->kind == Kind::kInteger  ? static_cast<double>(limit->integer)
                        : limit->kind == Kind::kNumber ? limit->number
                                                       : 0;
  if (tokens < 1 || tokens != std::trunc(tokens)) {
    return std::unexpected("has a " + std::string(member) + " that is no number of tokens");
  }
  if (tokens > static_cast<double>(kLongestInput)) return std::nullopt;
  return static_cast<std::int64_t>(tokens);
}

// The limit that `config`, one of a model's files, states as `member`. A model
// that reads more than text may state that of its text apart, in `text_config`.
Limit stated_limit(const json::Value& config, std::string_view member) {
  if (config.kind != json::Value::Kind::kObject) return std::unexpected("is not a JSON object");
  const Limit own = limit_in(config, member);
  if (!own.has_value() || own->has_value()) return own;
  const json::Value* text = stated(config, "text_config");
  return text == nullptr ? own : limit_in(*text, member);
}

// The limit that the file `name` beside `tokenizer` states as `member`. A
// file that is not there states none.
Limit limit_beside(const ModelFile& tokenizer, std::string_view name, std::string_view member) {
  const ModelFile config = tokenizer.beside(name);
  if (config.absent()) return std::nullopt;
  const std::string where = "the model's " + std::string(name) + " ";
  const std::optional<std::string> path = config.resolve();
  std::string text;
  if (!path.has_value() || !read_tokenizer_file(*path, &text).ok()) {
    return std::unexpected(where + "cannot be read");
  }
  const json::Parsed parsed = json::parse(text, {.max_depth = 64, .max_values = 1'000'000});
  if (!parsed.ok) {
    return std::unexpected(where + "does not read as JSON: " + parsed.error + " at byte " +
                           std::to_string(parsed.offset));
  }
  Limit limit = stated_limit(parsed.value, member);
  if (!limit.has_value()) return std::unexpected(where + limit.error());
  return limit;
}

// The longest input the model of `tokenizer` takes, its special tokens
// included, or why that is not known.
std::expected<std::int64_t, std::string> input_limit(const ModelFile& tokenizer) {
  const Limit own = limit_beside(tokenizer, "sentence_bert_config.json", "max_seq_length");
  if (!own.has_value()) return std::unexpected(own.error());
  if (own->has_value()) return **own;
  const Limit read = limit_beside(tokenizer, "tokenizer_config.json", "model_max_length");
  if (!read.has_value()) return std::unexpected(read.error());
  if (!read->has_value()) {
    return std::unexpected(
        "the model states no limit up to " + std::to_string(kLongestInput) +
        ", neither as max_seq_length in sentence_bert_config.json nor as model_max_length in "
        "tokenizer_config.json");
  }
  // The tokenizer may read more than the model has positions for.
  const Limit positions = limit_beside(tokenizer, "config.json", "max_position_embeddings");
  if (!positions.has_value()) return std::unexpected(positions.error());
  return std::min(**read, positions->value_or(**read));
}

// The tokenizer.json a request counts with: that of the model it names, its
// own tokenizer_path, or the deployment's.
ModelFile tokenizer_file(const parsev1::HybridChunkerOptions& options) {
  if (options.tokenizer() != kHfTokenizerRules) {
    const std::optional<std::string> folder = model_folder(options.tokenizer());
    // No path at all resolves to no file.
    return {folder.has_value() ? fs::path(*folder) / "tokenizer.json" : fs::path(),
            /*requested=*/true};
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
                   "$GRPARSE_MODELS_DIR) as <organization>--<model>/tokenizer.json, or as "
                   "<model>/tokenizer.json when the name has no organization; " +
                   repeated(options.tokenizer()) + " is none of them");
  }
  if (file.requested) {
    return invalid("chunking option 'tokenizer_path' must name a well-formed tokenizer.json, a "
                   "regular file of at most " +
                   std::to_string(kMaximumTokenizerBytes >> 20) +
                   " MiB, inside the tokenizer directory ($GRPARSE_TOKENIZER_DIR, defaulting to "
                   "$GRPARSE_MODELS_DIR); " +
                   repeated(options.tokenizer_path()) + " does not");
  }
  return invalid("chunking option 'tokenizer' requested hf/1 but its tokenizer.json did not "
                 "load: " +
                 loaded.error_message() +
                 " (resolution order: the request's tokenizer_path inside "
                 "$GRPARSE_TOKENIZER_DIR, then $GRPARSE_CHUNK_TOKENIZER, then "
                 "$GRPARSE_MODELS_DIR/chunk/tokenizer.json with GRPARSE_MODELS_DIR "
                 "defaulting to /models; tried '" +
                 file.path.string() + "')");
}

// Says that the tokenizer the options name turned out to be none when it was
// built. A file of the request's choosing reads like one that is missing; no
// request can do anything about the server's own.
grpc::Status refuse_built(const parsev1::HybridChunkerOptions& options, const ModelFile& file,
                          const grpc::Status& why) {
  if (file.requested) return refuse_tokenizer(options, file, why);
  return grpc::Status(grpc::StatusCode::INTERNAL,
                      "the server's own tokenizer.json for hf/1 does not load: " +
                          why.error_message());
}

// Says that a request without a budget gets none from its model.
grpc::Status refuse_budget(const std::string& why) {
  return invalid(std::string(kNoBudget) + ": " + why);
}

std::string_view tokenizer_of(const parsev1::HybridChunkerOptions& options) {
  return options.has_tokenizer() ? std::string_view(options.tokenizer()) : kTokenizerRules;
}

// What is wrong with the options whatever files the server has.
grpc::Status check(const parsev1::HybridChunkerOptions& options) {
  if (options.has_max_tokens() && options.max_tokens() <= 0) {
    return invalid("chunking option 'max_tokens' must be positive");
  }
  const std::string_view tokenizer = tokenizer_of(options);
  if (!options.tokenizer_path().empty() && tokenizer != kHfTokenizerRules) {
    return invalid("chunking option 'tokenizer_path' is meaningful only with tokenizer \"hf/1\"");
  }
  if (tokenizer == kTokenizerRules && !options.has_max_tokens()) {
    return invalid(std::string(kNoBudget));
  }
  return grpc::Status::OK;
}

}  // namespace

grpc::Status validate_hybrid_options(const parsev1::HybridChunkerOptions& options) {
  // Another engine has its own options to refuse (chunk_engine.h).
  std::shared_ptr<const ChunkEngine> engine;
  if (const grpc::Status selected = select_chunk_engine(options, &engine); !selected.ok()) {
    return selected;
  }
  if (engine) return engine->validate(options);
  if (const grpc::Status checked = check(options); !checked.ok()) return checked;
  if (tokenizer_of(options) == kTokenizerRules) return grpc::Status::OK;
  const ModelFile file = tokenizer_file(options);
  if (const grpc::Status there = load(file, nullptr); !there.ok()) {
    return refuse_tokenizer(options, file, there);
  }
  if (options.has_max_tokens()) return grpc::Status::OK;
  const std::expected<std::int64_t, std::string> limit = input_limit(file);
  return limit.has_value() ? grpc::Status::OK : refuse_budget(limit.error());
}

grpc::Status settle_hybrid_options(parsev1::HybridChunkerOptions* options, TokenCounter* counter) {
  if (const grpc::Status checked = check(*options); !checked.ok()) return checked;
  if (tokenizer_of(*options) == kTokenizerRules) {
    *counter = TokenCounter();
    return grpc::Status::OK;
  }
  const ModelFile file = tokenizer_file(*options);
  if (const grpc::Status loaded = load(file, counter); !loaded.ok()) {
    return refuse_built(*options, file, loaded);
  }
  if (options->has_max_tokens()) return grpc::Status::OK;
  const std::expected<std::int64_t, std::string> limit = input_limit(file);
  if (!limit.has_value()) return refuse_budget(limit.error());
  const std::optional<int> special = counter->special_tokens();
  if (!special.has_value()) {
    return refuse_built(*options, file, invalid("'" + file.path.string() +
                                                "' cannot put its special tokens around a text"));
  }
  const std::int64_t room = *limit - *special;
  if (room <= 0) {
    return refuse_budget("the model takes " + std::to_string(*limit) +
                         " tokens and none of them are left for text");
  }
  options->set_max_tokens(static_cast<int>(room));
  return grpc::Status::OK;
}

}  // namespace grparse::chunking
