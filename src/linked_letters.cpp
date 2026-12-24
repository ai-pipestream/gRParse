#include "linked_letters.h"

#include <algorithm>

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

std::vector<bool> linked_letters(
    const google::protobuf::RepeatedPtrField<docv1::InlineSpan>& spans, size_t size) {
  std::vector<bool> linked(size, false);
  for (const docv1::InlineSpan& span : spans) {
    if (!span.has_hyperlink() && !span.has_target()) continue;
    const int start = std::clamp(span.range().start(), 0, static_cast<int>(size));
    const int end = std::clamp(span.range().end(), start, static_cast<int>(size));
    std::fill(linked.begin() + start, linked.begin() + end, true);
  }
  return linked;
}

}  // namespace grparse
