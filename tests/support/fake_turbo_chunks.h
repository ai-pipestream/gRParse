// Chunk answers of a turboembed server, for tests: a typed answer built row
// by row, and a pipeline for the fake server (fake_turboembed.h) that chunks
// a Document one text item to a chunk and can be told to fail the ways a
// real server does.  Header only, and test-only: nothing under src/ or
// include/ may include it.
#ifndef GRPARSE_TESTS_SUPPORT_FAKE_TURBO_CHUNKS_H
#define GRPARSE_TESTS_SUPPORT_FAKE_TURBO_CHUNKS_H

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "support/fake_turboembed.h"
#include "turbo_analysis.grpc.pb.h"

namespace grparse_test {

// A typed answer in UTF-8 offsets: the text grows as items are added, and
// chunk rows are laid over it by byte position.
class TurboAnswerBuilder {
 public:
  // Text no item owns, such as the blank line between two blocks.
  TurboAnswerBuilder& between(std::string_view text) {
    text_ += text;
    return *this;
  }
  // An item row over `text`, which is appended to the answer's text.
  TurboAnswerBuilder& item(std::string_view ref, std::string_view text,
                           std::string_view label = "text", bool furniture = false) {
    items_.push_back({text_.size(), text_.size() + text.size(), std::string(ref),
                      std::string(label), furniture});
    text_ += text;
    return *this;
  }
  // A chunk row over bytes [start, end) of the text so far.
  TurboAnswerBuilder& chunk(std::size_t start, std::size_t end, std::uint32_t tokens,
                            bool over_budget = false, std::uint32_t level = 0) {
    chunks_.push_back({start, end, tokens, over_budget, level});
    return *this;
  }
  // A leaf chunk from the start of item `first` to the end of item `last`.
  TurboAnswerBuilder& chunk_over(std::size_t first, std::size_t last, std::uint32_t tokens) {
    return chunk(items_.at(first).start, items_.at(last).end, tokens);
  }
  std::size_t start_of(std::size_t item) const { return items_.at(item).start; }
  std::size_t end_of(std::size_t item) const { return items_.at(item).end; }
  std::size_t size() const { return text_.size(); }

  turbo::TypedDocumentResult build(bool with_items = true) const {
    turbo::TypedDocumentResult answer;
    answer.set_raw_text(text_);
    answer.set_offsets(turbo::OFFSET_MODE_UTF8);
    if (with_items) {
      auto* layer = answer.add_layers();
      layer->set_id("turbo:source-items");
      layer->set_status(turbo::LAYER_WIRE_STATUS_OK);
      for (const Item& item : items_) {
        auto* row = layer->add_annotations();
        span(row, item.start, item.end);
        row->mutable_source_item()->set_self_ref(item.ref);
        row->mutable_source_item()->set_label(item.label);
        row->mutable_source_item()->set_furniture(item.furniture);
      }
    }
    auto* layer = answer.add_layers();
    layer->set_id("turbo:chunks");
    layer->set_status(turbo::LAYER_WIRE_STATUS_OK);
    for (const Chunk& chunk : chunks_) {
      auto* row = layer->add_annotations();
      span(row, chunk.start, chunk.end);
      row->mutable_chunk()->set_level(chunk.level);
      row->mutable_chunk()->set_model_tokens(chunk.tokens);
      row->mutable_chunk()->set_over_budget(chunk.over_budget);
    }
    return answer;
  }

 private:
  struct Item {
    std::size_t start, end;
    std::string ref, label;
    bool furniture;
  };
  struct Chunk {
    std::size_t start, end;
    std::uint32_t tokens;
    bool over_budget;
    std::uint32_t level;
  };
  static void span(turbo::TypedAnnotation* row, std::size_t start, std::size_t end) {
    auto* fragment = row->add_spans();
    fragment->set_start(static_cast<std::uint32_t>(start));
    fragment->set_end(static_cast<std::uint32_t>(end));
  }

  std::string text_;
  std::vector<Item> items_;
  std::vector<Chunk> chunks_;
};

// How the fake pipeline goes wrong.
enum class ChunkFault {
  kNone,
  kUnknownStep,     // a server from before turbo:clause-boundaries
  kNoItemLayer,     // a server from before turbo:source-items
  kStepFailed,      // a step_failed event, then a call that ends well
  kNoTyped,         // a Complete event without the typed answer
  kOtherModel,      // the subwords were counted by another bundle
  kTooLarge,        // RESOURCE_EXHAUSTED, as for a request over the size limit
  kTooMuchText,     // OUT_OF_RANGE, as for text over the server's graph limit
  kRefused,         // INVALID_ARGUMENT that is not about the budget
  kUnavailable,     // the call ends UNAVAILABLE
  kHang,            // no answer until the client gives up
};

// The pipeline: every text item with text becomes one item row and one leaf
// chunk, blocks apart by a blank line, with words + 2 as the token count.
// A budget over 254 is refused in the server's words.
class FakeTurboChunker {
 public:
  explicit FakeTurboChunker(FakeTurboEmbed* service) {
    service->set_pipeline([this](grpc::ServerContext* context,
                                 const turbo::AnalyzePipelineRequest& request,
                                 grpc::ServerWriter<turbo::AnalyzeProgressiveEvent>* events) {
      return run(context, request, events);
    });
  }
  void fail(ChunkFault fault) {
    const std::lock_guard<std::mutex> lock(mutex_);
    fault_ = fault;
  }
  // The requests seen, with each Document decoded beside its request.
  std::vector<turbo::AnalyzePipelineRequest> requests() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return requests_;
  }
  std::vector<ai::pipestream::document::v1::Document> documents() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return documents_;
  }

 private:
  static std::uint32_t tokens_in(const std::string& text) {
    std::istringstream words(text);
    std::uint32_t count = 2;
    for (std::string word; words >> word;) ++count;
    return count;
  }

  static const ai::pipestream::document::v1::TextItemBase* base_of(
      const ai::pipestream::document::v1::BaseTextItem& item) {
    namespace docv1 = ai::pipestream::document::v1;
    switch (item.item_case()) {
      case docv1::BaseTextItem::kTitle: return &item.title().base();
      case docv1::BaseTextItem::kSectionHeader: return &item.section_header().base();
      case docv1::BaseTextItem::kListItem: return &item.list_item().base();
      case docv1::BaseTextItem::kText: return &item.text().base();
      default: return nullptr;
    }
  }

  grpc::Status run(grpc::ServerContext* context, const turbo::AnalyzePipelineRequest& request,
                   grpc::ServerWriter<turbo::AnalyzeProgressiveEvent>* events) {
    namespace docv1 = ai::pipestream::document::v1;
    docv1::Document document;
    if (!document.ParseFromString(request.pipestream_document())) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "TURBO_E_INVALID_ARGUMENT: not a Document"};
    }
    ChunkFault fault = ChunkFault::kNone;
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      requests_.push_back(request);
      requests_.back().clear_pipestream_document();
      documents_.push_back(document);
      fault = fault_;
    }
    if (fault == ChunkFault::kUnknownStep) {
      return {grpc::StatusCode::INVALID_ARGUMENT,
              "TURBO_E_INVALID_ARGUMENT: unknown pipeline step 'turbo:clause-boundaries'"};
    }
    if (fault == ChunkFault::kTooLarge) {
      return {grpc::StatusCode::RESOURCE_EXHAUSTED,
              "TURBO_E_LIMIT: request of 70000000 bytes is over the 67108864 byte limit"};
    }
    if (fault == ChunkFault::kTooMuchText) {
      return {grpc::StatusCode::OUT_OF_RANGE,
              "TURBO_E_CAPACITY: pipestream_document text length 70000000 exceeds "
              "max_graph_bytes (67108864)"};
    }
    if (fault == ChunkFault::kRefused) {
      return {grpc::StatusCode::INVALID_ARGUMENT,
              "TURBO_E_INVALID_ARGUMENT: pipestream_document: body names #/texts/9, which is "
              "not in the Document"};
    }
    if (fault == ChunkFault::kUnavailable) {
      return {grpc::StatusCode::UNAVAILABLE, "the server is shutting down"};
    }
    if (fault == ChunkFault::kHang) {
      while (!context->IsCancelled()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
      return grpc::Status::CANCELLED;
    }
    const std::uint32_t budget =
        request.has_chunk_budget() ? request.chunk_budget().max_tokens() : 0;
    if (budget > 254) {
      return {grpc::StatusCode::INVALID_ARGUMENT,
              std::format("TURBO_E_INVALID_ARGUMENT field 19: chunk_budget.max_tokens {} is "
                          "over the 254 tokens one window of the model holds",
                          budget)};
    }
    if (fault == ChunkFault::kStepFailed) {
      turbo::AnalyzeProgressiveEvent failed;
      failed.mutable_step_failed()->set_step_id("turbo:subwords");
      failed.mutable_step_failed()->mutable_failure()->set_message(
          "turbo:subwords: ANNOTATOR");
      events->Write(failed);
    }
    TurboAnswerBuilder builder;
    for (int index = 0; index < document.texts_size(); ++index) {
      const docv1::TextItemBase* base = base_of(document.texts(index));
      if (base == nullptr || base->text().find_first_not_of(' ') == std::string::npos) continue;
      if (builder.size() > 0) builder.between("\n\n");
      const std::size_t start = builder.size();
      builder.item(std::format("#/texts/{}", index), base->text(), "text",
                   base->content_layer() == docv1::CONTENT_LAYER_FURNITURE);
      const std::uint32_t tokens = tokens_in(base->text());
      builder.chunk(start, builder.size(), tokens, budget != 0 && tokens > budget);
    }
    turbo::AnalyzeProgressiveEvent complete;
    auto* answer = complete.mutable_complete();
    if (fault != ChunkFault::kNoTyped) {
      *answer->mutable_typed() = builder.build(fault != ChunkFault::kNoItemLayer);
    }
    layer(answer, "turbo:sentences", "turbo-sentdetect:rules", 3, 11);
    auto* subwords = layer(answer, "turbo:subwords", "turbo:subwords", 0, 0);
    subwords->mutable_model()->set_id("sentence-transformers/all-MiniLM-L6-v2");
    subwords->mutable_model()->set_revision("1");
    subwords->mutable_model()->set_sha256(fault == ChunkFault::kOtherModel ? "ffff0000"
                                                                           : "0f17adc4");
    layer(answer, "turbo:chunks", "turbo:chunker", 2, 1000 + budget);
    events->Write(complete);
    return grpc::Status::OK;
  }

  static turbo::LayerInfo* layer(turbo::DocumentGraphResponse* answer, std::string_view id,
                                 std::string_view annotator, std::uint32_t version,
                                 std::uint64_t config_hash) {
    auto* info = answer->add_layers();
    info->set_layer(std::string(id));
    info->set_status(turbo::LAYER_WIRE_STATUS_OK);
    info->set_annotator(std::string(annotator));
    info->set_version(std::to_string(version));
    info->set_config_hash(config_hash);
    return info;
  }

  mutable std::mutex mutex_;
  ChunkFault fault_ = ChunkFault::kNone;
  std::vector<turbo::AnalyzePipelineRequest> requests_;
  std::vector<ai::pipestream::document::v1::Document> documents_;
};

}  // namespace grparse_test

#endif  // GRPARSE_TESTS_SUPPORT_FAKE_TURBO_CHUNKS_H
