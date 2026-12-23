// What a hybrid request counts with when it names a model, and the budget a
// model's tokenizer gives when the request states none
// (src/chunking/hybrid_options.h). The model is the committed tiny tokenizer
// with the two tokens a BERT model puts around every text.
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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
constexpr std::string_view kLimit = "sentence_bert_config.json";
constexpr std::string_view kFallbackLimit = "tokenizer_config.json";

std::string read(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  require(in.good(), "the fixture opens: " + path.string());
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The committed tokenizer, which adds nothing to a text, with [CLS] and [SEP]
// put around every text.
std::string tokenizer_with_special_tokens() {
  const char* data = std::getenv("GRPARSE_TEST_DATA_DIR");
  require(data != nullptr, "GRPARSE_TEST_DATA_DIR must point at tests/data");
  std::string json = read(fs::path(data) / "chunk_tokenizer_tiny.json");
  constexpr std::string_view kNone = R"("post_processor": null)";
  const size_t at = json.find(kNone);
  require(at != std::string::npos, "the committed tokenizer has no post-processor");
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
  return json.replace(at, kNone.size(), kAround);
}

// The tokenizer directory of one case, empty but for what the case writes.
class TokenizerDirectory {
 public:
  TokenizerDirectory() {
    fs::remove_all(root_);
    fs::create_directories(root_);
    setenv("GRPARSE_TOKENIZER_DIR", root_.c_str(), 1);
    unsetenv("GRPARSE_CHUNK_TOKENIZER");
    unsetenv("GRPARSE_MODELS_DIR");
  }
  ~TokenizerDirectory() {
    std::error_code ignored;  // The next run starts by removing it.
    fs::remove_all(root_, ignored);
  }
  TokenizerDirectory(const TokenizerDirectory&) = delete;
  TokenizerDirectory& operator=(const TokenizerDirectory&) = delete;

  fs::path write(const fs::path& name, std::string_view content) const {
    const fs::path path = root_ / name;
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

// The budget `options` settle on.
int budget(parsev1::HybridChunkerOptions options) {
  const grpc::Status status = settle_hybrid_options(&options);
  require(status.ok(), "the options settle: " + status.error_message());
  require(options.has_max_tokens(), "settled options state their budget");
  require(validate_hybrid_options(options).ok(), "settled options are valid options");
  return options.max_tokens();
}

std::string refusal(parsev1::HybridChunkerOptions options) {
  const grpc::Status validated = validate_hybrid_options(options);
  const grpc::Status settled = settle_hybrid_options(&options);
  require(settled.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "the options are refused as INVALID_ARGUMENT: " + settled.error_message());
  require_equal(validated.error_message(), settled.error_message(),
                "a request is refused before the parse with the same words");
  return settled.error_message();
}

// A model takes 256 tokens with [CLS] and [SEP] among them, and a chunk's
// count has neither, so 254 are left for its text.
void verify_a_named_model_gives_the_budget() {
  const TokenizerDirectory directory;
  directory.model("acme--tiny-embedder", kLimit, R"({"max_seq_length": 256})");
  require_equal(budget(counting_with(kModel)), 254, "the model's limit less its special tokens");

  auto options = counting_with(kModel);
  options.set_max_tokens(5);
  require_equal(budget(options), 5, "a budget the request states is kept");

  directory.model("tiny", kLimit, R"({"max_seq_length": 128})");
  require_equal(budget(counting_with("tiny")), 126, "a model without an organization");
}

// hf/1 has the same files beside its tokenizer.json, wherever that is.
void verify_hf_gives_the_budget_too() {
  const TokenizerDirectory directory;
  const fs::path requested = directory.model("mine", kLimit, R"({"max_seq_length": 64})");
  auto options = counting_with("hf/1");
  options.set_tokenizer_path("mine/tokenizer.json");
  require_equal(budget(options), 62, "a path of the request");

  setenv("GRPARSE_CHUNK_TOKENIZER", requested.c_str(), 1);
  require_equal(budget(counting_with("hf/1")), 62, "the deployment's tokenizer");
  unsetenv("GRPARSE_CHUNK_TOKENIZER");
}

void verify_where_the_limit_is_read() {
  const TokenizerDirectory directory;
  directory.model("acme--tiny-embedder", kFallbackLimit, R"({"model_max_length": 512})");
  require_equal(budget(counting_with(kModel)), 510, "tokenizer_config.json states it");
  directory.write(fs::path("acme--tiny-embedder") / kLimit, R"({"do_lower_case": false})");
  require_equal(budget(counting_with(kModel)), 510, "sentence_bert_config.json leaves it out");
  directory.write(fs::path("acme--tiny-embedder") / kLimit, R"({"max_seq_length": null})");
  require_equal(budget(counting_with(kModel)), 510, "sentence_bert_config.json has null");
  directory.write(fs::path("acme--tiny-embedder") / kLimit, R"({"max_seq_length": 32})");
  require_equal(budget(counting_with(kModel)), 30, "sentence_bert_config.json goes first");
}

// Without a limit the budget stays the request's to state, and the refusal
// says what is wrong with the model's files.
void verify_a_model_without_a_limit_needs_a_budget() {
  struct Case {
    std::string_view config;
    std::string_view content;
    std::string_view says;
  };
  for (const auto& [config, content, says] : std::initializer_list<Case>{
           {"config.json", R"({"max_position_embeddings": 512})", "states no limit"},
           // What a tokenizer writes that knows no limit.
           {kFallbackLimit, R"({"model_max_length": 1000000000000000019884624838656})",
            "states no limit"},
           {kFallbackLimit, R"({"model_max_length": 1000001})", "states no limit"},
           {kLimit, R"({"max_seq_length": 0})", "states no limit"},
           {kLimit, R"({"max_seq_length": -1})", "states no limit"},
           {kLimit, R"({"max_seq_length": "256"})", "states no limit"},
           {kLimit, R"([256])", "states no limit"},
           {kLimit, R"({"max_seq_length": 256)", "sentence_bert_config.json is not JSON"},
           {kLimit, R"({"max_seq_length": 2})", "none of them are left for text"},
       }) {
    const TokenizerDirectory directory;
    directory.model("acme--tiny-embedder", config, content);
    const std::string message = refusal(counting_with(kModel));
    require(message.contains("max_tokens") && message.contains(says),
            std::format("{} in {} is refused with: {}", content, config, message));

    auto options = counting_with(kModel);
    options.set_max_tokens(7);
    require_equal(budget(options), 7, "with a budget the model's limit is not asked for");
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
  directory.model("acme--tiny-embedder", kLimit, R"({"max_seq_length": 256})");
  directory.write("tokenizer.json", tokenizer_with_special_tokens());
  directory.write("broken/tokenizer.json", "{");
  const auto words = [](const std::string& name) {
    auto options = counting_with(name);
    options.set_max_tokens(64);
    std::string message = refusal(options);
    const std::string quoted = "'" + name + "'";
    const size_t at = message.rfind(quoted);
    require(at != std::string::npos, "the refusal repeats the name: " + message);
    return message.erase(at, quoted.size());
  };
  const std::string reference = words("nobody/nothing");
  require(reference.contains("wordish/1") && reference.contains("hf/1") &&
              reference.contains("<organization>--<model>/tokenizer.json"),
          "the refusal says what a tokenizer can be: " + reference);
  for (const std::string name :
       {"", ".", "..", "/", "acme/", "/tiny-embedder", "acme//tiny-embedder", "acme/tiny/embedder",
        "../acme--tiny-embedder", "acme--tiny-embedder", "acme/..", "acme/tiny..embedder",
        "acme/tiny--embedder", "acme/-tiny", "acme/tiny-", "acme/tiny embedder", "acme/tiny.git",
        "acme\\tiny-embedder", "acme/tiny\nembedder", "broken", "hf/2", "bpe"}) {
    require_equal(words(name), reference, "the refusal of '" + name + "'");
  }
  require_equal(words(std::string(97, 'a')), reference, "the refusal of a name that is too long");
}

void verify_a_path_goes_only_with_hf() {
  const TokenizerDirectory directory;
  directory.model("acme--tiny-embedder", kLimit, R"({"max_seq_length": 256})");
  auto options = counting_with(kModel);
  options.set_tokenizer_path("acme--tiny-embedder/tokenizer.json");
  require(refusal(options).contains("tokenizer_path"), "a named model takes no path besides");
}

void verify_the_counter_is_the_models() {
  const TokenizerDirectory directory;
  directory.model("acme--tiny-embedder", kLimit, R"({"max_seq_length": 256})");
  auto options = counting_with(kModel);
  TokenCounter counter;
  require(settle_hybrid_options(&options, &counter).ok(), "the options settle");
  require_equal(counter.rules(), "hf/1", "the model's own tokenizer counts");
  require_equal(counter.count("helloworld"), 2, "with its vocabulary, the special tokens left out");
  require_equal(counter.special_tokens(), 2, "which it puts around every text");

  auto wordish = counting_with("wordish/1");
  wordish.set_max_tokens(8);
  require(settle_hybrid_options(&wordish, &counter).ok(), "the options settle");
  require_equal(counter.rules(), "wordish/1", "a counter used before is replaced");
  require_equal(counter.special_tokens(), 0, "the built-in counter adds nothing");
}

// Equal keys mean equal chunks, so the digest names the model and the budget
// the chunks were cut to, stated or not.
void verify_chunks_name_the_model_and_its_budget() {
  const TokenizerDirectory directory;
  directory.model("acme--tiny-embedder", kLimit, R"({"max_seq_length": 5})");
  docv1::Document document;
  document.set_schema_name("docling_document_v2");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  document.mutable_body()->add_children()->set_ref("#/texts/0");
  auto* base = document.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->mutable_parent()->set_ref("#/body");
  base->set_text("hello world abc world hello");
  base->set_orig(base->text());

  std::vector<parsev1::Chunk> chunks;
  const grpc::Status status =
      grparse::chunking::chunk_hybrid(document, {}, counting_with(kModel), "doc.txt", &chunks);
  require(status.ok(), "the document is chunked: " + status.error_message());
  require_equal(chunks.size(), 2u, "five tokens of text go into two chunks of three at most");
  require_equal(chunks[0].text(), "hello world abc", "the first chunk is full");
  require_equal(chunks[0].num_tokens(), 3, "with the model's five less its own two");
  for (const auto& chunk : chunks) {
    require_equal(chunk.rules_digest(),
                  "grparse-hybrid/2;tok=acme/tiny-embedder;sent=sentence/1;max_tokens=3;"
                  "merge_peers=true",
                  "the digest");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("hybrid-options-test", "all cases passed",
                                     {
                                         verify_a_named_model_gives_the_budget,
                                         verify_hf_gives_the_budget_too,
                                         verify_where_the_limit_is_read,
                                         verify_a_model_without_a_limit_needs_a_budget,
                                         verify_the_built_in_counter_needs_a_budget,
                                         verify_other_names_are_refused_alike,
                                         verify_a_path_goes_only_with_hf,
                                         verify_the_counter_is_the_models,
                                         verify_chunks_name_the_model_and_its_budget,
                                     });
}
