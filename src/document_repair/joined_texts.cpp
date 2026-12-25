// Two texts that become one, with what is said of their letters.

#include "grparse/document_repair.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "chunking/token_counter.h"
#include "linked_letters.h"
#include "repair_items.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

namespace {

using TextJoin = std::function<std::string(std::string_view, std::string_view)>;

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

// A head and a tail as one text, and where the tail's letters are in it, in
// code points: how far they moved, which is by however much text now precedes
// what was the first of them, less the leading white space the join left out,
// and the place of the first one kept.
struct Joined {
  std::string text;
  int32_t shift = 0;
  int32_t tail_start = 0;
};

Joined joined(std::string_view head, std::string_view tail, const TextJoin& join) {
  Joined both{.text = join(head, tail)};
  both.shift = static_cast<int32_t>(chunking::codepoint_length(both.text)) -
               static_cast<int32_t>(chunking::codepoint_length(tail));
  const size_t blank = tail.size() - repair::trim_left(tail).size();
  both.tail_start = both.shift + static_cast<int32_t>(blank);
  return both;
}

// A place that the numbers of a range do not reach is at the last of them.
int32_t moved(int64_t place, int64_t by) {
  using Reach = std::numeric_limits<int32_t>;
  return static_cast<int32_t>(std::clamp<int64_t>(place + by, Reach::min(), Reach::max()));
}

void shift(int64_t by, docv1::IntSpan* range) {
  range->set_start(moved(range->start(), by));
  range->set_end(moved(range->end(), by));
}

}  // namespace

int64_t join_texts(docv1::TextItemBase* head, docv1::TextItemBase* tail, const TextJoin& join) {
  if (head->hyperlink() != tail->hyperlink()) {
    move_onto_words(head);
    move_onto_words(tail);
  }
  // Spans count in the text, charspans in what was read.
  const Joined text = joined(head->text(), tail->text(), join);
  Joined as_read = text;
  if (!head->orig().empty() || !tail->orig().empty()) {
    as_read = joined(head->orig().empty() ? head->text() : head->orig(),
                     tail->orig().empty() ? tail->text() : tail->orig(), join);
    head->set_orig(as_read.text);
  }
  head->set_text(text.text);
  // What the join left out at the end of the head is none of its letters any
  // more.
  for (docv1::ProvenanceItem& place : *head->mutable_prov()) {
    if (place.charspan().end() > as_read.tail_start) {
      place.mutable_charspan()->set_end(as_read.tail_start);
    }
  }
  for (int at = head->spans_size() - 1; at >= 0; --at) {
    docv1::IntSpan* range = head->mutable_spans(at)->mutable_range();
    if (range->end() <= text.tail_start) continue;
    range->set_end(text.tail_start);
    if (range->start() >= text.tail_start) head->mutable_spans()->DeleteSubrange(at, 1);
  }
  for (docv1::ProvenanceItem& place : *tail->mutable_prov()) {
    if (place.has_charspan()) shift(as_read.shift, place.mutable_charspan());
    *head->add_prov() = std::move(place);
  }
  for (docv1::InlineSpan& span : *tail->mutable_spans()) {
    shift(text.shift, span.mutable_range());
    *head->add_spans() = std::move(span);
  }
  return text.shift;
}

}  // namespace grparse
