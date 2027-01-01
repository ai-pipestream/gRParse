#pragma once

// The turboembed embedding backend's settings, read from the environment.
//
// Internal to src: read_embedding_config (server_config.h) calls it.

#include <string>

#include <grpcpp/support/channel_arguments.h>

#include "grparse/embedding.h"

namespace grparse::embedding {

// The largest message gRParse sends to a turboembed server or reads from
// one: 1 GiB. The turboembed server of a gRParse stack is started with that
// request limit (--max-message-bytes 1073741824; its own default is 64 MiB)
// and answers with up to as much. The collectors' kMaxMessageBytes is under
// it, so a channel with theirs would stop a message the server takes. The
// server's limit is the one that decides: a request over it comes back
// RESOURCE_EXHAUSTED in the server's words.
inline constexpr int kTurboembedMessageBytes = 1024 * 1024 * 1024;

// The arguments of a channel to a turboembed server: the collectors'
// keepalive policy (collector_channel_arguments), with
// kTurboembedMessageBytes as the message limit both ways.
grpc::ChannelArguments turboembed_channel_arguments();

// The options for the turboembed server at `target` (GRPARSE_TURBOEMBED_TARGET,
// host:port), given the embedding backend the environment named (`backend`,
// which is "turboembed" already when only the target was set).
//
// Throws std::invalid_argument when the target is set beside another
// backend, so a deployment never has two answers to where its vectors come
// from, and when the turboembed backend is named without a target.
//
//   GRPARSE_TURBOEMBED_MODEL            the served bundle's name
//                                       (default all-minilm-l6-v2)
//   GRPARSE_TURBOEMBED_DEVICE           the device kind the bundle must run
//                                       on: gpu (default), npu, or cpu as a
//                                       deliberate choice
//   GRPARSE_TURBOEMBED_CONNECT_SECONDS  how long startup waits for the
//                                       server, 1 to 3600 (default 60)
//   GRPARSE_TURBOEMBED_BATCH_SECONDS    the cap on one batch's stream, 1 to
//                                       3600 (default 120)
//   GRPARSE_TURBOEMBED_CHUNK_SECONDS    the cap on one Document's chunk call
//                                       (CHUNK_ENGINE_TURBOEMBED), 1 to 3600
//                                       (default 300)
//
// A value outside what a variable accepts throws too, naming the variable.
// Nothing here dials the server or loads a model: the engine reads the
// served bundle when it is built (turboembed_backend.h).
TurboEmbedOptions read_turboembed_options(const std::string& backend, const std::string& target);

}  // namespace grparse::embedding
