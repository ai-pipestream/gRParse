#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <grpcpp/support/status.h>

namespace grparse {

using EmbeddingCancelled = std::function<bool()>;

// Immutable identity of the loaded artifacts and preprocessing, not an alias
// supplied by the request. All backends serving the same model must agree on
// every field except backend. revision identifies weights AND tokenizer.
struct EmbeddingModelIdentity {
  std::string model_id;
  std::string revision;
  // "cpu", "openvino", "tensorrt", or "turboembed" (a turboembed server over
  // gRPC); no silent fallback.
  std::string backend;
  std::string pooling;  // e.g. "attention-mask-mean"
  std::size_t dimensions = 0;
  std::size_t max_input_tokens = 0;  // includes special tokens
  bool normalized = true;

  bool operator==(const EmbeddingModelIdentity&) const = default;
};

struct EmbeddingBatchResult {
  EmbeddingModelIdentity model;
  // Exactly one finite vector per input, in input order. No partial success.
  std::vector<std::vector<float>> vectors;
};

class EmbeddingEngine {
 public:
  virtual ~EmbeddingEngine() = default;
  virtual EmbeddingModelIdentity identity() const = 0;
  virtual std::size_t max_batch_size() const = 0;

  // Thread-safe: implementations must pool or serialize native contexts with
  // cancellation-aware waits. Do not retain inputs or the callback. Return
  // CANCELLED when cancelled, INVALID_ARGUMENT for text exceeding the model's
  // token limit (never silently truncate), INTERNAL for inference failures.
  // Tokenization, pooling and normalization must match across native backends.
  // Check cancellation before/after inference even if a device call cannot be
  // interrupted. Populate result only on success; do not expose text in errors.
  // An engine that fails a batch INTERNAL says why on the server before it
  // returns: a log line with the vendor's error and a count in
  // grparse_embedding_failures_total (src/embeddings/failure.h). Its caller
  // passes the status on and does neither again.
  virtual grpc::Status embed(const std::vector<std::string>& texts,
                             const EmbeddingCancelled& cancelled,
                             EmbeddingBatchResult* result) = 0;
};

enum class EmbeddingBackend { disabled, cpu, openvino, tensorrt, turboembed };

// The turboembed server the turboembed backend embeds through
// (src/embeddings/turboembed_backend.h). gRParse loads no embedding model
// itself under this backend: the model, its tokenizer and its device are the
// server's, read back from its capability listing.
struct TurboEmbedOptions {
  std::string target;  // host:port (GRPARSE_TURBOEMBED_TARGET)
  // The served bundle's name, as the server's capability listing names it.
  std::string model = "all-minilm-l6-v2";
  // The device kind the bundle must report: "gpu", "npu" or "cpu". A bundle
  // on any other kind fails startup and every later batch; cpu is a
  // deliberate choice, never what a missing GPU turns into.
  std::string device_kind = "gpu";
  // How long startup waits for the server to answer its capability listing.
  std::chrono::milliseconds connect_timeout{60000};
  // The cap on one batch's stream, beside the caller's own cancellation.
  std::chrono::milliseconds batch_timeout{120000};
  // The cap on one Document's chunk call (CHUNK_ENGINE_TURBOEMBED), beside
  // the caller's own cancellation.
  std::chrono::milliseconds chunk_timeout{300000};
};

struct EmbeddingConfig {
  EmbeddingBackend backend = EmbeddingBackend::disabled;
  TurboEmbedOptions turboembed;
  std::filesystem::path model_dir;
  std::string device = "GPU";  // native OpenVINO device
  // Compiled-blob cache for the native OpenVINO device (GRPARSE_OPENVINO_CACHE_DIR,
  // the directory the ONNX Runtime sessions use too); empty disables it.
  std::string openvino_cache_dir;
  int gpu_index = 0;           // native TensorRT device
  std::size_t max_batch_size = 32;
  std::size_t max_batch_bytes = 1024 * 1024;
  std::size_t max_response_bytes = 64 * 1024 * 1024;
};

// Backend owner implements this factory. Disabled returns null without loading
// artifacts. An unavailable explicitly selected backend or bad artifact fails
// startup; it must never fall back to another backend or a synthetic vector.
std::shared_ptr<EmbeddingEngine> make_embedding_engine(const EmbeddingConfig& config);

}  // namespace grparse
