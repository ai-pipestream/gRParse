#pragma once

// The turboembed embedding backend's settings, read from the environment.
//
// Internal to src: read_embedding_config (server_config.h) calls it.

#include <string>

#include "grparse/embedding.h"

namespace grparse::embedding {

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
