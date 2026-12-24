// The links of two texts that are about to become one.

#include "grparse/document_repair.h"

#include <cstddef>
#include <cstdint>
#include <vector>

#include "chunking/token_counter.h"
#include "linked_letters.h"

namespace grparse {

namespace {

namespace docv1 = ai::pipestream::document::v1;

// Puts the address of a text on those of its words that have no link yet.
void move_onto_words(docv1::TextItemBase* item) {
  if (!item->has_hyperlink()) return;
  const std::vector<char32_t> letters = chunking::decode_utf8(item->text());
  const std::vector<bool> linked = linked_letters(item->spans(), letters.size());
  docv1::InlineSpan* open = nullptr;
  for (size_t at = 0; at < letters.size(); ++at) {
    if (linked[at]) {
      open = nullptr;
    } else if (!chunking::is_wordish_whitespace(letters[at])) {
      if (open == nullptr) {
        open = item->add_spans();
        open->mutable_range()->set_start(static_cast<int32_t>(at));
        open->set_hyperlink(item->hyperlink());
      }
      open->mutable_range()->set_end(static_cast<int32_t>(at) + 1);
    }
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
