#pragma once

// The turboembed embedding backend: an EmbeddingEngine that loads no model
// and embeds through a turboembed server (GRPARSE_TURBOEMBED_TARGET) over its
// bidirectional AnalysisService.AnalyzeStream.
//
// Internal to src: the engine factory and the tests share it.

#include <memory>

#include <grpcpp/channel.h>

#include "grparse/embedding.h"

namespace grparse::embedding::detail {

// Builds the engine for `config.turboembed`, on `channel` when one is given
// (the tests' fake server) and on a channel of its own to the target
// otherwise.
//
// Construction asks the server's capability listing for the served bundle
// and throws std::invalid_argument, naming the target, when the server does
// not answer within connect_timeout, does not serve the bundle, serves it
// for another task, or runs it on a device kind other than the one the
// options require. There is no other backend to fall back to: a server that
// is set and cannot be used stops the startup.
//
// The identity is the server's own: the bundle's model id, its SHA-256 as
// the revision (it covers the weights and the tokenizer as served), its
// width and its token limit. Every batch asks the listing again before it
// opens its stream, so a server that was restarted with another bundle or on
// another device kind fails the batch instead of answering under the
// identity gRParse reported at startup.
//
// embed() sends one AnalyzeDocument per text on one stream, in input order,
// with truncation off (a text over the token limit is INVALID_ARGUMENT, as
// with the local engines), mean pooling and L2 normalization asked for by
// name. Besides the statuses EmbeddingEngine::embed names it returns
// UNAVAILABLE when the server cannot be reached; that and every INTERNAL
// failure are logged and counted under backend "turboembed" (failure.h).
std::shared_ptr<EmbeddingEngine> make_turboembed_engine(
    const EmbeddingConfig& config, std::shared_ptr<grpc::Channel> channel = {});

}  // namespace grparse::embedding::detail
