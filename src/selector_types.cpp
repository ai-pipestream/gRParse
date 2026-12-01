#include "selector_types.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>

namespace grparse {
namespace {
namespace docv1 = ai::pipestream::document::v1;
namespace opennlp = org::apache::opennlp::grpc::v1;
namespace parsev1 = ai::pipestream::parse::v1;

std::string to_lower_ascii(std::string_view value) {
  std::string out(value);
  std::ranges::transform(out, out.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

template <typename Enum, std::size_t N>
std::optional<Enum> lookup_ci(
    std::string_view raw, const std::array<std::pair<std::string_view, Enum>, N>& table) {
  const std::string lowered = to_lower_ascii(raw);
  for (const auto& [name, value] : table) {
    if (lowered == name) return value;
  }
  return std::nullopt;
}
}  // namespace

std::optional<docv1::ChangeKind> parse_change_kind(std::string_view raw) {
  static constexpr std::array<std::pair<std::string_view, docv1::ChangeKind>, 3> kMap = {{
      {"insert", docv1::CHANGE_KIND_INSERT},
      {"delete", docv1::CHANGE_KIND_DELETE},
      {"format", docv1::CHANGE_KIND_FORMAT},
  }};
  return lookup_ci(raw, kMap);
}

std::optional<docv1::NamedRangeKind> parse_named_range_kind(std::string_view raw) {
  static constexpr std::array<std::pair<std::string_view, docv1::NamedRangeKind>, 2> kMap = {{
      {"named", docv1::NAMED_RANGE_KIND_NAMED},
      {"database", docv1::NAMED_RANGE_KIND_DATABASE},
  }};
  return lookup_ci(raw, kMap);
}

std::optional<docv1::IdentifierScheme> parse_identifier_scheme(std::string_view raw) {
  static constexpr std::array<std::pair<std::string_view, docv1::IdentifierScheme>, 4> kMap = {{
      {"doi", docv1::IDENTIFIER_SCHEME_DOI},
      {"pmid", docv1::IDENTIFIER_SCHEME_PMID},
      {"issn", docv1::IDENTIFIER_SCHEME_ISSN},
      {"publisher-id", docv1::IDENTIFIER_SCHEME_PUBLISHER_ID},
  }};
  return lookup_ci(raw, kMap);
}

std::optional<docv1::AdmonitionKind> parse_admonition_kind(std::string_view raw) {
  static constexpr std::array<std::pair<std::string_view, docv1::AdmonitionKind>, 6> kMap = {{
      {"info", docv1::ADMONITION_KIND_INFO},
      {"warning", docv1::ADMONITION_KIND_WARNING},
      {"note", docv1::ADMONITION_KIND_NOTE},
      {"tip", docv1::ADMONITION_KIND_TIP},
      {"important", docv1::ADMONITION_KIND_IMPORTANT},
      {"caution", docv1::ADMONITION_KIND_CAUTION},
  }};
  return lookup_ci(raw, kMap);
}

std::optional<opennlp::AnalysisEngine> parse_analysis_engine(std::string_view raw) {
  static constexpr std::array<std::pair<std::string_view, opennlp::AnalysisEngine>, 5> kMap = {{
      {"opennlp-me", opennlp::ANALYSIS_ENGINE_OPENNLP_ME},
      {"onnx", opennlp::ANALYSIS_ENGINE_ONNX},
      {"rules", opennlp::ANALYSIS_ENGINE_RULES},
      {"dictionary", opennlp::ANALYSIS_ENGINE_DICTIONARY},
      {"uax29", opennlp::ANALYSIS_ENGINE_UAX29},
  }};
  return lookup_ci(raw, kMap);
}

std::optional<parsev1::EmbeddingBackend> parse_embedding_backend(std::string_view raw) {
  static constexpr std::array<std::pair<std::string_view, parsev1::EmbeddingBackend>, 3> kMap = {{
      {"cpu", parsev1::EMBEDDING_BACKEND_CPU},
      {"openvino", parsev1::EMBEDDING_BACKEND_OPENVINO},
      {"tensorrt", parsev1::EMBEDDING_BACKEND_TENSORRT},
  }};
  return lookup_ci(raw, kMap);
}

std::optional<parsev1::EmbeddingPooling> parse_embedding_pooling(std::string_view raw) {
  static constexpr std::array<std::pair<std::string_view, parsev1::EmbeddingPooling>, 2> kMap = {{
      {"attention-mask-mean", parsev1::EMBEDDING_POOLING_ATTENTION_MASK_MEAN},
      {"attention_mask_mean", parsev1::EMBEDDING_POOLING_ATTENTION_MASK_MEAN},
  }};
  return lookup_ci(raw, kMap);
}

void set_change_kind(std::string_view raw, docv1::ChangeRecord* record) {
  record->set_kind(std::string(raw));
  if (const auto typed = parse_change_kind(raw)) {
    record->set_kind_enum(*typed);
  } else {
    record->clear_kind_enum();
  }
}

void set_named_range_kind(std::string_view raw, docv1::NamedRange* range) {
  range->set_kind(std::string(raw));
  if (const auto typed = parse_named_range_kind(raw)) {
    range->set_kind_enum(*typed);
  } else {
    range->clear_kind_enum();
  }
}

void set_identifier_scheme(std::string_view raw, docv1::Identifier* identifier) {
  identifier->set_kind(std::string(raw));
  if (const auto typed = parse_identifier_scheme(raw)) {
    identifier->set_scheme(*typed);
  } else {
    identifier->clear_scheme();
  }
}

void set_admonition_kind(std::string_view raw, docv1::TextItemBase* base) {
  base->set_admonition_kind(std::string(raw));
  if (const auto typed = parse_admonition_kind(raw)) {
    base->set_admonition_kind_enum(*typed);
  } else {
    base->clear_admonition_kind_enum();
  }
}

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
