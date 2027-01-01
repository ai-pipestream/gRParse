#pragma once

// The turboembed chunk engine: CHUNK_ENGINE_TURBOEMBED (parse_types.proto),
// which chunks a parsed Document through the turboembed server the
// embedding backend talks to (GRPARSE_TURBOEMBED_TARGET), with that server's
// chunker and the tokenizer of the model it serves.
//
// Internal to src: the server startup and the tests share it.

#include <memory>

#include <grpcpp/channel.h>

#include "../chunking/chunk_engine.h"
#include "grparse/embedding.h"

namespace grparse::embedding::detail {

// Builds the engine for `options`, on `channel` when one is given (the
// tests' fake server) and on a channel of its own to the target otherwise.
//
// Construction reads the served bundle from the server's capability listing
// and then chunks a one-line Document, so a server that cannot do what a
// request will need stops here and not on the first request. It throws
// std::invalid_argument, naming the target, when the server does not answer
// within connect_timeout, does not serve the bundle, does not take the
// steps of the request (a server from before turbo:clause-boundaries), or
// answers without naming the items of the Document (one from before
// turbo:source-items).
//
// One request is one AnalysisService.AnalyzeDocumentProgressive call: the
// Document as pipestream_document with its image bytes set aside
// (held_image_bytes.h; nothing is copied, and they are back before the call
// starts), the steps sentence detection, tokens, structure boundaries,
// clause boundaries, subwords and the chunker, the typed answer in UTF-8
// offsets. The answer's chunk and item layers become gRParse chunks in
// chunking/turbo_chunk_map.h.
//
// What a request sees when it cannot be chunked, with no other chunker
// tried:
//   INVALID_ARGUMENT     an option this engine does not honor, or a
//                        max_tokens the server does not take, with its reason
//   RESOURCE_EXHAUSTED   the Document is more than the server takes in one
//                        request (its --max-message-bytes; this channel
//                        carries kTurboembedMessageBytes), or its text is
//                        more than the server's graph limit, with its size
//   UNAVAILABLE          the server did not answer, or not within
//                        chunk_timeout
//   FAILED_PRECONDITION  the server refused the request, or serves another
//                        model than at startup
//   INTERNAL             a step failed on the server, or its answer cannot
//                        be read
//   CANCELLED            the caller gave up
// Every one but INVALID_ARGUMENT and CANCELLED is logged with the target.
std::shared_ptr<const chunking::ChunkEngine> make_turboembed_chunk_engine(
    const TurboEmbedOptions& options, std::shared_ptr<grpc::Channel> channel = {});

}  // namespace grparse::embedding::detail

namespace grparse::embedding {

// The chunk engines of a server with this embedding configuration, for
// chunking::install_chunk_engines.
//
//   GRPARSE_CHUNK_ENGINE   what a hybrid chunk request that names no engine
//                          gets: builtin (default) or turboembed
//
// With the turboembed embedding backend configured the turboembed engine is
// built, on `channel` when one is given. When it is the default, an engine
// that cannot be built stops the startup (std::invalid_argument, as does
// GRPARSE_CHUNK_ENGINE=turboembed without GRPARSE_TURBOEMBED_TARGET, and any
// other value). When the built-in chunker is the default, the reason is
// logged and kept instead, and a request that names CHUNK_ENGINE_TURBOEMBED
// is answered FAILED_PRECONDITION with it.
chunking::ChunkEngines build_chunk_engines(const EmbeddingConfig& config,
                                           std::shared_ptr<grpc::Channel> channel = {});

}  // namespace grparse::embedding
