#include "form_keying_limits.h"

#include <algorithm>
#include <format>

namespace grparse::pdf_form {

std::optional<std::string> past_page_limit(const PdfPageWidgets& page, size_t pieces) {
  const size_t widgets = page.fields.size();
  const size_t words = std::max(page.text_cells.size(), pieces);
  if (widgets > kMaxPageWidgets || words > kMaxPageWords ||
      widgets * words > kMaxPageWidgetWords) {
    return std::format("{} widgets x {} words exceed the page limit", widgets, words);
  }
  size_t painted = 0;
  for (const auto& shape : page.shapes) painted += static_cast<size_t>(shape.segments_size());
  if (painted > kMaxPageSegments) {
    return std::format("{} painted segments exceed the page limit", painted);
  }
  return std::nullopt;
}

}  // namespace grparse::pdf_form
