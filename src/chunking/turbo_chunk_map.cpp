#include "turbo_chunk_map.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "../render/renderer_base.h"
#include "covered_items.h"
#include "token_counter.h"

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace turbo = ::turbo::result::v1;

namespace {

constexpr std::string_view kChunkLayer = "turbo:chunks";
constexpr std::string_view kItemLayer = "turbo:source-items";

// A half-open byte range of the answer's text.
struct Span {
  std::size_t start = 0;
  std::size_t end = 0;
};

// One row of turbo:source-items.
struct Item {
  Span span;
  const turbo::SourceItemAnnotation* row = nullptr;
};

grpc::Status unreadable(std::string detail) {
  return {grpc::StatusCode::INTERNAL, "turboembed chunk answer: " + std::move(detail)};
}

const turbo::TypedLayer* default_layer(const turbo::TypedDocumentResult& answer,
                                       std::string_view id) {
  const auto found = std::ranges::find_if(answer.layers(), [id](const turbo::TypedLayer& layer) {
    return layer.id() == id && layer.instance().empty();
  });
  return found == answer.layers().end() ? nullptr : &*found;
}

// A span must lie in `text` and may not cut a character in two.
bool on_characters(std::string_view text, const Span& span) {
  const auto starts_character = [text](std::size_t at) {
    return at == text.size() || (static_cast<unsigned char>(text[at]) & 0xC0U) != 0x80U;
  };
  return span.start <= span.end && span.end <= text.size() && starts_character(span.start) &&
         starts_character(span.end);
}

// The range a row covers, first fragment to last; nothing for a row
// without fragments.
std::optional<Span> span_of(const turbo::TypedAnnotation& row) {
  if (row.spans().empty()) return std::nullopt;
  return Span{row.spans(0).start(), row.spans(row.spans_size() - 1).end()};
}

// The span of each row of `layer`, checked against the text.
grpc::Status ordered_spans(const turbo::TypedLayer& layer, std::string_view text,
                           std::vector<Span>* spans) {
  if (layer.status() != turbo::LAYER_WIRE_STATUS_OK) {
    return unreadable(std::format(
        "layer {} did not run ({}, turbo code {})", layer.id(),
        turbo::LayerErrorKind_Name(layer.error().kind()), layer.error().turbo_code()));
  }
  spans->reserve(static_cast<std::size_t>(layer.annotations_size()));
  for (const turbo::TypedAnnotation& row : layer.annotations()) {
    const std::optional<Span> span = span_of(row);
    if (!span.has_value() || !on_characters(text, *span)) {
      return unreadable(std::format("row {} of {} has no span on the characters of its text",
                                    spans->size(), layer.id()));
    }
    spans->push_back(*span);
  }
  return grpc::Status::OK;
}

grpc::Status read_items(const turbo::TypedLayer& layer, std::string_view text,
                        std::vector<Item>* items) {
  std::vector<Span> spans;
  if (grpc::Status read = ordered_spans(layer, text, &spans); !read.ok()) return read;
  items->reserve(spans.size());
  for (std::size_t index = 0; index < spans.size(); ++index) {
    const turbo::TypedAnnotation& row = layer.annotations(static_cast<int>(index));
    if (!row.has_source_item() || row.source_item().self_ref().empty()) {
      return unreadable(std::format("row {} of {} names no item", index, kItemLayer));
    }
    if (index > 0 && spans[index].start < spans[index - 1].end) {
      return unreadable(std::format("row {} of {} starts inside the row before it", index,
                                    kItemLayer));
    }
    items->push_back({spans[index], &row.source_item()});
  }
  return grpc::Status::OK;
}

// A chunk's place in the document's own text stream, built from the places
// of the text items it covers.
class StreamSpan {
 public:
  // `covered` is the part of `item` the chunk holds, in bytes of `text`.
  void add(const CoveredItems& document, std::string_view text, const Item& item,
           const Span& covered) {
    const std::string& ref = item.row->self_ref();
    const std::string* own = document.text(ref);
    if (own == nullptr) return;  // a table or a picture has no row in the stream
    const OffsetEntry* entry = document.offsets(ref);
    if (entry == nullptr) return;  // the walk's fold has marked the span incomplete
    if (covered.start == item.span.start && covered.end == item.span.end) {
      widen(entry->start, entry->end);
      return;
    }
    // The chunk cuts the item. A position inside it is exact only when the
    // answer's text of the item is the document's, which the offset row
    // measures; blanks around it are all that server takes off.
    const std::string_view served = text.substr(item.span.start, item.span.end - item.span.start);
    const std::size_t lead = std::string_view(*own).find(served);
    if (lead == std::string_view::npos ||
        entry->end - entry->start != codepoint_length(*own)) {
      exact_ = false;
      return;
    }
    const std::uint64_t base =
        entry->start + codepoint_length(std::string_view(*own).substr(0, lead));
    widen(base + codepoint_length(served.substr(0, covered.start - item.span.start)),
          base + codepoint_length(served.substr(0, covered.end - item.span.start)));
  }

  // Writes the span over what the walk's fold left on `chunk`: nothing
  // when an item could not be placed.
  void settle(WorkChunk* chunk) const {
    if (!exact_) chunk->offsets_complete = false;
    if (!chunk->offsets_known || !chunk->offsets_complete || !any_) return;
    chunk->start = start_;
    chunk->end = end_;
  }

 private:
  void widen(std::uint64_t start, std::uint64_t end) {
    start_ = any_ ? std::min(start_, start) : start;
    end_ = any_ ? std::max(end_, end) : end;
    any_ = true;
  }

  bool any_ = false;
  bool exact_ = true;
  std::uint64_t start_ = 0;
  std::uint64_t end_ = 0;
};

// Walks the chunk rows and the item rows together, both in text order.
class ChunkMapper {
 public:
  ChunkMapper(std::string_view text, const std::vector<Item>& items, CoveredItems* document)
      : text_(text), items_(items), document_(document), language_(document->document_language()) {}

  // The chunk over `span`; nothing for one that holds no body item.
  std::optional<WorkChunk> chunk(const Span& span) {
    // Every heading that starts before the chunk is in force for it.
    for (; headed_ < items_.size() && items_[headed_].span.start < span.start; ++headed_) {
      document_->heading(items_[headed_].row->self_ref());
    }
    // The headings the chunk itself begins with are in its text. They take
    // the place of the headings at their level and below, so what is left
    // in force is the trail above the outermost of them.
    int outermost = std::numeric_limits<int>::max();
    for (; headed_ < items_.size() && items_[headed_].span.start < span.end; ++headed_) {
      const std::optional<int> level = document_->heading(items_[headed_].row->self_ref());
      if (!level.has_value()) break;
      outermost = std::min(outermost, *level);
    }
    WorkChunk work;
    work.headings = document_->trail_above(outermost);
    while (first_ < items_.size() && items_[first_].span.end <= span.start) ++first_;
    StreamSpan place;
    std::set<std::string_view> seen;
    std::size_t held = 0;
    std::size_t outside = 0;
    for (std::size_t at = first_; at < items_.size() && items_[at].span.start < span.end; ++at) {
      const Item& item = items_[at];
      const std::string& ref = item.row->self_ref();
      ++held;
      // Outside the body by that server's mark or by the document's own
      // layer, which the built-in chunkers go by.
      if (item.row->furniture() || !document_->in_body(ref)) ++outside;
      if (seen.insert(ref).second) {
        document_->cover(&work, ref);
        covered_.insert(ref);
        for (std::string& caption : document_->captions(ref)) {
          work.captions.push_back(std::move(caption));
        }
      }
      place.add(*document_, text_, item,
                {std::max(span.start, item.span.start), std::min(span.end, item.span.end)});
    }
    // With no item at all the chunk is that server's own marks alone.
    if (outside == held) return std::nullopt;
    place.settle(&work);
    if (work.languages.empty() && !work.language_unknown && !language_.empty()) {
      work.languages.insert(language_);
    }
    work.text = std::string(text_.substr(span.start, span.end - span.start));
    return work;
  }

  // The references some kept or furniture chunk covered.
  const std::set<std::string_view>& covered() const { return covered_; }

 private:
  std::string_view text_;
  const std::vector<Item>& items_;
  CoveredItems* document_;
  std::string language_;
  std::size_t headed_ = 0;  // items before it are on the heading trail
  std::size_t first_ = 0;   // no item before it reaches the next chunk
  std::set<std::string_view> covered_;
};

// The body items with content that no chunk covers.
void report_uncovered(const docv1::Document& document, const CoveredItems& items,
                      const std::set<std::string_view>& covered,
                      parsev1::RenderOmissions* omissions) {
  if (omissions == nullptr) return;
  const auto report = [&](const std::string& ref) {
    if (covered.contains(ref) || !items.in_body(ref)) return;
    omissions->set_items_not_serialized(omissions->items_not_serialized() + 1);
    if (static_cast<std::size_t>(omissions->not_serialized_refs_size()) <
        render::GridBudget::kMaximumListedTables) {
      omissions->add_not_serialized_refs(ref);
    }
  };
  for (int index = 0; index < document.texts_size(); ++index) {
    const std::string ref = std::format("#/texts/{}", index);
    const std::string* text = items.text(ref);
    if (text != nullptr && text->find_first_not_of(" \t\r\n\f\v") != std::string::npos) report(ref);
  }
  for (int index = 0; index < document.tables_size(); ++index) {
    report(std::format("#/tables/{}", index));
  }
}

}  // namespace

grpc::Status map_turbo_chunks(const turbo::TypedDocumentResult& answer,
                              const docv1::Document& document, const OffsetTable& offsets,
                              const ChunkOptions& options, TurboChunks* out,
                              parsev1::RenderOmissions* omissions) {
  if (answer.offsets() != turbo::OFFSET_MODE_UTF8) {
    return unreadable("its offsets are not UTF-8 bytes");
  }
  const std::string_view text = answer.raw_text();
  const turbo::TypedLayer* chunk_layer = default_layer(answer, kChunkLayer);
  if (chunk_layer == nullptr) return unreadable(std::format("no {} layer", kChunkLayer));
  std::vector<Span> spans;
  if (grpc::Status read = ordered_spans(*chunk_layer, text, &spans); !read.ok()) return read;
  // A Document without text seeds no layers and has no chunks to map.
  const turbo::TypedLayer* item_layer = default_layer(answer, kItemLayer);
  if (item_layer == nullptr && !spans.empty()) {
    return {grpc::StatusCode::FAILED_PRECONDITION,
            std::format("the turboembed server answered without a {} layer: it does not name "
                        "the items of a Document, which gRParse maps its chunks by",
                        kItemLayer)};
  }
  std::vector<Item> items;
  if (item_layer != nullptr) {
    if (grpc::Status read = read_items(*item_layer, text, &items); !read.ok()) return read;
  }

  CoveredItems covered(document, offsets, options);
  ChunkMapper mapper(text, items, &covered);
  TurboChunks mapped;
  std::size_t end_of_last = 0;
  for (std::size_t index = 0; index < spans.size(); ++index) {
    const turbo::TypedAnnotation& row = chunk_layer->annotations(static_cast<int>(index));
    if (!row.has_chunk()) return unreadable(std::format("row {} of {} is no chunk", index, kChunkLayer));
    if (row.chunk().level() != 0) continue;  // a parent of the chunks below it
    const Span& span = spans[index];
    if (span.start == span.end || span.start < end_of_last) {
      return unreadable(std::format("chunk row {} is empty or starts inside the chunk before it",
                                    index));
    }
    end_of_last = span.end;
    std::optional<WorkChunk> work = mapper.chunk(span);
    if (!work.has_value()) continue;
    mapped.work.push_back(*std::move(work));
    mapped.counted.push_back({static_cast<std::int32_t>(row.chunk().model_tokens()),
                              row.chunk().over_budget()});
  }
  report_uncovered(document, covered, mapper.covered(), omissions);
  *out = std::move(mapped);
  return grpc::Status::OK;
}

}  // namespace grparse::chunking
