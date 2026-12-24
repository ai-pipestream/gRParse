// Repair 3: paragraph continuation.

#include "grparse/document_repair.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <google/protobuf/message.h>
#include <google/protobuf/repeated_ptr_field.h>
#include <google/protobuf/util/message_differencer.h>

#include "grparse/document_geometry.h"
#include "repair_items.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

using namespace repair;

namespace {

std::string_view trim_right(std::string_view text) {
  while (!text.empty() && is_ascii_space(text.back())) text.remove_suffix(1);
  return text;
}

constexpr std::string_view kTerminalPunctuation = ".!?:;\"";

// The content layer of the text, table, picture or group a body child
// names; BODY for anything unresolvable.
docv1::ContentLayer item_layer(const docv1::Document& document, const docv1::RefItem& child) {
  const std::string& ref = child.ref();
  const auto index_after = [&ref](std::string_view prefix) -> std::optional<int> {
    if (!ref.starts_with(prefix)) return std::nullopt;
    int value = 0;
    for (const char c : std::string_view(ref).substr(prefix.size())) {
      if (!is_ascii_digit(c)) return std::nullopt;
      value = value * 10 + (c - '0');
    }
    return value;
  };
  if (const auto index = index_after(kTextsPrefix); index && *index < document.texts_size()) {
    const auto& item = document.texts(*index);
    if (item.item_case() == docv1::BaseTextItem::kCode) return item.code().content_layer();
    const auto* base = base_of(item);
    return base == nullptr ? docv1::CONTENT_LAYER_BODY : base->content_layer();
  }
  if (const auto index = index_after("#/tables/"); index && *index < document.tables_size()) {
    return document.tables(*index).content_layer();
  }
  if (const auto index = index_after("#/pictures/"); index && *index < document.pictures_size()) {
    return document.pictures(*index).content_layer();
  }
  if (const auto index = index_after("#/groups/"); index && *index < document.groups_size()) {
    return document.groups(*index).content_layer();
  }
  return docv1::CONTENT_LAYER_BODY;
}

int first_page(const google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>& prov) {
  return first_page_of(prov);
}

int last_page(const google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>& prov) {
  int page = 0;
  for (const auto& entry : prov) page = std::max(page, entry.page_no());
  return page;
}

// A box's vertical extent measured downward from the page's top edge,
// whichever origin the box states (document_geometry.h).
struct VerticalSpan {
  double top = 0;
  double bottom = 0;
};

VerticalSpan vertical_span(const docv1::BoundingBox& box, double height) {
  const TopDownBox flipped = top_down_box(box, height);
  return {flipped.top, flipped.bottom};
}

// The code-point position of byte `byte` in `text`.
size_t codepoint_at(std::string_view text, size_t byte) {
  size_t count = 0;
  for (size_t index = 0; index < byte && index < text.size(); ++index) {
    if ((static_cast<unsigned char>(text[index]) & 0xC0U) != 0x80U) ++count;
  }
  return count;
}

bool ends_open(std::string_view text) {
  const std::string_view trimmed = trim_right(text);
  if (trimmed.empty()) return false;
  return !kTerminalPunctuation.contains(trimmed.back());
}

bool starts_lowercase(std::string_view text) {
  const std::string_view trimmed = trim_left(text);
  return !trimmed.empty() && is_ascii_lower(trimmed.front());
}

// Where an item's text stops: its lowest box on its last page, in
// top-down page space. Absent when the item has no page, no box, or a page
// of unknown height.
struct Placement {
  int page = 0;
  double top = 0;
  double bottom = 0;
  double left = 0;
  double right = 0;
  double height = 0;
};

std::optional<Placement> placement_on(const docv1::TextItemBase& item, int page,
                                      const std::map<int, double>& heights, bool lowest) {
  const auto height = heights.find(page);
  if (page <= 0 || height == heights.end()) return std::nullopt;
  std::optional<Placement> found;
  for (const auto& entry : item.prov()) {
    if (entry.page_no() != page || !entry.has_bbox()) continue;
    const VerticalSpan span = vertical_span(entry.bbox(), height->second);
    const bool better = !found.has_value() ||
                        (lowest ? span.bottom > found->bottom : span.top < found->top);
    if (better) {
      found = Placement{page,           span.top,        span.bottom, entry.bbox().l(),
                        entry.bbox().r(), height->second};
    }
  }
  return found;
}

// The fraction of a page a paragraph must have reached before a page break
// is a plausible reason for it to stop mid-sentence.
constexpr double kPageBreakDepth = 0.5;

// The tail's first token must be a word of two letters or more: a lone
// letter ("b", "(b)") is an enumerator, not the rest of a sentence.
constexpr size_t kMinimumContinuationWord = 2;
// A tail of fewer words than this that ends in terminal punctuation, after
// a head of at least kLongParagraphWords, is a caption-like fragment the
// layout emitted next (a sub-figure label, a table note), not the rest of
// the head's sentence.
constexpr int kFragmentWords = 6;
constexpr int kLongParagraphWords = 12;

int word_count(std::string_view text) {
  int words = 0;
  bool in_word = false;
  for (const char c : text) {
    const bool space = is_ascii_space(c);
    if (!space && !in_word) ++words;
    in_word = !space;
  }
  return words;
}

// Whether the tail's text reads as the rest of the head's sentence at all,
// before any geometry is consulted.
bool reads_as_continuation(std::string_view head_text, std::string_view tail_text) {
  const std::string_view tail = trim_left(tail_text);
  if (leading_word(tail).size() < kMinimumContinuationWord) return false;
  const std::string_view tail_trimmed = trim_right(tail);
  const bool fragment = word_count(tail) < kFragmentWords && !tail_trimmed.empty() &&
                        kTerminalPunctuation.contains(tail_trimmed.back());
  return !(fragment && word_count(head_text) >= kLongParagraphWords);
}

// A column break on one page: the tail begins in a column to the right of
// where the head stopped (no horizontal overlap) and at least one of the
// head's line heights above it, so two captions or cells sharing a row
// never read as one paragraph.
bool column_break(const Placement& head_end, const Placement& tail_start) {
  const double line_height = std::max(head_end.bottom - head_end.top, 1.0);
  if (tail_start.top > head_end.top - line_height) return false;
  return tail_start.left >= head_end.right;
}

// Whether `tail` continues `head`: an open ending, a lowercase start, a
// tail that reads as the rest of a sentence (see reads_as_continuation),
// and a layout that explains the split. Across a page break the head must have
// run into the lower half of its page; on one page the pair must sit
// across a column break. Items with no page or box never merge: the rule
// exists for page and column breaks and has nothing to say elsewhere.
bool continues(const docv1::TextItemBase& head, const docv1::TextItemBase& tail,
               const std::map<int, double>& heights) {
  if (head.children_size() > 0 || tail.children_size() > 0) return false;
  if (!ends_open(head.text()) || !starts_lowercase(tail.text())) return false;
  if (!reads_as_continuation(head.text(), tail.text())) return false;
  const auto head_end = placement_on(head, last_page(head.prov()), heights, /*lowest=*/true);
  const auto tail_start = placement_on(tail, first_page(tail.prov()), heights, /*lowest=*/false);
  if (!head_end.has_value() || !tail_start.has_value()) return false;
  if (tail_start->page == head_end->page + 1) {
    return head_end->bottom >= head_end->height * kPageBreakDepth;
  }
  if (tail_start->page == head_end->page) return column_break(*head_end, *tail_start);
  return false;
}

// The two texts as one: by the hyphen rule when the head ends on a
// hyphenated word that is not suspended, with one space otherwise.
std::string joined_text(std::string_view head, std::string_view tail) {
  const std::string_view head_trimmed = trim_right(head);
  const std::string_view tail_trimmed = trim_left(tail);
  // A suspended hyphen at the break ("short-" then "and long-term") keeps
  // its hyphen and takes the space.
  if (head_trimmed.ends_with('-') && !suspended_hyphen(tail_trimmed)) {
    const std::string_view head_word = trailing_word(head_trimmed.substr(0, head_trimmed.size() - 1));
    const std::string_view tail_word = leading_word(tail_trimmed);
    if (!head_word.empty() && !tail_word.empty()) {
      std::string joined(head_trimmed.substr(0, head_trimmed.size() - 1 - head_word.size()));
      joined += join_hyphenated_fragments(head_word, tail_word);
      joined += tail_trimmed.substr(tail_word.size());
      return joined;
    }
  }
  std::string joined(head_trimmed);
  joined.push_back(' ');
  joined += tail_trimmed;
  return joined;
}

// A meta sub-field's untyped bag joins the head's like the item's own:
// the head's value stands where both name a key.
template <typename Fields>
void carry_custom_fields(const Fields& tail, Fields* head) {
  for (const auto& [key, value] : tail) {
    if (!head->contains(key)) (*head)[key] = value;
  }
}

template <typename Values>
void carry_distinct_values(const Values& tail, Values* head) {
  for (const auto& value : tail) {
    if (std::ranges::find(*head, value) == head->end()) *head->Add() = value;
  }
}

// Whether every typed field of the tail's meta has an exact place on the
// joined item. Mentions, keywords, topics and alternatives that name their
// span do: they are lists, and a span moves with the text. A summary, a
// language label and an alternative reading of the whole item each describe
// one item's text and nothing wider, so the joined paragraph can carry the
// tail's only when the head states the very same; otherwise absorbing the
// tail would drop the field or stretch it over text it was never about, and
// the pair is left as the two items the collector sent.
bool meta_carries_over(const docv1::TextItemBase& head, const docv1::TextItemBase& tail) {
  if (!tail.has_meta()) return true;
  const docv1::BaseMeta& from = tail.meta();
  const docv1::BaseMeta& onto = head.meta();
  const auto same = [](const google::protobuf::Message& a, const google::protobuf::Message& b) {
    return google::protobuf::util::MessageDifferencer::Equals(a, b);
  };
  if (from.has_summary() && !(onto.has_summary() && same(from.summary(), onto.summary()))) {
    return false;
  }
  if (from.has_language() && !(onto.has_language() && same(from.language(), onto.language()))) {
    return false;
  }
  if (from.has_alternatives()) {
    const auto& readings = from.alternatives();
    if (onto.has_alternatives() && readings.created_by() != onto.alternatives().created_by()) {
      return false;
    }
    if (std::ranges::any_of(readings.hypotheses(), [](const docv1::Hypothesis& reading) {
          return !reading.has_range();
        })) {
      return false;
    }
  }
  return true;
}

// Moves the tail's typed meta onto the head (meta_carries_over held): the
// mentions' charspans and the alternatives' ranges count code points of the
// item's text, so they take the shift the tail's spans take.
void carry_meta(docv1::BaseMeta* from, int64_t shift, docv1::BaseMeta* onto) {
  const auto shifted = [shift](docv1::IntSpan* span) {
    span->set_start(static_cast<int32_t>(span->start() + shift));
    span->set_end(static_cast<int32_t>(span->end() + shift));
  };
  if (from->has_entities()) {
    auto* entities = onto->mutable_entities();
    for (auto& mention : *from->mutable_entities()->mutable_mentions()) {
      if (mention.has_charspan()) shifted(mention.mutable_charspan());
      *entities->add_mentions() = std::move(mention);
    }
    carry_custom_fields(from->entities().custom_fields(), entities->mutable_custom_fields());
  }
  if (from->has_keywords()) {
    auto* keywords = onto->mutable_keywords();
    carry_distinct_values(from->keywords().values(), keywords->mutable_values());
    carry_custom_fields(from->keywords().custom_fields(), keywords->mutable_custom_fields());
  }
  if (from->has_topics()) {
    auto* topics = onto->mutable_topics();
    carry_distinct_values(from->topics().values(), topics->mutable_values());
    carry_custom_fields(from->topics().custom_fields(), topics->mutable_custom_fields());
  }
  if (from->has_alternatives()) {
    auto* alternatives = onto->mutable_alternatives();
    if (from->alternatives().has_created_by()) {
      alternatives->set_created_by(from->alternatives().created_by());
    }
    for (auto& reading : *from->mutable_alternatives()->mutable_hypotheses()) {
      shifted(reading.mutable_range());
      *alternatives->add_hypotheses() = std::move(reading);
    }
  }
  carry_custom_fields(from->custom_fields(), onto->mutable_custom_fields());
}

void absorb(docv1::TextItemBase* head, docv1::TextItemBase* tail) {
  keep_links_on_their_words(head, tail);
  const std::string head_text = head->text();
  const std::string joined = joined_text(head_text, tail->text());
  // Spans measure code points from the item's own start; the tail's move
  // by however much text now precedes what was its first character, less
  // the leading whitespace the join trimmed from it.
  const int64_t shift = static_cast<int64_t>(codepoint_at(joined, joined.size())) -
                        static_cast<int64_t>(codepoint_at(tail->text(), tail->text().size()));
  head->set_text(joined);
  if (!head->orig().empty() || !tail->orig().empty()) {
    head->set_orig(joined_text(head->orig().empty() ? head_text : head->orig(),
                               tail->orig().empty() ? tail->text() : tail->orig()));
  }
  // A hyphen that the join dropped is no letter of the head any more.
  const auto tail_start = static_cast<int32_t>(
      shift + static_cast<int64_t>(tail->text().size() - trim_left(tail->text()).size()));
  for (auto& entry : *head->mutable_prov()) {
    if (entry.charspan().end() > tail_start) entry.mutable_charspan()->set_end(tail_start);
  }
  for (int at = head->spans_size() - 1; at >= 0; --at) {
    auto* range = head->mutable_spans(at)->mutable_range();
    if (range->end() <= tail_start) continue;
    range->set_end(tail_start);
    if (range->start() >= tail_start) head->mutable_spans()->DeleteSubrange(at, 1);
  }
  // Charspans count code points of the text like spans do, so the tail's
  // provenance moves by the same shift.
  for (auto& entry : *tail->mutable_prov()) {
    if (entry.has_charspan()) {
      auto* charspan = entry.mutable_charspan();
      charspan->set_start(static_cast<int32_t>(charspan->start() + shift));
      charspan->set_end(static_cast<int32_t>(charspan->end() + shift));
    }
    *head->add_prov() = std::move(entry);
  }
  for (auto& span : *tail->mutable_spans()) {
    auto* range = span.mutable_range();
    range->set_start(static_cast<int32_t>(range->start() + shift));
    range->set_end(static_cast<int32_t>(range->end() + shift));
    *head->add_spans() = std::move(span);
  }
  for (auto& comment : *tail->mutable_comments()) *head->add_comments() = std::move(comment);
  for (const auto& source : tail->source()) {
    const bool known = std::ranges::any_of(head->source(), [&source](const auto& have) {
      return have.SerializeAsString() == source.SerializeAsString();
    });
    if (!known) *head->add_source() = source;
  }
  if (tail->has_meta()) carry_meta(tail->mutable_meta(), shift, head->mutable_meta());
}

}  // namespace

int merge_continuations(docv1::Document* document, const RepairOptions& options) {
  auto* body = document->mutable_body();
  const std::map<int, double> heights = page_heights(*document);
  std::map<std::string, std::string> absorbed_by;
  docv1::TextItemBase* anchor = nullptr;
  std::string anchor_ref;
  int merges = 0;
  for (int index = 0; index < body->children_size(); ++index) {
    auto* base = prose_base(document, body->children(index));
    // With the furniture tree migrated, a running header or footer sits in
    // the body between the two halves of a page-split paragraph; the merge
    // looks past it exactly as it did while it sat in the furniture tree.
    if (options.migrate_furniture_tree && item_layer(*document, body->children(index)) ==
                                              docv1::CONTENT_LAYER_FURNITURE) {
      continue;
    }
    if (base == nullptr) {
      anchor = nullptr;
      continue;
    }
    if (anchor != nullptr && merges < options.maximum_continuation_merges &&
        continues(*anchor, *base, heights) && meta_carries_over(*anchor, *base)) {
      absorb(anchor, base);
      absorbed_by[base->self_ref().empty() ? body->children(index).ref() : base->self_ref()] =
          anchor_ref;
      ++merges;
      continue;
    }
    anchor = base;
    anchor_ref = base->self_ref().empty() ? body->children(index).ref() : base->self_ref();
  }
  if (merges > 0) retire_text_items(document, absorbed_by);
  return merges;
}

}  // namespace grparse
