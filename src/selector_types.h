#pragma once

#include <optional>
#include <string_view>

#include <grpcpp/support/status.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "org/apache/opennlp/grpc/v1/opennlp_annotations.pb.h"
#include "org/apache/opennlp/grpc/v1/opennlp_document.pb.h"

namespace grparse {

// Maps closed/semi-closed string selectors from upstream documents, collectors,
// and runtimes to their typed protobuf enums, returning std::nullopt when unknown.
std::optional<ai::pipestream::document::v1::ChangeKind> parse_change_kind(std::string_view raw);
std::optional<ai::pipestream::document::v1::NamedRangeKind> parse_named_range_kind(
    std::string_view raw);
std::optional<ai::pipestream::document::v1::IdentifierScheme> parse_identifier_scheme(
    std::string_view raw);
std::optional<ai::pipestream::document::v1::AdmonitionKind> parse_admonition_kind(
    std::string_view raw);
std::optional<org::apache::opennlp::grpc::v1::AnalysisEngine> parse_analysis_engine(
    std::string_view raw);
std::optional<ai::pipestream::parse::v1::EmbeddingBackend> parse_embedding_backend(
    std::string_view raw);
std::optional<ai::pipestream::parse::v1::EmbeddingPooling> parse_embedding_pooling(
    std::string_view raw);

// Populates the raw spelling and sets the typed enum when `raw` matches a closed
// member, or leaves the typed enum unset when `raw` is unknown.
void set_change_kind(std::string_view raw, ai::pipestream::document::v1::ChangeRecord* record);
void set_named_range_kind(std::string_view raw, ai::pipestream::document::v1::NamedRange* range);
void set_identifier_scheme(std::string_view raw,
                           ai::pipestream::document::v1::Identifier* identifier);
void set_admonition_kind(std::string_view raw, ai::pipestream::document::v1::TextItemBase* base);

template <typename Message>
void set_analysis_engine(std::string_view raw, Message* message) {
  message->set_engine(std::string(raw));
  if (const auto typed = parse_analysis_engine(raw)) {
    message->set_engine_enum(*typed);
  } else {
    message->clear_engine_enum();
  }
}

// Validates that EmbeddingModel uses the sole supported pooling strategy
// (EMBEDDING_POOLING_ATTENTION_MASK_MEAN) and consistent backend enum when set.
grpc::Status validate_embedding_model(const ai::pipestream::parse::v1::EmbeddingModel& model);

}  // namespace grparse
