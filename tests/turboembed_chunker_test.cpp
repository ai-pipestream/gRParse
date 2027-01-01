// The turboembed chunk engine against an in-process AnalysisService
// (src/embeddings/turboembed_chunker.h): what one request sends and what it
// makes of the answer, which options it refuses, that every way the server
// can fail is the caller's failure with nothing kept, that a server that
// cannot chunk stops the startup, and which engine a request gets.

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <google/protobuf/util/message_differencer.h>

#include "../src/chunking/chunk_engine.h"
#include "../src/chunking/hybrid_options.h"
#include "../src/embeddings/turboembed_chunker.h"
#include "chunking/common.h"
#include "support/check.h"
#include "support/fake_turbo_chunks.h"
#include "support/fake_turboembed.h"
#include "support/stderr_capture.h"

namespace {

using chunking_test::add_paragraph;
using chunking_test::add_section;
using chunking_test::add_title;
using chunking_test::new_document;
using chunking_test::offsets_for;
using grparse::chunking::ChunkEngine;
using grparse::chunking::ChunkEngines;
using grparse_test::captured_stderr;
using grparse_test::ChunkFault;
using grparse_test::FakeTurboChunker;
using grparse_test::FakeTurboEmbed;
using grparse_test::require;
using grparse_test::require_equal;
using grparse_test::TurboEmbedServer;
namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace turbo = grparse_test::turbo;
using namespace std::chrono_literals;

constexpr std::string_view kModel = "sentence-transformers/all-MiniLM-L6-v2";

// The fake server with its chunk pipeline, listening.
struct Rig {
  FakeTurboEmbed service;
  FakeTurboChunker chunker{&service};
  TurboEmbedServer server{&service};

  grparse::EmbeddingConfig config() const {
    grparse::EmbeddingConfig config;
    config.backend = grparse::EmbeddingBackend::turboembed;
    config.turboembed.target = server.target();
    config.turboembed.connect_timeout = 5s;
    config.turboembed.chunk_timeout = 10s;
    return config;
  }
  std::shared_ptr<const ChunkEngine> engine() const {
    return grparse::embedding::detail::make_turboembed_chunk_engine(config().turboembed);
  }
};

void require_code(const grpc::Status& status, grpc::StatusCode want, const std::string& what) {
  require_equal(static_cast<int>(status.error_code()), static_cast<int>(want),
                what + " (status code; message: " + status.error_message() + ")");
}

bool same(const docv1::Document& left, const docv1::Document& right) {
  return google::protobuf::util::MessageDifferencer::Equals(left, right);
}

// A title, a section and two paragraphs, with a page image and a picture
// that hold bytes.
docv1::Document report() {
  docv1::Document document = new_document();
  add_title(&document, "Annual Report");
  add_section(&document, "Results", 1);
  add_paragraph(&document, "Revenue grew in every region this year.", 1);
  add_paragraph(&document, "Costs fell.", 2);
  (*document.mutable_pages())[1].mutable_image()->set_data(std::string(5000, 'i'));
  document.add_pictures()->mutable_image()->set_data(std::string(700, 'i'));
  return document;
}

std::size_t image_bytes(const docv1::Document& document) {
  std::size_t bytes = 0;
  for (const auto& [number, page] : document.pages()) bytes += page.image().data().size();
  for (const auto& picture : document.pictures()) bytes += picture.image().data().size();
  return bytes;
}

// One chunk call on `document`; `out` holds a chunk beforehand so a failure
// that kept anything shows.
grpc::Status chunk(const ChunkEngine& engine, docv1::Document* document,
                   const parsev1::HybridChunkerOptions& options,
                   std::vector<parsev1::Chunk>* out,
                   parsev1::HybridChunkerOptions* ran_with = nullptr,
                   const grparse::chunking::ChunkCancelled& cancelled = {}) {
  const auto offsets = offsets_for(*document);
  return engine.chunk(document, offsets, options, "report.pdf", cancelled, out, nullptr, ran_with);
}

void verify_a_document_is_chunked_by_the_server() {
  Rig rig;
  const auto engine = rig.engine();
  const std::size_t probes = rig.chunker.requests().size();
  require_equal(probes, std::size_t{1}, "building the engine chunks one probe document");

  docv1::Document document = report();
  const docv1::Document before = document;
  std::vector<parsev1::Chunk> chunks;
  parsev1::HybridChunkerOptions ran_with;
  const grpc::Status status = chunk(*engine, &document, {}, &chunks, &ran_with);
  require(status.ok(), "the document chunks: " + status.error_message());

  const turbo::AnalyzePipelineRequest request = rig.chunker.requests().back();
  require_equal(request.model(), "all-minilm-l6-v2", "the request names the served bundle");
  require(request.profile().empty() && request.steps_size() == 6 &&
              request.steps(3) == "turbo:clause-boundaries" && request.steps(5) == "turbo:chunker",
          "and the steps, the clause step among them, in place of a profile");
  require(request.typed_result().offsets() == turbo::OFFSET_MODE_UTF8 &&
              !request.typed_result().chunk_text() && !request.has_chunk_budget(),
          "the typed answer in UTF-8 offsets, and no budget when none was asked for");
  const docv1::Document sent = rig.chunker.documents().back();
  require_equal(image_bytes(sent), std::size_t{0}, "the Document goes out without image bytes");
  require(sent.texts_size() == 4 && sent.pages().contains(1) && sent.pictures_size() == 1,
          "and with everything else");
  require(same(document, before), "the caller's Document is as it was, image bytes included");

  require_equal(chunks.size(), std::size_t{4}, "one chunk for each chunk row of the answer");
  require_equal(chunks[2].text(), "Revenue grew in every region this year.", "its text");
  require_equal(chunks[2].num_tokens(), 9, "the server's token count");
  require_equal(chunks[2].filename(), "report.pdf", "the file name");
  require_equal(chunks[2].chunk_index(), 2, "its place");
  require(chunks[2].headings_size() == 2 && chunks[2].headings(1) == "Results",
          "the heading trail in force");
  require(chunks[2].doc_items_size() == 1 && chunks[2].doc_items(0) == "#/texts/2" &&
              chunks[2].page_numbers_size() == 1 && chunks[2].page_numbers(0) == 1,
          "the item and its page");
  require(chunks[2].has_start_offset() && chunks[2].end_offset() > chunks[2].start_offset(),
          "and its place in the document's text");
  require(!chunks[2].over_budget() && !chunks[2].has_raw_text(), "no mark and no raw text unasked");
  const std::string digest = chunks[2].rules_digest();
  require(digest.starts_with("turboembed-chunk/1;model=" + std::string(kModel) +
                             ";rev=0f17adc4;max_tokens=model;rules=") &&
              digest.size() == digest.rfind('=') + 17,
          "the rules digest names the engine, the model, the budget and the rule set: " + digest);
  require_equal(chunks[0].rules_digest(), digest, "every chunk of the run has the same one");

  require(ran_with.engine() == parsev1::CHUNK_ENGINE_TURBOEMBED && ran_with.tokenizer() == kModel &&
              ran_with.merge_peers() && !ran_with.has_max_tokens(),
          "the options it ran with name the engine and the served model's tokenizer");

  docv1::Document again = report();
  std::vector<parsev1::Chunk> second;
  require(chunk(*engine, &again, {}, &second).ok(), "a second run");
  require_equal(second[2].rules_digest(), digest, "the same rules give the same digest");
}

void verify_the_budget_is_the_servers() {
  Rig rig;
  const auto engine = rig.engine();
  docv1::Document document = report();
  std::vector<parsev1::Chunk> chunks;
  parsev1::HybridChunkerOptions options;
  options.set_max_tokens(6);
  options.set_include_raw_text(true);
  require(chunk(*engine, &document, options, &chunks).ok(), "a budget the server takes");
  require_equal(rig.chunker.requests().back().chunk_budget().max_tokens(), 6U,
                "max_tokens is the request's chunk budget");
  require(chunks[2].over_budget() && chunks[2].num_tokens() == 9 && !chunks[3].over_budget(),
          "a chunk the server left over the budget is marked, with its real count");
  require(chunks[2].rules_digest().contains(";max_tokens=6;"), "the digest states the budget");
  require_equal(chunks[2].raw_text(), chunks[2].text(), "raw text when it is asked for");

  std::vector<parsev1::Chunk> kept(1);
  options.set_max_tokens(300);
  const grpc::Status refused = chunk(*engine, &document, options, &kept);
  require_code(refused, grpc::StatusCode::INVALID_ARGUMENT, "a budget over the model's window");
  require(refused.error_message().contains("max_tokens") &&
              refused.error_message().contains("254"),
          "says so in the server's words: " + refused.error_message());
  require_equal(kept.size(), std::size_t{1}, "and keeps nothing");
}

void verify_options_it_cannot_honor_are_refused() {
  Rig rig;
  const auto engine = rig.engine();
  const std::size_t before = rig.chunker.requests().size();
  const auto refuses = [&](const std::string& option, auto set) {
    parsev1::HybridChunkerOptions options;
    set(&options);
    const grpc::Status status = engine->validate(options);
    require_code(status, grpc::StatusCode::INVALID_ARGUMENT, option);
    require(status.error_message().contains("'" + option + "'"),
            "the refusal names " + option + ": " + status.error_message());
    docv1::Document document = report();
    std::vector<parsev1::Chunk> chunks;
    require_code(chunk(*engine, &document, options, &chunks), grpc::StatusCode::INVALID_ARGUMENT,
                 option + " on the chunk call itself");
  };
  refuses("tokenizer", [](auto* options) { options->set_tokenizer("wordish/1"); });
  refuses("tokenizer_path", [](auto* options) { options->set_tokenizer_path("/t.json"); });
  refuses("merge_peers", [](auto* options) { options->set_merge_peers(false); });
  refuses("use_markdown_tables", [](auto* options) { options->set_use_markdown_tables(true); });
  refuses("use_markdown_images", [](auto* options) { options->set_use_markdown_images(true); });
  refuses("image_placeholder", [](auto* options) { options->set_image_placeholder("[img]"); });
  refuses("max_tokens", [](auto* options) { options->set_max_tokens(0); });
  require_equal(rig.chunker.requests().size(), before, "a refused option sends nothing");

  parsev1::HybridChunkerOptions fine;
  fine.set_tokenizer(std::string(kModel));
  fine.set_merge_peers(true);
  fine.set_use_markdown_images(false);
  fine.set_max_tokens(64);
  require(engine->validate(fine).ok(), "the served model's id is its tokenizer");
  fine.set_tokenizer("all-minilm-l6-v2");
  require(engine->validate(fine).ok(), "and so is the bundle's name");
}

void verify_a_server_failure_is_the_callers_failure() {
  Rig rig;
  const auto engine = rig.engine();
  const auto fails = [&](ChunkFault fault, grpc::StatusCode want, const std::string& what,
                         std::string_view says) {
    rig.chunker.fail(fault);
    docv1::Document document = report();
    const docv1::Document before = document;
    std::vector<parsev1::Chunk> kept(1);
    grpc::Status status;
    const std::string log =
        captured_stderr([&] { status = chunk(*engine, &document, {}, &kept); });
    require_code(status, want, what);
    require(status.error_message().contains(says),
            what + " says why: " + status.error_message());
    require_equal(kept.size(), std::size_t{1}, what + ": nothing is kept");
    require(same(document, before), what + ": the Document is as it was");
    require(log.contains("gRParse turboembed chunker: " + rig.server.target()),
            what + " is logged with the target: " + log);
  };
  fails(ChunkFault::kTooLarge, grpc::StatusCode::RESOURCE_EXHAUSTED,
        "a Document over the server's request limit", "without its 5700 image bytes");
  fails(ChunkFault::kTooLarge, grpc::StatusCode::RESOURCE_EXHAUSTED,
        "a Document over the server's request limit names the setting", "--max-message-bytes");
  fails(ChunkFault::kTooMuchText, grpc::StatusCode::RESOURCE_EXHAUSTED,
        "a Document with more text than the server's graph takes", "max_graph_bytes");
  fails(ChunkFault::kRefused, grpc::StatusCode::FAILED_PRECONDITION, "a request the server refuses",
        "it refused the request");
  fails(ChunkFault::kUnavailable, grpc::StatusCode::UNAVAILABLE, "a server that is going away",
        "stopped answering");
  fails(ChunkFault::kStepFailed, grpc::StatusCode::INTERNAL, "a step that failed",
        "step turbo:subwords failed");
  fails(ChunkFault::kNoTyped, grpc::StatusCode::INTERNAL, "an answer without the typed result",
        "without a typed answer");
  fails(ChunkFault::kOtherModel, grpc::StatusCode::FAILED_PRECONDITION,
        "tokens counted by another model", "revision ffff0000");
  fails(ChunkFault::kNoItemLayer, grpc::StatusCode::FAILED_PRECONDITION,
        "an answer that names no items", "turbo:source-items");
  rig.chunker.fail(ChunkFault::kNone);
  rig.server.stop();
  fails(ChunkFault::kNone, grpc::StatusCode::UNAVAILABLE, "a server that is gone",
        "could not be reached");
}

void verify_a_call_ends_when_the_caller_or_the_clock_says_so() {
  Rig rig;
  const auto engine = rig.engine();
  rig.chunker.fail(ChunkFault::kHang);
  docv1::Document document = report();
  const docv1::Document before = document;
  std::vector<parsev1::Chunk> kept(1);
  const auto started = std::chrono::steady_clock::now();
  const auto cancelled = [&] { return std::chrono::steady_clock::now() - started > 200ms; };
  require_code(chunk(*engine, &document, {}, &kept, nullptr, cancelled),
               grpc::StatusCode::CANCELLED, "a caller that gives up");
  require(std::chrono::steady_clock::now() - started < 5s, "well inside the call's own cap");
  require(kept.size() == 1 && same(document, before), "with nothing kept and nothing changed");

  grparse::EmbeddingConfig config = rig.config();
  config.turboembed.chunk_timeout = 300ms;
  rig.chunker.fail(ChunkFault::kNone);
  const auto hurried = grparse::embedding::detail::make_turboembed_chunk_engine(config.turboembed);
  rig.chunker.fail(ChunkFault::kHang);
  grpc::Status status;
  captured_stderr([&] { status = chunk(*hurried, &document, {}, &kept); });
  require_code(status, grpc::StatusCode::UNAVAILABLE, "a server that does not answer in time");
  require(status.error_message().contains("did not answer in the 300 ms"),
          "says how long it had: " + status.error_message());
}

// What building the engine throws, or "" when it builds.
std::string startup_error(const grparse::TurboEmbedOptions& options) {
  try {
    grparse::embedding::detail::make_turboembed_chunk_engine(options);
  } catch (const std::invalid_argument& error) {
    return error.what();
  }
  return {};
}

void verify_a_server_that_cannot_chunk_stops_the_startup() {
  Rig rig;
  const auto error_for = [&](ChunkFault fault) {
    rig.chunker.fail(fault);
    return startup_error(rig.config().turboembed);
  };
  require(error_for(ChunkFault::kNone).empty(), "a server that chunks builds the engine");
  std::string error = error_for(ChunkFault::kUnknownStep);
  require(error.contains(rig.server.target()) && error.contains("cannot chunk for gRParse") &&
              error.contains("turbo:clause-boundaries"),
          "a server without the clause step is named with its reason: " + error);
  error = error_for(ChunkFault::kNoItemLayer);
  require(error.contains("turbo:source-items"), "so is one that names no items: " + error);
  require(!error_for(ChunkFault::kOtherModel).empty(), "and one that counts with another model");
  require(!error_for(ChunkFault::kStepFailed).empty(), "and one whose step fails");

  grparse::TurboEmbedOptions other = rig.config().turboembed;
  other.model = "bge-small";
  rig.chunker.fail(ChunkFault::kNone);
  error = startup_error(other);
  require(error.contains("serves no bundle named bge-small"), "a bundle it does not serve: " + error);

  FakeTurboEmbed embeds_only;
  TurboEmbedServer old_server(&embeds_only);
  grparse::TurboEmbedOptions old = rig.config().turboembed;
  old.target = old_server.target();
  require(startup_error(old).contains("cannot chunk for gRParse"),
          "a server without the pipeline call cannot chunk");

  rig.server.stop();
  grparse::TurboEmbedOptions gone = rig.config().turboembed;
  gone.connect_timeout = 300ms;
  require(startup_error(gone).contains("did not answer its capability listing"),
          "a server that is not there");
}

// The digest of the chunks a hybrid request gets from the installed engines.
std::string digest_under(parsev1::ChunkEngine asked, grpc::Status* status = nullptr) {
  docv1::Document document = report();
  parsev1::HybridChunkerOptions options;
  options.set_engine(asked);
  // The built-in chunker needs a budget; the fake server takes this one.
  options.set_max_tokens(64);
  std::vector<parsev1::Chunk> chunks;
  grpc::Status ran = grparse::chunking::validate_hybrid_options(options);
  if (ran.ok()) {
    ran = grparse::chunking::chunk_hybrid_with(&document, offsets_for(document), options,
                                               "report.pdf", {}, &chunks);
  }
  if (status != nullptr) *status = ran;
  return ran.ok() && !chunks.empty() ? chunks[0].rules_digest() : std::string();
}

std::string build_error(const grparse::EmbeddingConfig& config) {
  try {
    grparse::embedding::build_chunk_engines(config);
  } catch (const std::invalid_argument& error) {
    return error.what();
  }
  return {};
}

void verify_which_engine_a_request_gets() {
  Rig rig;
  ::unsetenv("GRPARSE_CHUNK_ENGINE");
  grparse::chunking::install_chunk_engines(grparse::embedding::build_chunk_engines(rig.config()));
  require(digest_under(parsev1::CHUNK_ENGINE_UNSPECIFIED).starts_with("grparse-hybrid/"),
          "unset, a request that names no engine gets the built-in chunker");
  require(digest_under(parsev1::CHUNK_ENGINE_TURBOEMBED).starts_with("turboembed-chunk/1;"),
          "and one that names turboembed gets it");
  grpc::Status status;
  digest_under(static_cast<parsev1::ChunkEngine>(7), &status);
  require_code(status, grpc::StatusCode::INVALID_ARGUMENT, "an engine that does not exist");

  ::setenv("GRPARSE_CHUNK_ENGINE", "turboembed", 1);
  grparse::chunking::install_chunk_engines(grparse::embedding::build_chunk_engines(rig.config()));
  require(digest_under(parsev1::CHUNK_ENGINE_UNSPECIFIED).starts_with("turboembed-chunk/1;"),
          "as the server's default, turboembed chunks a request that names no engine");
  require(digest_under(parsev1::CHUNK_ENGINE_BUILTIN).starts_with("grparse-hybrid/"),
          "and the built-in chunker is still there by name");
  parsev1::HybridChunkerOptions markdown;
  markdown.set_max_tokens(64);
  markdown.set_use_markdown_tables(true);
  require_code(grparse::chunking::validate_hybrid_options(markdown),
               grpc::StatusCode::INVALID_ARGUMENT,
               "the default engine's refusals hold before any parse");
  ::unsetenv("GRPARSE_CHUNK_ENGINE");
  grparse::chunking::install_chunk_engines({});
}

// The default cannot be an engine that is not there; a request for an
// engine the server does not have is told what is missing.
void verify_a_missing_engine_is_never_stood_in_for() {
  Rig rig;
  grpc::Status status;
  ::setenv("GRPARSE_CHUNK_ENGINE", "turboembed", 1);
  rig.chunker.fail(ChunkFault::kUnknownStep);
  require(build_error(rig.config()).contains("turbo:clause-boundaries"),
          "a default engine that cannot chunk stops the startup");
  grparse::EmbeddingConfig local;
  require(build_error(local).contains("GRPARSE_TURBOEMBED_TARGET"),
          "and so does the default without a turboembed server");
  ::setenv("GRPARSE_CHUNK_ENGINE", "fastest", 1);
  require(build_error(rig.config()).contains("GRPARSE_CHUNK_ENGINE must be"),
          "and a value that is no engine");
  bool thrown = false;
  try {
    ChunkEngines none;
    none.unset = parsev1::CHUNK_ENGINE_TURBOEMBED;
    grparse::chunking::install_chunk_engines(none);
  } catch (const std::invalid_argument&) {
    thrown = true;
  }
  require(thrown, "installing a default with no engine behind it is refused");

  // With the built-in chunker as the default the server still starts, and
  // says what a request for the other engine is missing.
  ::setenv("GRPARSE_CHUNK_ENGINE", "builtin", 1);
  ChunkEngines engines;
  const std::string log =
      captured_stderr([&] { engines = grparse::embedding::build_chunk_engines(rig.config()); });
  require(engines.turboembed == nullptr && log.contains("not offered"),
          "a server that cannot chunk is logged and leaves the engine out: " + log);
  grparse::chunking::install_chunk_engines(engines);
  require(digest_under(parsev1::CHUNK_ENGINE_UNSPECIFIED).starts_with("grparse-hybrid/"),
          "the built-in chunker serves");
  digest_under(parsev1::CHUNK_ENGINE_TURBOEMBED, &status);
  require_code(status, grpc::StatusCode::FAILED_PRECONDITION, "a request for the missing engine");
  require(status.error_message().contains("turbo:clause-boundaries"),
          "is told why it is missing: " + status.error_message());

  ::unsetenv("GRPARSE_CHUNK_ENGINE");
  grparse::chunking::install_chunk_engines(grparse::embedding::build_chunk_engines(local));
  digest_under(parsev1::CHUNK_ENGINE_TURBOEMBED, &status);
  require_code(status, grpc::StatusCode::FAILED_PRECONDITION, "a server with no turboembed target");
  require(status.error_message().contains("GRPARSE_TURBOEMBED_TARGET"), "names the setting");
  grparse::chunking::install_chunk_engines({});
}

void verify_the_settings_report_the_engine_that_ran() {
  parsev1::HybridChunkerOptions builtin;
  builtin.set_max_tokens(64);
  parsev1::ChunkerSettings settings;
  grparse::chunking::fill_chunker_settings(builtin, &settings);
  require(settings.hybrid().engine() == parsev1::CHUNK_ENGINE_BUILTIN &&
              settings.hybrid().tokenizer() == "wordish/1",
          "the built-in chunker names itself and its defaults");
  parsev1::HybridChunkerOptions served;
  served.set_engine(parsev1::CHUNK_ENGINE_TURBOEMBED);
  served.set_tokenizer(std::string(kModel));
  grparse::chunking::fill_chunker_settings(served, &settings);
  require(settings.hybrid().engine() == parsev1::CHUNK_ENGINE_TURBOEMBED &&
              settings.hybrid().tokenizer() == kModel && !settings.hybrid().has_image_placeholder(),
          "a turboembed run is reported as it ran, without the built-in chunker's defaults");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("turboembed-chunker-test", "passed", {
      verify_a_document_is_chunked_by_the_server,
      verify_the_budget_is_the_servers,
      verify_options_it_cannot_honor_are_refused,
      verify_a_server_failure_is_the_callers_failure,
      verify_a_call_ends_when_the_caller_or_the_clock_says_so,
      verify_a_server_that_cannot_chunk_stops_the_startup,
      verify_which_engine_a_request_gets,
      verify_a_missing_engine_is_never_stood_in_for,
      verify_the_settings_report_the_engine_that_ran,
  });
}
