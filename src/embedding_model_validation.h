#pragma once

#include <grpcpp/support/status.h>

#include "ai/pipestream/parse/v1/parse_types.pb.h"

namespace grparse {

// Validates that EmbeddingModel uses the sole supported pooling strategy
// (EMBEDDING_POOLING_ATTENTION_MASK_MEAN) and consistent backend enum when set.
// Kept apart from selector_types.h so the selector mappers stay free of gRPC
// and build in the standalone fuzz project.
grpc::Status validate_embedding_model(const ai::pipestream::parse::v1::EmbeddingModel& model);

}  // namespace grparse
