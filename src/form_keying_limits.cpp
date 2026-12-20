#include "form_keying_limits.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <format>
#include <limits>
#include <stdexcept>

namespace grparse::pdf_form {
namespace {

void read_limit(const char* name, size_t maximum, size_t* limit) {
  const char* configured = std::getenv(name);
  if (configured == nullptr) return;
  char* end = nullptr;
  errno = 0;
  const unsigned long long parsed = std::strtoull(configured, &end, 10);
  // strtoull takes a leading minus and wraps it; only plain digits count.
  if (end == configured || *end != '\0' || parsed == 0 || errno == ERANGE ||
      !std::isdigit(static_cast<unsigned char>(configured[0]))) {
    throw std::invalid_argument(std::string(name) + " must be a positive integer");
  }
  if (parsed > maximum) {
    throw std::invalid_argument(std::string(name) + " must be at most " +
                                std::to_string(maximum));
  }
  *limit = static_cast<size_t>(parsed);
}

}  // namespace

PageLimits page_limits() {
  PageLimits limits;
  read_limit("GRPARSE_FORM_KEYING_MAX_PAGE_WIDGETS", kMaxPageWidgetsLimit, &limits.widgets);
  read_limit("GRPARSE_FORM_KEYING_MAX_PAGE_WORDS", kMaxPageWordsLimit, &limits.words);
  // Pairs is a product rather than an index, so no index upper bound applies.
  read_limit("GRPARSE_FORM_KEYING_MAX_PAGE_PAIRS", std::numeric_limits<size_t>::max(),
             &limits.pairs);
  read_limit("GRPARSE_FORM_KEYING_MAX_PAGE_SEGMENTS", kMaxPageSegmentsLimit, &limits.segments);
  return limits;
}

std::optional<std::string> past_page_limit(const PdfPageWidgets& page, size_t pieces,
                                           const PageLimits& limits) {
  const size_t widgets = page.fields.size();
  const size_t words = std::max(page.text_cells.size(), pieces);
  if (widgets > limits.widgets || words > limits.words ||
      (words > 0 && widgets > limits.pairs / words)) {
    return std::format("{} widgets x {} words exceed the page limit", widgets, words);
  }
  size_t painted = 0;
  for (const auto& shape : page.shapes) painted += static_cast<size_t>(shape.segments_size());
  if (painted > limits.segments) {
    return std::format("{} painted segments exceed the page limit", painted);
  }
  return std::nullopt;
}

}  // namespace grparse::pdf_form
