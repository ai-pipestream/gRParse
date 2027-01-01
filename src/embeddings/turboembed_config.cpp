#include "turboembed_config.h"

#include <charconv>
#include <chrono>
#include <cstdlib>
#include <format>
#include <stdexcept>
#include <string_view>

#include "grparse/document_parser_service.h"

namespace grparse::embedding {
namespace {

std::string_view setting(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? std::string_view() : std::string_view(value);
}

// Whole seconds in [1, 3600]; unset or empty takes `fallback`.
std::chrono::seconds seconds_setting(const char* name, int fallback) {
  const std::string_view value = setting(name);
  if (value.empty()) return std::chrono::seconds(fallback);
  int parsed = 0;
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (error != std::errc() || end != value.data() + value.size() || parsed < 1 || parsed > 3600) {
    throw std::invalid_argument(
        std::format("{} must be a whole number of seconds from 1 to 3600", name));
  }
  return std::chrono::seconds(parsed);
}

}  // namespace

grpc::ChannelArguments turboembed_channel_arguments() {
  CollectorChannelOptions options;
  options.max_message_bytes = kTurboembedMessageBytes;
  return collector_channel_arguments(options);
}

TurboEmbedOptions read_turboembed_options(const std::string& backend, const std::string& target) {
  if (backend != "turboembed") {
    throw std::invalid_argument(std::format(
        "GRPARSE_TURBOEMBED_TARGET is set, so GRPARSE_EMBEDDING_BACKEND must be turboembed or "
        "unset; it is {}",
        backend));
  }
  if (target.empty()) {
    throw std::invalid_argument(
        "GRPARSE_EMBEDDING_BACKEND=turboembed needs GRPARSE_TURBOEMBED_TARGET (host:port)");
  }
  TurboEmbedOptions options;
  options.target = target;
  if (const std::string_view model = setting("GRPARSE_TURBOEMBED_MODEL"); !model.empty()) {
    options.model = model;
  }
  if (const std::string_view kind = setting("GRPARSE_TURBOEMBED_DEVICE"); !kind.empty()) {
    if (kind != "gpu" && kind != "npu" && kind != "cpu") {
      throw std::invalid_argument("GRPARSE_TURBOEMBED_DEVICE must be gpu, npu or cpu");
    }
    options.device_kind = kind;
  }
  options.connect_timeout = seconds_setting("GRPARSE_TURBOEMBED_CONNECT_SECONDS", 60);
  options.batch_timeout = seconds_setting("GRPARSE_TURBOEMBED_BATCH_SECONDS", 120);
  options.chunk_timeout = seconds_setting("GRPARSE_TURBOEMBED_CHUNK_SECONDS", 300);
  return options;
}

}  // namespace grparse::embedding
