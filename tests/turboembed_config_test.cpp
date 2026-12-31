// The turboembed embedding backend's environment settings: what selects it,
// what it defaults to, and that every value it cannot use stops the startup
// by name.

#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <string>

#include <grpc/grpc.h>
#include <grpcpp/support/channel_arguments.h>

#include "../src/embeddings/turboembed_config.h"
#include "grparse/document_parser_service.h"
#include "server_config.h"
#include "support/check.h"

namespace {

using grparse::embedding::read_turboembed_options;
using grparse_test::require;
using grparse_test::require_equal;
using namespace std::chrono_literals;

constexpr const char* kVars[] = {
    "GRPARSE_TURBOEMBED_MODEL",
    "GRPARSE_TURBOEMBED_DEVICE",
    "GRPARSE_TURBOEMBED_CONNECT_SECONDS",
    "GRPARSE_TURBOEMBED_BATCH_SECONDS",
    "GRPARSE_TURBOEMBED_CHUNK_SECONDS",
};

void clear_vars() {
  for (const char* name : kVars) ::unsetenv(name);
}

// What reading the options throws, or "" when they read.
std::string refusal(const std::string& backend, const std::string& target) {
  try {
    read_turboembed_options(backend, target);
  } catch (const std::invalid_argument& error) {
    return error.what();
  }
  return {};
}

void verify_defaults_and_overrides() {
  clear_vars();
  grparse::TurboEmbedOptions options = read_turboembed_options("turboembed", "turbo:8081");
  require_equal(options.target, "turbo:8081", "the target");
  require_equal(options.model, "all-minilm-l6-v2", "the default bundle");
  require_equal(options.device_kind, "gpu", "a GPU is required unless another kind is named");
  require(options.connect_timeout == 60s && options.batch_timeout == 120s, "the default timeouts");

  ::setenv("GRPARSE_TURBOEMBED_MODEL", "minilm-int8", 1);
  ::setenv("GRPARSE_TURBOEMBED_DEVICE", "npu", 1);
  ::setenv("GRPARSE_TURBOEMBED_CONNECT_SECONDS", "5", 1);
  ::setenv("GRPARSE_TURBOEMBED_BATCH_SECONDS", "3600", 1);
  ::setenv("GRPARSE_TURBOEMBED_CHUNK_SECONDS", "45", 1);
  options = read_turboembed_options("turboembed", "turbo:8081");
  require_equal(options.model, "minilm-int8", "the named bundle");
  require_equal(options.device_kind, "npu", "the named device kind");
  require(options.connect_timeout == 5s && options.batch_timeout == 3600s &&
              options.chunk_timeout == 45s,
          "the named timeouts");

  // Set and empty reads as unset, the way a compose file passes a blank through.
  for (const char* name : kVars) ::setenv(name, "", 1);
  options = read_turboembed_options("turboembed", "turbo:8081");
  require(options.model == "all-minilm-l6-v2" && options.device_kind == "gpu" &&
              options.connect_timeout == 60s && options.chunk_timeout == 300s,
          "an empty variable takes the default");
  clear_vars();
}

void verify_refusals_name_the_variable() {
  clear_vars();
  require(refusal("openvino", "turbo:8081")
              .contains("GRPARSE_EMBEDDING_BACKEND must be turboembed or unset; it is openvino"),
          "a target beside a local backend");
  require(refusal("off", "turbo:8081").contains("it is off"), "a target beside backend off");
  require(refusal("turboembed", "").contains("needs GRPARSE_TURBOEMBED_TARGET"),
          "the backend without a target");

  ::setenv("GRPARSE_TURBOEMBED_DEVICE", "auto", 1);
  require(refusal("turboembed", "turbo:8081").contains("GRPARSE_TURBOEMBED_DEVICE must be"),
          "a device kind that is not one of the three");
  clear_vars();
  for (const char* seconds : {"0", "3601", "-1", "5s", "1.5", " 5"}) {
    ::setenv("GRPARSE_TURBOEMBED_CONNECT_SECONDS", seconds, 1);
    require(refusal("turboembed", "turbo:8081")
                .contains("GRPARSE_TURBOEMBED_CONNECT_SECONDS must be"),
            std::string("connect seconds \"") + seconds + "\"");
    ::unsetenv("GRPARSE_TURBOEMBED_CONNECT_SECONDS");
    ::setenv("GRPARSE_TURBOEMBED_BATCH_SECONDS", seconds, 1);
    require(refusal("turboembed", "turbo:8081")
                .contains("GRPARSE_TURBOEMBED_BATCH_SECONDS must be"),
            std::string("batch seconds \"") + seconds + "\"");
    ::unsetenv("GRPARSE_TURBOEMBED_BATCH_SECONDS");
    ::setenv("GRPARSE_TURBOEMBED_CHUNK_SECONDS", seconds, 1);
    require(refusal("turboembed", "turbo:8081")
                .contains("GRPARSE_TURBOEMBED_CHUNK_SECONDS must be"),
            std::string("chunk seconds \"") + seconds + "\"");
    ::unsetenv("GRPARSE_TURBOEMBED_CHUNK_SECONDS");
  }
}

// The server's embedding configuration: a set target is the turboembed
// backend, with no model directory read and the batch limits still applied.
void verify_the_target_selects_the_backend() {
  clear_vars();
  ::unsetenv("GRPARSE_EMBEDDING_BACKEND");
  ::unsetenv("GRPARSE_TURBOEMBED_TARGET");
  require(grparse::read_embedding_config("/models").backend == grparse::EmbeddingBackend::disabled,
          "embeddings stay off when neither variable is set");

  ::setenv("GRPARSE_TURBOEMBED_TARGET", "turbo:8081", 1);
  ::setenv("GRPARSE_EMBEDDING_BATCH_SIZE", "256", 1);
  grparse::EmbeddingConfig config = grparse::read_embedding_config("/models");
  require(config.backend == grparse::EmbeddingBackend::turboembed &&
              config.turboembed.target == "turbo:8081",
          "the target selects the turboembed backend by itself");
  require(config.model_dir.empty(), "no model directory is named for a served model");
  require_equal(config.max_batch_size, std::size_t{256}, "the batch size setting still applies");

  ::setenv("GRPARSE_EMBEDDING_BACKEND", "turboembed", 1);
  require(grparse::read_embedding_config("/models").backend ==
              grparse::EmbeddingBackend::turboembed,
          "naming the backend beside its target is the same thing");

  for (const char* local : {"off", "cpu", "openvino", "tensorrt"}) {
    ::setenv("GRPARSE_EMBEDDING_BACKEND", local, 1);
    bool refused = false;
    try {
      grparse::read_embedding_config("/models");
    } catch (const std::invalid_argument& error) {
      refused = std::string(error.what()).contains("GRPARSE_TURBOEMBED_TARGET is set");
    }
    require(refused, std::string("a target beside GRPARSE_EMBEDDING_BACKEND=") + local);
  }

  ::unsetenv("GRPARSE_TURBOEMBED_TARGET");
  ::setenv("GRPARSE_EMBEDDING_BACKEND", "turboembed", 1);
  bool refused = false;
  try {
    grparse::read_embedding_config("/models");
  } catch (const std::invalid_argument& error) {
    refused = std::string(error.what()).contains("needs GRPARSE_TURBOEMBED_TARGET");
  }
  require(refused, "the turboembed backend without a target");
  ::unsetenv("GRPARSE_EMBEDDING_BACKEND");
  ::unsetenv("GRPARSE_EMBEDDING_BATCH_SIZE");
}

// The integer `key` holds in `arguments`, or -2 when it is not set.
int integer_argument(const grpc::ChannelArguments& arguments, std::string_view key) {
  const grpc_channel_args args = arguments.c_channel_args();
  for (size_t i = 0; i < args.num_args; i++) {
    if (key == args.args[i].key && args.args[i].type == GRPC_ARG_INTEGER) {
      return args.args[i].value.integer;
    }
  }
  return -2;
}

// A Document goes to the turboembed server in one message and its answer
// comes back in one: both up to 1 GiB, the request limit the stack's
// turboembed server runs with, which the collectors' limit is under.
void verify_the_channel_carries_a_gibibyte() {
  using grparse::embedding::kTurboembedMessageBytes;
  const grpc::ChannelArguments arguments = grparse::embedding::turboembed_channel_arguments();
  require_equal(kTurboembedMessageBytes, 1 << 30, "the limit is 1 GiB");
  require(kTurboembedMessageBytes > grparse::kMaxMessageBytes, "it is over the collectors' limit");
  require_equal(integer_argument(arguments, GRPC_ARG_MAX_SEND_MESSAGE_LENGTH),
                kTurboembedMessageBytes, "a request may be 1 GiB");
  require_equal(integer_argument(arguments, GRPC_ARG_MAX_RECEIVE_MESSAGE_LENGTH),
                kTurboembedMessageBytes, "an answer may be 1 GiB");
  const grpc::ChannelArguments collectors = grparse::collector_channel_arguments();
  for (const char* key : {GRPC_ARG_KEEPALIVE_TIME_MS, GRPC_ARG_KEEPALIVE_TIMEOUT_MS,
                          GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS}) {
    require_equal(integer_argument(arguments, key), integer_argument(collectors, key),
                  std::string("the collectors' keepalive policy is kept: ") + key);
    require(integer_argument(arguments, key) != -2, std::string(key) + " is set");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main("turboembed-config-test", "passed", {
      verify_defaults_and_overrides,
      verify_refusals_name_the_variable,
      verify_the_target_selects_the_backend,
      verify_the_channel_carries_a_gibibyte,
  });
}
