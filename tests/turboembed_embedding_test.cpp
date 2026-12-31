// The turboembed embedding backend against an in-process AnalysisService:
// what it reads from the capability listing, how a batch travels over the
// bidirectional stream, and that every way the server can fail it is a
// failure the caller sees, the log says and the metrics count.

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../src/embeddings/turboembed_backend.h"
#include "../src/model_placement.h"
#include "grparse/chunk_embeddings.h"
#include "grparse/prometheus_metrics.h"
#include "grparse_session_ep.h"
#include "support/check.h"
#include "support/fake_turboembed.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using grparse::EmbeddingFailureStage;
using grparse_test::FakeTurboEmbed;
using grparse_test::require;
using grparse_test::require_equal;
using grparse_test::TurboAnswer;
using grparse_test::TurboEmbedServer;
namespace turbo = grparse_test::turbo;
using namespace std::chrono_literals;

grparse::EmbeddingConfig config_for(const TurboEmbedServer& server) {
  grparse::EmbeddingConfig config;
  config.backend = grparse::EmbeddingBackend::turboembed;
  config.turboembed.target = server.target();
  config.turboembed.connect_timeout = 5s;
  config.turboembed.batch_timeout = 10s;
  config.max_batch_size = 64;
  return config;
}

std::shared_ptr<grparse::EmbeddingEngine> engine_for(const TurboEmbedServer& server) {
  return grparse::embedding::detail::make_turboembed_engine(config_for(server));
}

// "0", "1", ... : the fake answers each with the vector of its number.
std::vector<std::string> numbered(std::size_t count) {
  std::vector<std::string> texts;
  for (std::size_t index = 0; index < count; ++index) texts.push_back(std::to_string(index));
  return texts;
}

uint64_t failures(EmbeddingFailureStage stage) {
  return grparse::pipeline_telemetry().embedding("turboembed").failed(stage);
}

// Fails with both codes when `status` is not `want`.
void require_code(const grpc::Status& status, grpc::StatusCode want, const std::string& what) {
  require_equal(static_cast<int>(status.error_code()), static_cast<int>(want),
                what + " (status code; message: " + status.error_message() + ")");
}

// Runs `body` with stderr redirected into a pipe and returns what it wrote.
template <typename Body>
std::string captured_stderr(Body body) {
  int ends[2];
  require(::pipe(ends) == 0, "a pipe for the capture");
  std::fflush(stderr);
  const int saved = ::dup(STDERR_FILENO);
  ::dup2(ends[1], STDERR_FILENO);
  ::close(ends[1]);
  body();
  std::fflush(stderr);
  ::dup2(saved, STDERR_FILENO);
  ::close(saved);
  std::string out;
  char buffer[4096];
  for (ssize_t got; (got = ::read(ends[0], buffer, sizeof buffer)) > 0;) {
    out.append(buffer, static_cast<size_t>(got));
  }
  ::close(ends[0]);
  return out;
}

// What building an engine against `server` throws, or "" when it builds.
std::string startup_error(const grparse::EmbeddingConfig& config) {
  try {
    grparse::embedding::detail::make_turboembed_engine(config);
  } catch (const std::invalid_argument& error) {
    return error.what();
  }
  return {};
}

// The identity and the placement are the server's own, read from its listing.
void verify_identity_and_placement_come_from_the_listing() {
  FakeTurboEmbed service;
  TurboEmbedServer server(&service);
  grparse::reset_ort_placements();
  const auto engine = engine_for(server);

  const grparse::EmbeddingModelIdentity identity = engine->identity();
  require_equal(identity.model_id, "sentence-transformers/all-MiniLM-L6-v2", "the model id");
  require_equal(identity.revision, "0f17adc4", "the revision is the bundle's SHA-256");
  require_equal(identity.backend, "turboembed", "the backend");
  require_equal(identity.pooling, "attention-mask-mean", "the pooling");
  require_equal(identity.dimensions, std::size_t{384}, "the width");
  require_equal(identity.max_input_tokens, std::size_t{256}, "the token limit");
  require(identity.normalized, "the vectors are normalized");

  const auto placements = grparse::ort_placements();
  require_equal(placements.size(), std::size_t{1}, "one placement row");
  require_equal(placements[0].model, "embeddings", "the row's model");
  require(placements[0].actual == grparse::OrtEp::kTurboEmbed &&
              placements[0].requested == grparse::OrtEp::kTurboEmbed,
          "the row names turboembed as asked for and as run");
  require_equal(placements[0].device, "levelzero:0", "the device as the server names it");
  require_equal(placements[0].identity.name, "Intel(R) Graphics [0xe223]",
                "the device its runtime reports");
  require_equal(grparse::describe_placement(placements[0]),
                "TurboEmbed (levelzero:0: Intel(R) Graphics [0xe223]), 1 session",
                "the startup line");

  // A sibling context limit under the truncation limit is the one that binds.
  service.edit_bundle([](turbo::BundleCapabilities* bundle) { bundle->set_truncate_limit(128); });
  require_equal(engine_for(server)->identity().max_input_tokens, std::size_t{128},
                "the smaller of the two token limits");
}

// One stream per batch, every answer in input order, with the server's own
// window of documents in flight and the options asked for by name.
void verify_a_batch_travels_one_stream_in_order() {
  FakeTurboEmbed service;
  TurboEmbedServer server(&service);
  const auto engine = engine_for(server);
  // The fake answers nothing until it holds a whole window (4, its batch
  // limit), so a client that waited for each answer would never finish.
  service.hold_back(4);

  grparse::EmbeddingBatchResult result;
  const std::vector<std::string> texts = numbered(23);
  const grpc::Status status = engine->embed(texts, {}, &result);
  require(status.ok(), "the batch embeds: " + status.error_message());
  require_equal(result.vectors.size(), texts.size(), "one vector per text");
  for (std::size_t index = 0; index < texts.size(); ++index) {
    require(result.vectors[index] == grparse_test::turbo_vector(index),
            "vector " + std::to_string(index) + " is its own text's");
  }
  require_equal(result.model.revision, "0f17adc4", "the result names the model");
  require_equal(service.streams(), 1, "the whole batch went over one stream");

  const auto headers = service.headers();
  require(headers[0].order() == turbo::ANALYZE_ORDER_INPUT && headers[0].max_inflight() == 4,
          "the header asks for input order and the server's window");
  const auto documents = service.documents();
  require_equal(documents.size(), texts.size(), "every text was sent once");
  for (std::size_t index = 0; index < documents.size(); ++index) {
    const auto& document = documents[index];
    require(document.id() == std::to_string(index) && document.text() == texts[index] &&
                document.model() == "all-minilm-l6-v2" &&
                document.output() == turbo::ANALYZE_OUTPUT_VECTORS,
            "document " + std::to_string(index) + " carries its text and the bundle");
    require(document.options().truncate() == 1 && document.options().pooling() == 1 &&
                document.options().normalize() == 2,
            "truncation off, mean pooling and L2 normalization are asked for by name");
  }

  // The server's stream limits win over the bundle's batch limit.
  auto listing = grparse_test::minilm_listing();
  listing.mutable_server()->mutable_stream()->set_max_inflight_items_per_stream(9);
  listing.mutable_server()->mutable_stream()->set_max_queued_items_per_stream(7);
  service.set_listing(listing);
  service.hold_back(7);
  require(engine->embed(texts, {}, &result).ok(), "the batch embeds under the stream limits");
  require_equal(service.headers().back().max_inflight(), std::uint32_t{7},
                "the window is the smaller stream limit");

  // No texts: no stream, an empty answer.
  const int streams = service.streams();
  require(engine->embed({}, {}, &result).ok() && result.vectors.empty(), "an empty batch is OK");
  require_equal(service.streams(), streams, "and opens no stream");
}

// A text over the model's token limit is the caller's error, as with the
// local engines; it is never truncated into a vector.
void verify_an_over_long_text_is_invalid_argument() {
  FakeTurboEmbed service;
  TurboEmbedServer server(&service);
  const auto engine = engine_for(server);
  service.answer("2", TurboAnswer::kOverCapacity);
  grparse::reset_pipeline_telemetry();

  grparse::EmbeddingBatchResult result;
  result.vectors.push_back({7.0F});
  const grpc::Status status = engine->embed(numbered(5), {}, &result);
  require_code(status, grpc::StatusCode::INVALID_ARGUMENT, "the status");
  require_equal(status.error_message(), "embedding text exceeds 256 tokens; use smaller chunks",
                "the message");
  require(result.vectors.size() == 1 && result.vectors[0] == std::vector<float>{7.0F},
          "a failed batch leaves the result as it was");
  require_equal(
      failures(EmbeddingFailureStage::kInference) + failures(EmbeddingFailureStage::kOutput),
      uint64_t{0}, "a caller error is not a backend failure");
}

// One answer the backend cannot believe fails the whole batch: counted,
// logged with the reason, and generic to the caller.
void verify_a_bad_answer_fails_the_batch() {
  struct Case {
    TurboAnswer answer;
    EmbeddingFailureStage stage;
    std::string_view logged;
  };
  const Case cases[] = {
      {TurboAnswer::kFailure, EmbeddingFailureStage::kInference, "turbo code 258"},
      {TurboAnswer::kWrongId, EmbeddingFailureStage::kOutput, "arrived where document 1 was due"},
      {TurboAnswer::kWrongWidth, EmbeddingFailureStage::kOutput, "of width 768"},
      {TurboAnswer::kShortData, EmbeddingFailureStage::kOutput, "1532 bytes"},
      {TurboAnswer::kQuantized, EmbeddingFailureStage::kOutput, "quantization 1"},
      {TurboAnswer::kTruncated, EmbeddingFailureStage::kOutput, "truncated a text"},
      {TurboAnswer::kWrongVersion, EmbeddingFailureStage::kOutput, "bundle revision 2"},
      {TurboAnswer::kNoOutcome, EmbeddingFailureStage::kOutput, "no vectors"},
  };
  for (const Case& one : cases) {
    FakeTurboEmbed service;
    TurboEmbedServer server(&service);
    const auto engine = engine_for(server);
    service.answer("1", one.answer);
    grparse::reset_pipeline_telemetry();

    grparse::EmbeddingBatchResult result;
    grpc::Status status;
    const std::string log =
        captured_stderr([&] { status = engine->embed(numbered(3), {}, &result); });
    const std::string what = " (" + std::string(one.logged) + ")";
    require_code(status, grpc::StatusCode::INTERNAL, "the status" + what);
    require(!status.error_message().contains("quarterly") &&
                !status.error_message().contains("258"),
            "the caller's message carries nothing the server wrote" + what);
    require(result.vectors.empty(), "no vector of the batch is kept" + what);
    require(log.contains("backend=turboembed") && log.contains(one.logged),
            "the log says what was wrong" + what + ": " + log);
    require_equal(failures(one.stage), uint64_t{1},
                  "the failure is counted under its stage" + what);
  }
}

// A set server that cannot be used stops the startup, naming the reason.
void verify_startup_fails_when_the_server_cannot_serve() {
  FakeTurboEmbed service;
  TurboEmbedServer server(&service);
  const grparse::EmbeddingConfig config = config_for(server);

  service.edit_bundle([](turbo::BundleCapabilities* bundle) {
    bundle->mutable_execution()->set_backend(turbo::DEVICE_BACKEND_CPU);
    bundle->mutable_execution()->set_kind(turbo::DEVICE_KIND_CPU);
    bundle->mutable_execution()->set_device_name("Xeon");
  });
  std::string error = startup_error(config);
  require(error.contains(server.target()) && error.contains("runs on a cpu device (cpu: Xeon)") &&
              error.contains("GRPARSE_TURBOEMBED_DEVICE requires gpu"),
          "a bundle on the CPU is refused when a GPU is required: " + error);
  grparse::EmbeddingConfig cpu_by_choice = config;
  cpu_by_choice.turboembed.device_kind = "cpu";
  require(startup_error(cpu_by_choice).empty(), "and accepted when the CPU was asked for by name");

  service.set_listing(grparse_test::minilm_listing());
  service.edit_bundle([](turbo::BundleCapabilities* bundle) { bundle->set_task("TASK_NER"); });
  error = startup_error(config);
  require(error.contains("serves TASK_NER, not TASK_EMBED"), "another task is refused: " + error);

  service.set_listing(grparse_test::minilm_listing());
  grparse::EmbeddingConfig other_model = config;
  other_model.turboembed.model = "bge-m3";
  error = startup_error(other_model);
  require(error.contains("does not serve a bundle named bge-m3 (it serves: all-minilm-l6-v2)"),
          "a bundle the server does not have is refused: " + error);

  server.stop();
  grparse::EmbeddingConfig gone = config;
  gone.turboembed.connect_timeout = 300ms;
  error = startup_error(gone);
  require(error.contains(server.target()) &&
              error.contains("did not answer its capability listing"),
          "a server that is not there is refused: " + error);
  grparse::EmbeddingConfig no_target;
  no_target.backend = grparse::EmbeddingBackend::turboembed;
  require(startup_error(no_target).contains("GRPARSE_TURBOEMBED_TARGET"), "no target is refused");
}

// A server that changed under a running gRParse fails the batch instead of
// answering under the identity and the device reported at startup.
void verify_a_changed_server_fails_the_batch() {
  FakeTurboEmbed service;
  TurboEmbedServer server(&service);
  const auto engine = engine_for(server);
  grparse::EmbeddingBatchResult result;
  grpc::Status status;

  // Moved to the CPU: the listing says so, and no document is sent.
  service.edit_bundle([](turbo::BundleCapabilities* bundle) {
    bundle->mutable_execution()->set_backend(turbo::DEVICE_BACKEND_CPU);
    bundle->mutable_execution()->set_kind(turbo::DEVICE_KIND_CPU);
  });
  grparse::reset_pipeline_telemetry();
  std::string log = captured_stderr([&] { status = engine->embed(numbered(2), {}, &result); });
  require_code(status, grpc::StatusCode::INTERNAL, "a server now on the CPU fails the batch");
  require(log.contains("runs on a cpu device") && log.contains(server.target()),
          "the log names the device and the server: " + log);
  require_equal(failures(EmbeddingFailureStage::kInference), uint64_t{1}, "and it is counted");
  require_equal(service.streams(), 0, "no text went to the changed server");

  // Same device, other bundle bytes.
  service.set_listing(grparse_test::minilm_listing());
  service.edit_bundle([](turbo::BundleCapabilities* bundle) {
    bundle->mutable_model()->set_sha256("ffff0000");
  });
  log = captured_stderr([&] { status = engine->embed(numbered(2), {}, &result); });
  require(status.error_code() == grpc::StatusCode::INTERNAL &&
              log.contains("changed since startup") && log.contains("ffff0000"),
          "a swapped bundle fails the batch: " + log);

  // Back as it was: the next batch works.
  service.set_listing(grparse_test::minilm_listing());
  require(engine->embed(numbered(2), {}, &result).ok(), "the engine recovers with the server");
}

// A stream that breaks, and a server that went away, are UNAVAILABLE: the
// caller can tell them from a bad batch, and both are logged and counted.
void verify_a_lost_server_is_unavailable() {
  FakeTurboEmbed service;
  TurboEmbedServer server(&service);
  const auto engine = engine_for(server);
  service.answer("3", TurboAnswer::kBreakStream);
  grparse::reset_pipeline_telemetry();

  grparse::EmbeddingBatchResult result;
  grpc::Status status;
  std::string log = captured_stderr([&] { status = engine->embed(numbered(6), {}, &result); });
  require_code(status, grpc::StatusCode::UNAVAILABLE, "a broken stream");
  require_equal(status.error_message(), "turboembed server unavailable",
                "the caller's message carries nothing the server wrote");
  require(log.contains("stream ended after 3 of 6 answers") && log.contains("device lost"),
          "the log says how far the stream got and why it ended: " + log);
  require(result.vectors.empty(), "the three answers that arrived are not kept");
  require_equal(failures(EmbeddingFailureStage::kInference), uint64_t{1}, "it is counted");

  server.stop();
  log = captured_stderr([&] { status = engine->embed(numbered(2), {}, &result); });
  require_code(status, grpc::StatusCode::UNAVAILABLE, "a server that went away");
  require(log.contains("capability listing at " + server.target()), "the log names it: " + log);
  require_equal(failures(EmbeddingFailureStage::kInference), uint64_t{2}, "and it is counted too");
}

// Cancelling the request ends the stream instead of waiting out the server.
void verify_cancellation_ends_the_stream() {
  FakeTurboEmbed service;
  TurboEmbedServer server(&service);
  const auto engine = engine_for(server);
  service.answer("1", TurboAnswer::kHang);
  grparse::reset_pipeline_telemetry();

  grparse::EmbeddingBatchResult result;
  const auto started = std::chrono::steady_clock::now();
  const auto cancelled = [&] { return std::chrono::steady_clock::now() - started > 200ms; };
  const grpc::Status status = engine->embed(numbered(3), cancelled, &result);
  require_code(status, grpc::StatusCode::CANCELLED, "the status");
  require(std::chrono::steady_clock::now() - started < 5s, "well inside the batch timeout");
  require(result.vectors.empty(), "nothing is kept");
  require_equal(failures(EmbeddingFailureStage::kInference), uint64_t{0},
                "a cancelled batch is not a backend failure");

  require_code(engine->embed(numbered(2), [] { return true; }, &result),
               grpc::StatusCode::CANCELLED, "cancelled before it starts");
}

// The batch limits of the configuration hold before anything is sent.
void verify_batch_limits_hold_before_the_stream() {
  FakeTurboEmbed service;
  TurboEmbedServer server(&service);
  grparse::EmbeddingConfig config = config_for(server);
  config.max_batch_size = 3;
  config.max_batch_bytes = 8;
  const auto engine = grparse::embedding::detail::make_turboembed_engine(config);
  grparse::EmbeddingBatchResult result;

  require_equal(engine->max_batch_size(), std::size_t{3}, "the batch size is the configured one");
  require_code(engine->embed(numbered(4), {}, &result), grpc::StatusCode::INVALID_ARGUMENT,
               "more texts than the batch size");
  require(engine->embed({"123456789"}, {}, &result).error_code() ==
              grpc::StatusCode::RESOURCE_EXHAUSTED,
          "more bytes than the batch limit");
  require(engine->embed({"\xff\xfe"}, {}, &result).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT,
          "text that is not UTF-8");
  require(engine->embed({"1"}, {}, nullptr).error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "no result to fill");
  require_equal(service.streams(), 0, "none of them opened a stream");
}

// The chunk embedder accepts the engine and reports it on the wire.
void verify_the_chunk_embedder_reports_the_backend() {
  FakeTurboEmbed service;
  TurboEmbedServer server(&service);
  const grparse::ChunkEmbedder embedder(engine_for(server), config_for(server));

  const parsev1::EmbeddingCapabilities capabilities = embedder.capabilities();
  require(capabilities.model().backend() == "turboembed" &&
              capabilities.model().backend_enum() == parsev1::EMBEDDING_BACKEND_TURBOEMBED,
          "the capabilities name the turboembed backend");
  require_equal(capabilities.model().revision(), "0f17adc4", "and the served bundle");

  std::vector<parsev1::Chunk> chunks(2);
  chunks[0].set_text("5");
  chunks[1].set_text("9");
  parsev1::EmbeddingOptions options;
  options.set_enabled(true);
  const grpc::Status status = embedder.embed(options, {}, &chunks);
  require(status.ok(), "the chunks embed: " + status.error_message());
  require(chunks[1].embedding().values_size() == 384 && chunks[1].embedding().values(9) == 1.0F &&
              chunks[1].embedding().model().backend_enum() == parsev1::EMBEDDING_BACKEND_TURBOEMBED,
          "each chunk carries its own vector and the model that made it");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("turboembed-embedding-test", "passed", {
      verify_identity_and_placement_come_from_the_listing,
      verify_a_batch_travels_one_stream_in_order,
      verify_an_over_long_text_is_invalid_argument,
      verify_a_bad_answer_fails_the_batch,
      verify_startup_fails_when_the_server_cannot_serve,
      verify_a_changed_server_fails_the_batch,
      verify_a_lost_server_is_unavailable,
      verify_cancellation_ends_the_stream,
      verify_batch_limits_hold_before_the_stream,
      verify_the_chunk_embedder_reports_the_backend,
  });
}
