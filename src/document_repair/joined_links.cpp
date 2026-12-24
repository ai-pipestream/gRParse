// The links of two texts that are about to become one.

#include "grparse/document_repair.h"

#include <algorithm>
#include <cstdint>
#include <string_view>

#include "chunking/token_counter.h"
#include "repair_items.h"

namespace grparse {

namespace {

namespace docv1 = ai::pipestream::document::v1;

int32_t code_points(std::string_view text) {
  return static_cast<int32_t>(chunking::codepoint_length(text));
}

void move_onto_words(docv1::TextItemBase* item) {
  if (!item->has_hyperlink()) return;
  const std::string_view text = item->text();
  const std::string_view words = repair::trim(text);
  const bool on_words = std::ranges::any_of(item->spans(), [item](const docv1::InlineSpan& span) {
    return span.hyperlink() == item->hyperlink();
  });
  if (!on_words && !words.empty()) {
    const auto before = text.substr(0, static_cast<size_t>(words.data() - text.data()));
    docv1::InlineSpan* span = item->add_spans();
    span->mutable_range()->set_start(code_points(before));
    span->mutable_range()->set_end(code_points(before) + code_points(words));
    span->set_hyperlink(item->hyperlink());
  }
  item->clear_hyperlink();
}

}  // namespace

void keep_links_on_their_words(docv1::TextItemBase* head, docv1::TextItemBase* tail) {
  if (head->hyperlink() == tail->hyperlink()) return;
  move_onto_words(head);
  move_onto_words(tail);
}

}  // namespace grparse
