#include "embedding_model_validation.h"

#include "selector_types.h"

namespace grparse {
namespace parsev1 = ai::pipestream::parse::v1;

grpc::Status validate_embedding_model(const parsev1::EmbeddingModel& model) {
  if (!model.has_pooling_mode() ||
      model.pooling_mode() != parsev1::EMBEDDING_POOLING_ATTENTION_MASK_MEAN) {
    return {grpc::StatusCode::INVALID_ARGUMENT,
            "EmbeddingModel.pooling_mode must be EMBEDDING_POOLING_ATTENTION_MASK_MEAN"};
  }
  if (model.has_backend_enum()) {
    if (!parsev1::EmbeddingBackend_IsValid(model.backend_enum()) ||
        model.backend_enum() == parsev1::EMBEDDING_BACKEND_UNSPECIFIED) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid EmbeddingModel.backend_enum"};
    }
    if (!model.backend().empty()) {
      const auto expected = parse_embedding_backend(model.backend());
      if (!expected.has_value() || *expected != model.backend_enum()) {
        return {grpc::StatusCode::INVALID_ARGUMENT,
                "EmbeddingModel.backend_enum conflicts with EmbeddingModel.backend"};
      }
    }
  }
  return grpc::Status::OK;
}

}  // namespace grparse
