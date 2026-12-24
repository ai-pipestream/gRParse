// What a hybrid request counts with when it names a model, and the budget a
// model's tokenizer gives when the request states none
// (src/chunking/hybrid_options.h). The model is the committed tiny tokenizer
// with the two tokens a BERT model puts around every text.
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "../src/chunking/chunker.h"
#include "../src/chunking/hybrid_options.h"
#include "../src/chunking/token_counter.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace fs = std::filesystem;

using grparse::chunking::settle_hybrid_options;
using grparse::chunking::TokenCounter;
using grparse::chunking::validate_hybrid_options;
using grparse_test::require;
using grparse_test::require_equal;

namespace {

constexpr std::string_view kModel = "acme/tiny-embedder";
constexpr std::string_view kFolder = "acme--tiny-embedder";
constexpr std::string_view kLimit = "sentence_bert_config.json";
constexpr std::string_view kFallbackLimit = "tokenizer_config.json";

std::string read(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  require(in.good(), "the fixture opens: " + path.string());
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// `text` with its one `from` changed to `to`.
std::string changed(std::string text, std::string_view from, std::string_view to) {
  const size_t at = text.find(from);
  require(at != std::string::npos && text.find(from, at + 1) == std::string::npos,
          "the fixture has this once: " + std::string(from));
  return text.replace(at, from.size(), to);
}

// The committed tokenizer, which adds nothing to a text.
std::string plain_tokenizer() {
  const char* data = std::getenv("GRPARSE_TEST_DATA_DIR");
  require(data != nullptr, "GRPARSE_TEST_DATA_DIR must point at tests/data");
  return read(fs::path(data) / "chunk_tokenizer_tiny.json");
}

// The same with [CLS] and [SEP] put around every text.
std::string tokenizer_with_special_tokens() {
  constexpr std::string_view kAround = R"("post_processor": {
    "type": "TemplateProcessing",
    "single": [
      {"SpecialToken": {"id": "[CLS]", "type_id": 0}},
      {"Sequence": {"id": "A", "type_id": 0}},
      {"SpecialToken": {"id": "[SEP]", "type_id": 0}}
    ],
    "pair": [
      {"SpecialToken": {"id": "[CLS]", "type_id": 0}},
      {"Sequence": {"id": "A", "type_id": 0}},
      {"SpecialToken": {"id": "[SEP]", "type_id": 0}},
      {"Sequence": {"id": "B", "type_id": 1}},
      {"SpecialToken": {"id": "[SEP]", "type_id": 1}}
    ],
    "special_tokens": {
      "[CLS]": {"id": "[CLS]", "ids": [27], "tokens": ["[CLS]"]},
      "[SEP]": {"id": "[SEP]", "ids": [28], "tokens": ["[SEP]"]}
    }
  })";
  return changed(plain_tokenizer(), R"("post_processor": null)", kAround);
}

// The tokenizer directory of one case, empty but for what the case writes,
// and a directory beside it that is out of a request's reach.
class TokenizerDirectory {
 public:
  TokenizerDirectory() {
    fs::remove_all(root_);
    fs::create_directories(root());
    fs::create_directories(outside());
    setenv("GRPARSE_TOKENIZER_DIR", root().c_str(), 1);
    unsetenv("GRPARSE_CHUNK_TOKENIZER");
    unsetenv("GRPARSE_MODELS_DIR");
  }
  ~TokenizerDirectory() {
    std::error_code ignored;  // The next run starts by removing it.
    fs::remove_all(root_, ignored);
  }
  TokenizerDirectory(const TokenizerDirectory&) = delete;
  TokenizerDirectory& operator=(const TokenizerDirectory&) = delete;

  fs::path root() const { return root_ / "tokenizers"; }
  fs::path outside() const { return root_ / "outside"; }

  fs::path write(const fs::path& name, std::string_view content) const {
    const fs::path path = root() / name;
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
    return path;
  }

  // Puts the tokenizer into `folder` with one file beside it.
  fs::path model(const fs::path& folder, std::string_view config, std::string_view content) const {
    write(folder / config, content);
    return write(folder / "tokenizer.json", tokenizer_with_special_tokens());
  }

 private:
  fs::path root_ =
      fs::temp_directory_path() / std::format("grparse-hybrid-options-{}", ::getpid());
};

parsev1::HybridChunkerOptions counting_with(std::string_view tokenizer) {
  parsev1::HybridChunkerOptions options;
  options.set_tokenizer(tokenizer);
  return options;
}

parsev1::HybridChunkerOptions within(int max_tokens, parsev1::HybridChunkerOptions options) {
  options.set_max_tokens(max_tokens);
  return options;
}

parsev1::HybridChunkerOptions counting_with_file(std::string_view path) {
  parsev1::HybridChunkerOptions options = counting_with("hf/1");
  options.set_tokenizer_path(path);
  return options;
}

// The budget `options` settle on.
int budget(parsev1::HybridChunkerOptions options) {
  const grpc::Status validated = validate_hybrid_options(options);
  require(validated.ok(), "the options are valid: " + validated.error_message());
  TokenCounter counter;
  const grpc::Status status = settle_hybrid_options(&options, &counter);
  require(status.ok(), "the options settle: " + status.error_message());
  require(options.has_max_tokens(), "settled options state their budget");
  require(validate_hybrid_options(options).ok(), "settled options are valid options");
  return options.max_tokens();
}

// What a request with `options` is told before its document is parsed.
std::string refusal(parsev1::HybridChunkerOptions options) {
  const grpc::Status validated = validate_hybrid_options(options);
  require(validated.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "the options are refused as INVALID_ARGUMENT: " + validated.error_message());
  TokenCounter counter;
  const grpc::Status settled = settle_hybrid_options(&options, &counter);
  require(settled.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "and would be refused later too: " + settled.error_message());
  require_equal(settled.error_message(), validated.error_message(), "with the same words");
  return validated.error_message();
}

// What becomes of options that only turn out not to work when the tokenizer
// is built. The check before the parse runs on the thread a call arrives on
// and leaves building it to the worker, so it lets these pass.
grpc::Status refusal_when_built(parsev1::HybridChunkerOptions options) {
  const grpc::Status validated = validate_hybrid_options(options);
  require(validated.ok(), "the tokenizer is not built to check a request: " +
                              validated.error_message());
  TokenCounter counter;
  const grpc::Status settled = settle_hybrid_options(&options, &counter);
  require(!settled.ok(), "the options do not settle");
  return settled;
}

// `message` with the value it repeats taken out.
std::string without(std::string message, const std::string& value) {
  const std::string quoted = "'" + value + "'";
  const size_t at = message.rfind(quoted);
  require(at != std::string::npos, "the refusal repeats '" + value + "': " + message);
  return message.erase(at, quoted.size());
}

// A model takes 256 tokens with [CLS] and [SEP] among them, and a chunk's
// count has neither, so 254 are left for its text.
void verify_a_named_model_gives_the_budget() {
  const TokenizerDirectory directory;
  directory.model(kFolder, kLimit, R"({"max_seq_length": 256})");
  require_equal(budget(counting_with(kModel)), 254, "the model's limit less its special tokens");

  require_equal(budget(within(5, counting_with(kModel))), 5, "a budget the request states is kept");

  directory.model("tiny", kLimit, R"({"max_seq_length": 128})");
  require_equal(budget(counting_with("tiny")), 126, "a model without an organization");
}

// hf/1 has the same files beside its tokenizer.json, wherever that is.
void verify_hf_gives_the_budget_too() {
  const TokenizerDirectory directory;
  const fs::path requested = directory.model("mine", kLimit, R"({"max_seq_length": 64})");
  require_equal(budget(counting_with_file("mine/tokenizer.json")), 62, "a path of the request");

  setenv("GRPARSE_CHUNK_TOKENIZER", requested.c_str(), 1);
  require_equal(budget(counting_with("hf/1")), 62, "the deployment's tokenizer");
  unsetenv("GRPARSE_CHUNK_TOKENIZER");
}

void verify_where_the_limit_is_read() {
  const TokenizerDirectory directory;
  directory.model(kFolder, kFallbackLimit, R"({"model_max_length": 512})");
  require_equal(budget(counting_with(kModel)), 510, "tokenizer_config.json states it");
  directory.write(fs::path(kFolder) / kLimit, R"({"do_lower_case": false})");
  require_equal(budget(counting_with(kModel)), 510, "sentence_bert_config.json leaves it out");
  directory.write(fs::path(kFolder) / kLimit, R"({"max_seq_length": null})");
  require_equal(budget(counting_with(kModel)), 510, "sentence_bert_config.json has null");
  directory.write(fs::path(kFolder) / kLimit, R"({"max_seq_length": 1000001})");
  require_equal(budget(counting_with(kModel)), 510, "sentence_bert_config.json knows no limit");
  directory.write(fs::path(kFolder) / kLimit, R"({"max_seq_length": 32})");
  require_equal(budget(counting_with(kModel)), 30, "sentence_bert_config.json goes first");
  directory.write(fs::path(kFolder) / kLimit, R"({"max_seq_length": 256, "max_seq_length": 64})");
  require_equal(budget(counting_with(kModel)), 62, "of a member written twice the last counts");
  for (const std::string_view whole : {"128.0", "1.28e2", "128.00000000000001"}) {
    directory.write(fs::path(kFolder) / kLimit, std::format(R"({{"max_seq_length": {}}})", whole));
    require_equal(budget(counting_with(kModel)), 126, std::format("{} is 128 as a double", whole));
  }
  directory.write(fs::path(kFolder) / kLimit, R"({"max_seq_length": 1000000})");
  require_equal(budget(counting_with(kModel)), 999'998, "a million is a limit");
}

// A tokenizer may read more than its model has positions for, and then the
// positions are the limit. A model that reads more than text has those for its
// text in a `text_config`. What the model's own configuration states of its
// input stands whatever they are.
void verify_the_positions_of_a_model_bound_its_limit() {
  const TokenizerDirectory directory;
  directory.model(kFolder, kFallbackLimit, R"({"model_max_length": 131072})");
  const fs::path positions = fs::path(kFolder) / "config.json";
  struct Case {
    std::string_view config;
    int budget;
  };
  for (const auto& [config, expected] : std::initializer_list<Case>{
           {R"({"max_position_embeddings": 32768})", 32766},
           {R"({"max_position_embeddings": 262144})", 131070},
           {R"({"max_position_embeddings": null})", 131070},
           {R"({"model_type": "bert"})", 131070},
           {R"({"max_position_embeddings": 514.0})", 512},
           {R"({"text_config": {"max_position_embeddings": 32768}})", 32766},
           {R"({"max_position_embeddings": null, "text_config": {"max_position_embeddings": 64}})",
            62},
           {R"({"max_position_embeddings": 512, "text_config": {"max_position_embeddings": 64}})",
            510},
           // A number that is no limit does not hide the text's own.
           {R"({"max_position_embeddings": 1e30, "text_config": {"max_position_embeddings": 64}})",
            62},
           {R"({"text_config": {"model_type": "bert"}})", 131070},
           {R"({"text_config": null})", 131070},
       }) {
    directory.write(positions, config);
    require_equal(budget(counting_with(kModel)), expected, std::format("beside {}", config));
  }
  for (const std::string_view config :
       {R"({"max_position_embeddings": "512"})", R"({"max_position_embeddings": 0})",
        R"({"text_config": {"max_position_embeddings": "512"}})",
        R"({"text_config": {"max_position_embeddings": 1000000.5}})",
        R"({"max_position_embeddings": "512", "text_config": {"max_position_embeddings": 64}})",
        "[]", ""}) {
    directory.write(positions, config);
    const std::string message = refusal(counting_with(kModel));
    require(message.contains("max_tokens") && message.contains("config.json"),
            std::format("beside '{}' it is refused with: {}", config, message));
  }
  directory.write(fs::path(kFolder) / kLimit, R"({"max_seq_length": 256})");
  require_equal(budget(counting_with(kModel)), 254, "sentence_bert_config.json needs no other");
}

// Without a limit the budget stays the request's to state, and the refusal
// says so.
void verify_a_model_without_a_limit_needs_a_budget() {
  struct Case {
    std::string_view config;
    std::string_view content;
  };
  for (const auto& [config, content] : std::initializer_list<Case>{
           {"config.json", R"({"max_position_embeddings": 512})"},
           {kLimit, R"({"do_lower_case": false})"},
           {kFallbackLimit, R"({"model_max_length": null})"},
           // What a tokenizer writes that knows no limit.
           {kFallbackLimit, R"({"model_max_length": 1000000000000000019884624838656})"},
           {kFallbackLimit, R"({"model_max_length": 1000001})"},
       }) {
    const TokenizerDirectory directory;
    directory.model(kFolder, config, content);
    const std::string message = refusal(counting_with(kModel));
    require(message.contains("max_tokens") && message.contains("states no limit up to 1000000"),
            std::format("{} in {} is refused with: {}", content, config, message));
    require_equal(budget(within(7, counting_with(kModel))), 7,
                  "with a budget the model's limit is not asked for");
  }
}

// A model whose limit is there and cannot be used is not a model without one.
// The other file may well state more than the model takes, so it is not asked
// instead.
void verify_a_limit_that_cannot_be_used_is_refused() {
  const auto refuses = [](const TokenizerDirectory& directory, const std::string& what) {
    const fs::path tokenizer = directory.root() / kFolder / "tokenizer.json";
    const std::string message = refusal(counting_with(kModel));
    require(message.contains("max_tokens") && message.contains(kLimit),
            what + " is refused with: " + message);
    require_equal(refusal(counting_with_file(tokenizer.string())), message,
                  what + " beside a file of the request");
    require_equal(budget(within(7, counting_with(kModel))), 7,
                  "with a budget the model's limit is not asked for");
    return message;
  };
  for (const std::string_view content :
       {R"({"max_seq_length": 256.5})", R"({"max_seq_length": 1000000.5})",
        R"({"max_seq_length": 1e400})", R"({"max_seq_length": "256"})", R"({"max_seq_length": 0})",
        R"({"max_seq_length": -5})", R"({"max_seq_length": true})", R"({"max_seq_length": [256]})",
        R"([256])", R"({"max_seq_length": 256)", ""}) {
    const TokenizerDirectory directory;
    directory.model(kFolder, kFallbackLimit, R"({"model_max_length": 512})");
    directory.write(fs::path(kFolder) / kLimit, content);
    refuses(directory, std::format("the limit '{}'", content));
  }
  {
    const TokenizerDirectory directory;
    directory.model(kFolder, kFallbackLimit, R"({"model_max_length": "512"})");
    const std::string message = refusal(counting_with(kModel));
    require(message.contains("tokenizer_config.json has a model_max_length that is no number"),
            "the tokenizer's own limit is refused with: " + message);
  }
  // What is beside the limit is read with it, and only so much of it.
  std::string many = "[0";
  for (int value = 0; value < 1'000'000; ++value) many += ",0";
  for (const std::string& beside : {std::string(64, '[') + std::string(64, ']'), many + "]"}) {
    const TokenizerDirectory directory;
    directory.model(kFolder, kFallbackLimit, R"({"model_max_length": 512})");
    directory.write(fs::path(kFolder) / kLimit,
                    std::format(R"({{"max_seq_length": 256, "beside": {}}})", beside));
    refuses(directory, std::format("a limit beside {} bytes of lists", beside.size()));
  }

  struct Kind {
    std::string_view name;
    std::function<void(const TokenizerDirectory&, const fs::path&)> put;
  };
  for (const auto& [name, put] : std::initializer_list<Kind>{
           {"a link that leads nowhere",
            [](const auto&, const fs::path& at) { fs::create_symlink("nothing.json", at); }},
           {"a link to itself",
            [](const auto&, const fs::path& at) { fs::create_symlink(at.filename(), at); }},
           {"a directory", [](const auto&, const fs::path& at) { fs::create_directory(at); }},
           {"a FIFO",
            [](const auto&, const fs::path& at) {
              require(::mkfifo(at.c_str(), S_IRUSR | S_IWUSR) == 0, "the FIFO is made");
            }},
           {"a link that leads out of the tokenizer directory",
            [](const TokenizerDirectory& directory, const fs::path& at) {
              const fs::path elsewhere = directory.outside() / "limit.json";
              std::ofstream(elsewhere) << R"({"max_seq_length": 256})";
              fs::create_symlink(elsewhere, at);
            }},
       }) {
    const TokenizerDirectory directory;
    const fs::path tokenizer =
        directory.model(kFolder, kFallbackLimit, R"({"model_max_length": 512})");
    put(directory, directory.root() / kFolder / kLimit);
    const std::string message = refuses(directory, std::string(name));

    // The deployment's own files may be anywhere, and are as usable or not.
    setenv("GRPARSE_CHUNK_TOKENIZER", tokenizer.c_str(), 1);
    if (name.contains("out of")) {
      require_equal(budget(counting_with("hf/1")), 254, "the deployment's own link leads anywhere");
    } else {
      require_equal(refusal(counting_with("hf/1")), message,
                    std::string(name) + " beside the deployment's own file");
    }
    unsetenv("GRPARSE_CHUNK_TOKENIZER");
  }
}

// A request may name a link outside the tokenizer directory that leads into
// it, but not learn what else is beside that link.
void verify_a_limit_is_not_looked_for_outside() {
  const TokenizerDirectory directory;
  const fs::path inside = directory.model("mine", "config.json", "{}");
  const fs::path link = directory.outside() / "tokenizer.json";
  fs::create_symlink(inside, link);
  const std::string nothing_there = refusal(counting_with_file(link.string()));
  std::ofstream(directory.outside() / kLimit) << R"({"max_seq_length": 256})";
  require_equal(refusal(counting_with_file(link.string())), nothing_there,
                "a file outside reads the same whether it is there or not");
  require_equal(budget(within(7, counting_with_file(link.string()))), 7, "the link can be used");
}

// How much room a limit leaves is known when the tokenizer is built.
void verify_a_limit_leaves_room_for_text() {
  const TokenizerDirectory directory;
  directory.model(kFolder, kLimit, R"({"max_seq_length": 3})");
  require_equal(budget(counting_with(kModel)), 1, "one token is room enough");
  for (const std::string_view full : {R"({"max_seq_length": 2})", R"({"max_seq_length": 1})"}) {
    directory.write(fs::path(kFolder) / kLimit, full);
    const grpc::Status status = refusal_when_built(counting_with(kModel));
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            "a budget of the request mends it");
    require(status.error_message().contains("max_tokens") &&
                status.error_message().contains("none of them are left for text"),
            "the refusal says why: " + status.error_message());
  }
}

void verify_the_built_in_counter_needs_a_budget() {
  const TokenizerDirectory directory;
  for (const auto& options : {parsev1::HybridChunkerOptions(), counting_with("wordish/1")}) {
    require_equal(refusal(options), "hybrid chunking requires chunking option 'max_tokens'",
                  "the built-in counter is no model's and has no limit");
  }
}

// A name that no folder of the tokenizer directory answers to is refused in
// the same words whatever is wrong with it, so that a request learns nothing
// about the files of the server.
void verify_other_names_are_refused_alike() {
  const TokenizerDirectory directory;
  directory.model(kFolder, kLimit, R"({"max_seq_length": 256})");
  directory.write("tokenizer.json", tokenizer_with_special_tokens());
  directory.write("broken/tokenizer.json", "{");
  const auto words = [](const std::string& name) {
    return without(refusal(within(64, counting_with(name))), name);
  };
  const std::string reference = words("nobody/nothing");
  require(reference.contains("wordish/1") && reference.contains("hf/1") &&
              reference.contains("<organization>--<model>/tokenizer.json") &&
              reference.contains("as <model>/tokenizer.json"),
          "the refusal says what a tokenizer can be: " + reference);
  for (const std::string name :
       {"", ".", "..", "/", "acme/", "/tiny-embedder", "acme//tiny-embedder", "acme/tiny/embedder",
        "../acme--tiny-embedder", "acme--tiny-embedder", "acme/..", "broken", "hf/2", "bpe"}) {
    require_equal(words(name), reference, "the refusal of '" + name + "'");
  }
  // The Hub gives no model these names, so a folder that would answer to one
  // is somebody else's.
  for (const std::string& name :
       std::initializer_list<std::string>{
           "acme/tiny..embedder", "acme/tiny--embedder", "acme/-tiny", "acme/tiny-", "acme/.tiny",
           "acme/tiny.", "acme/tiny embedder", "acme/tiny.git", "acme\\tiny-embedder",
           "acme/tiny\nembedder", std::string(97, 'a'), "acme/" + std::string(97, 'a')}) {
    std::string folder = name;
    if (const size_t slash = folder.find('/'); slash != std::string::npos) {
      folder.replace(slash, 1, "--");
    }
    directory.model(folder, kLimit, R"({"max_seq_length": 256})");
    require_equal(words(name), reference, "the refusal of '" + name + "', which has a folder");
  }
  directory.model(std::string(96, 'a'), kLimit, R"({"max_seq_length": 256})");
  require_equal(budget(counting_with(std::string(96, 'a'))), 254, "96 characters are a name");

  // A model is read inside the tokenizer directory, and one that a link leads
  // out of it is no more there than one that is missing.
  std::ofstream(directory.outside() / "tokenizer.json") << tokenizer_with_special_tokens();
  std::ofstream(directory.outside() / kLimit) << R"({"max_seq_length": 256})";
  fs::create_directory_symlink(directory.outside(), directory.root() / "acme--folder");
  fs::create_directory(directory.root() / "acme--file");
  fs::create_symlink(directory.outside() / "tokenizer.json",
                     directory.root() / "acme--file/tokenizer.json");
  directory.write(fs::path("acme--file") / kLimit, R"({"max_seq_length": 256})");
  for (const std::string name : {"acme/folder", "acme/file"}) {
    require_equal(words(name), reference, "the refusal of '" + name + "', which leads outside");
    require_equal(without(refusal(counting_with(name)), name), reference, "and without a budget");
  }
}

// A file that is JSON and no tokenizer is found out when the tokenizer is
// built, and is refused as if it were not there.
void refuses_like_a_missing_one(std::string_view tokenizer) {
  const TokenizerDirectory directory;
  const fs::path broken = directory.write("acme--broken/tokenizer.json", tokenizer);
  directory.write(fs::path("acme--broken") / kLimit, R"({"max_seq_length": 256})");
  const std::string name = "acme/broken";
  const std::string missing_name = "acme/missing";
  const std::string path = broken.string();
  const std::string missing_path = (directory.root() / "missing.json").string();
  for (const bool budgeted : {false, true}) {
    const auto options = [budgeted](const parsev1::HybridChunkerOptions& unbudgeted) {
      return budgeted ? within(64, unbudgeted) : unbudgeted;
    };
    const grpc::Status named = refusal_when_built(options(counting_with(name)));
    require(named.error_code() == grpc::StatusCode::INVALID_ARGUMENT, "the request named it");
    require_equal(without(named.error_message(), name),
                  without(refusal(options(counting_with(missing_name))), missing_name),
                  "a broken model reads like a missing one");
    const grpc::Status requested = refusal_when_built(options(counting_with_file(path)));
    require(requested.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            "the request named this file too");
    require_equal(without(requested.error_message(), path),
                  without(refusal(options(counting_with_file(missing_path))), missing_path),
                  "a broken file reads like a missing one");

    // No request can mend the deployment's own.
    setenv("GRPARSE_CHUNK_TOKENIZER", path.c_str(), 1);
    const grpc::Status own = refusal_when_built(options(counting_with("hf/1")));
    unsetenv("GRPARSE_CHUNK_TOKENIZER");
    require(own.error_code() == grpc::StatusCode::INTERNAL, "the deployment's to mend");
    require(own.error_message().contains(path), "the file is named: " + own.error_message());
  }
}

void verify_a_broken_tokenizer_is_refused_like_a_missing_one() {
  refuses_like_a_missing_one("{}");
  // The library returns no error for these but panics, and that used to end
  // the process: a map of characters that is not there, as some published
  // files have it, and a prefix longer than what it is a prefix of.
  refuses_like_a_missing_one(
      changed(plain_tokenizer(), R"("normalizer": null)",
              R"("normalizer": {"type": "Precompiled", "precompiled_charsmap": null})"));
  refuses_like_a_missing_one(changed(plain_tokenizer(), R"("continuing_subword_prefix": null)",
                                     R"("continuing_subword_prefix": "##")"));
}

// The library does not look, when it loads a tokenizer.json, whether each
// special token its template puts around a text is defined, and used to end
// the process when it was not. Only a budget the model has to give needs
// them.
void verify_a_template_without_its_token_is_a_broken_tokenizer() {
  const TokenizerDirectory directory;
  directory.write("acme--broken/tokenizer.json",
                  changed(tokenizer_with_special_tokens(),
                          R"("[SEP]": {"id": "[SEP]", "ids": [28], "tokens": ["[SEP]"]})",
                          R"("[MASK]": {"id": "[MASK]", "ids": [28], "tokens": ["[MASK]"]})"));
  const fs::path broken = directory.write(fs::path("acme--broken") / kLimit,
                                          R"({"max_seq_length": 256})")
                              .parent_path() / "tokenizer.json";
  const grpc::Status named = refusal_when_built(counting_with("acme/broken"));
  require(named.error_code() == grpc::StatusCode::INVALID_ARGUMENT, "the request named it");
  require_equal(without(named.error_message(), "acme/broken"),
                without(refusal(counting_with("acme/missing")), "acme/missing"),
                "it reads like a missing one");
  require_equal(budget(within(64, counting_with("acme/broken"))), 64,
                "with a budget nothing is put around a text");

  setenv("GRPARSE_CHUNK_TOKENIZER", broken.c_str(), 1);
  const grpc::Status own = refusal_when_built(counting_with("hf/1"));
  unsetenv("GRPARSE_CHUNK_TOKENIZER");
  require(own.error_code() == grpc::StatusCode::INTERNAL, "the deployment's to mend");
  require(own.error_message().contains(broken.string()),
          "the file is named: " + own.error_message());
}

// A client gives up on a status of some 16 KB and reports that instead, so a
// refusal repeats a value only when it can be a name.
void verify_a_refusal_does_not_repeat_a_long_value() {
  const TokenizerDirectory directory;
  const std::string longest = std::string(96, 'o') + "/" + std::string(96, 'm');
  std::string accents;
  while (accents.size() < 6'000) accents += "\u00e9";
  for (const auto& options : std::initializer_list<std::function<parsev1::HybridChunkerOptions(
           const std::string&)>>{counting_with, counting_with_file}) {
    const std::string rest = without(refusal(within(64, options(longest))), longest);
    for (const std::string& value : {longest + "m", std::string(17'000, 'a'), accents}) {
      constexpr std::string_view kInstead = "the one given";
      std::string message = refusal(within(64, options(value)));
      const size_t at = message.rfind(kInstead);
      require(at != std::string::npos, "a long value is left out: " + message);
      require_equal(message.erase(at, kInstead.size()), rest, "and the rest is the same");
    }
  }
}

void verify_a_path_goes_only_with_hf() {
  const TokenizerDirectory directory;
  directory.model(kFolder, kLimit, R"({"max_seq_length": 256})");
  auto options = counting_with(kModel);
  options.set_tokenizer_path(std::string(kFolder) + "/tokenizer.json");
  require(refusal(options).contains("tokenizer_path"), "a named model takes no path besides");
}

void verify_the_counter_is_the_models() {
  const TokenizerDirectory directory;
  directory.model(kFolder, kLimit, R"({"max_seq_length": 256})");
  auto options = counting_with(kModel);
  TokenCounter counter;
  require(settle_hybrid_options(&options, &counter).ok(), "the options settle");
  require_equal(counter.rules(), "hf/1", "the model's own tokenizer counts");
  require_equal(counter.count("helloworld"), 2, "with its vocabulary, the special tokens left out");
  require_equal(counter.special_tokens().value_or(-1), 2, "which it puts around every text");

  auto wordish = counting_with("wordish/1");
  wordish.set_max_tokens(8);
  require(settle_hybrid_options(&wordish, &counter).ok(), "the options settle");
  require_equal(counter.rules(), "wordish/1", "a counter used before is replaced");
  require_equal(counter.special_tokens().value_or(-1), 0, "the built-in counter adds nothing");
}

// A document that is one paragraph.
docv1::Document one_paragraph(std::string_view text) {
  docv1::Document document;
  document.set_schema_name("docling_document_v2");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  document.mutable_body()->add_children()->set_ref("#/texts/0");
  auto* base = document.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->mutable_parent()->set_ref("#/body");
  base->set_text(text);
  base->set_orig(text);
  return document;
}

// Equal keys mean equal chunks, so the digest names the model and the budget
// the chunks were cut to, stated or not.
void verify_chunks_name_the_model_and_its_budget() {
  const TokenizerDirectory directory;
  directory.model(kFolder, kLimit, R"({"max_seq_length": 5})");
  const docv1::Document document = one_paragraph("hello world abc world hello");
  std::vector<parsev1::Chunk> chunks;
  parsev1::HybridChunkerOptions ran_with;
  const grpc::Status status = grparse::chunking::chunk_hybrid(
      document, {}, counting_with(kModel), "doc.txt", &chunks, nullptr, &ran_with);
  require(status.ok(), "the document is chunked: " + status.error_message());
  require_equal(ran_with.tokenizer(), kModel, "the options come back");
  require_equal(ran_with.max_tokens(), 3, "with the budget the request left out");
  require_equal(chunks.size(), 2u, "five tokens of text go into two chunks of three at most");
  require_equal(chunks[0].text(), "hello world abc", "the first chunk is full");
  require_equal(chunks[0].num_tokens(), 3, "with the model's five less its own two");
  for (const auto& chunk : chunks) {
    require_equal(chunk.rules_digest(),
                  "grparse-hybrid/2;tok=acme/tiny-embedder;sent=sentence/1;max_tokens=3;"
                  "merge_peers=true",
                  "the digest");
  }

  directory.write(fs::path(kFolder) / "tokenizer.json", "{}");
  const auto broken = within(3, counting_with(kModel));
  std::vector<parsev1::Chunk> none;
  const grpc::Status refused =
      grparse::chunking::chunk_hybrid(document, {}, broken, "doc.txt", &none);
  require_equal(refused.error_message(), refusal_when_built(broken).error_message(),
                "a tokenizer that does not build says so");
  require(refused.error_code() == grpc::StatusCode::INVALID_ARGUMENT, "as the request's error");
  require(none.empty(), "and gives no chunks");
}

// A tokenizer whose unknown token is not in its vocabulary counts the texts
// it has tokens for. Any other used to end the process.
void verify_a_text_the_tokenizer_cannot_count_is_refused() {
  const TokenizerDirectory directory;
  directory.write(fs::path(kFolder) / "tokenizer.json",
                  changed(plain_tokenizer(), R"("unk_token": null)", R"("unk_token": "[UNK]")"));
  const auto chunk = [](std::string_view text, std::vector<parsev1::Chunk>* chunks) {
    const auto options = within(8, counting_with(kModel));
    return grparse::chunking::chunk_hybrid(one_paragraph(text), {}, options, "doc.txt", chunks);
  };
  std::vector<parsev1::Chunk> chunks;
  require(chunk("hello world", &chunks).ok(), "it has tokens for this text");
  require_equal(chunks.size(), 1u, "which is one chunk");
  chunks.clear();
  const grpc::Status refused = chunk("hello zebra", &chunks);
  require(refused.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              refused.error_message().contains("'tokenizer'"),
          "it has none for this one: " + refused.error_message());
  require(chunks.empty(), "and gives no chunks");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("hybrid-options-test", "all cases passed",
                                     {
                                         verify_a_named_model_gives_the_budget,
                                         verify_hf_gives_the_budget_too,
                                         verify_where_the_limit_is_read,
                                         verify_the_positions_of_a_model_bound_its_limit,
                                         verify_a_model_without_a_limit_needs_a_budget,
                                         verify_a_limit_that_cannot_be_used_is_refused,
                                         verify_a_limit_is_not_looked_for_outside,
                                         verify_a_limit_leaves_room_for_text,
                                         verify_the_built_in_counter_needs_a_budget,
                                         verify_other_names_are_refused_alike,
                                         verify_a_broken_tokenizer_is_refused_like_a_missing_one,
                                         verify_a_template_without_its_token_is_a_broken_tokenizer,
                                         verify_a_refusal_does_not_repeat_a_long_value,
                                         verify_a_path_goes_only_with_hf,
                                         verify_the_counter_is_the_models,
                                         verify_chunks_name_the_model_and_its_budget,
                                         verify_a_text_the_tokenizer_cannot_count_is_refused,
                                     });
}
