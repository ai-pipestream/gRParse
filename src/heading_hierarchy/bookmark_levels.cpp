// The levels a PDF's own bookmarks give the headings they name.

#include "grparse/heading_hierarchy.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>

#include "heading_common.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

using namespace headings;

namespace {

std::string normalized_title(std::string_view text) {
  std::string out;
  bool space = false;
  for (const char c : text) {
    const auto u = static_cast<unsigned char>(c);
    if (std::isalnum(u) || u >= 0x80) {
      if (space && !out.empty()) out.push_back(' ');
      space = false;
      out.push_back(static_cast<char>(std::tolower(u)));
    } else {
      space = true;
    }
  }
  return out;
}

}  // namespace

double heading_title_similarity(std::string_view a, std::string_view b) {
  const std::string x = normalized_title(a);
  const std::string y = normalized_title(b);
  if (x.empty() && y.empty()) return 1.0;
  if (x.empty() || y.empty()) return 0.0;
  std::vector<size_t> row(y.size() + 1);
  for (size_t j = 0; j <= y.size(); ++j) row[j] = j;
  for (size_t i = 1; i <= x.size(); ++i) {
    size_t diagonal = row[0];
    row[0] = i;
    for (size_t j = 1; j <= y.size(); ++j) {
      const size_t above = row[j];
      row[j] = std::min({row[j] + 1, row[j - 1] + 1, diagonal + (x[i - 1] == y[j - 1] ? 0 : 1)});
      diagonal = above;
    }
  }
  const double longer = static_cast<double>(std::max(x.size(), y.size()));
  return 1.0 - static_cast<double>(row[y.size()]) / longer;
}

namespace {

// Edit-distance cells bookmark matching may spend on one document. Exact
// (normalized) matches cost nothing; fuzzy matching stops once the budget
// is spent, so an outline of thousands of entries against thousands of
// headings stays bounded. A heading left unmatched falls to the other
// passes, as any unmatched heading does.
constexpr size_t kBookmarkEditCellBudget = 128'000'000;

// Levenshtein distance between `x` and `y` when it is at most `limit`,
// otherwise limit + 1. Only the diagonal band of width 2 * limit + 1 is
// computed, and the scan stops once every cell of a row exceeds the limit.
// `cells` accumulates the cells computed.
size_t bounded_edit_distance(std::string_view x, std::string_view y, size_t limit,
                             size_t* cells) {
  if (x.size() > y.size()) std::swap(x, y);
  const size_t n = x.size();
  const size_t m = y.size();
  const size_t over = limit + 1;
  if (m - n > limit) return over;
  std::vector<size_t> previous(m + 1, over);
  std::vector<size_t> current(m + 1, over);
  for (size_t j = 0; j <= std::min(m, limit); ++j) previous[j] = j;
  for (size_t i = 1; i <= n; ++i) {
    const size_t low = i > limit ? i - limit : 1;
    const size_t high = std::min(m, i + limit);
    current[low - 1] = low == 1 && i <= limit ? i : over;
    size_t row_minimum = current[low - 1];
    for (size_t j = low; j <= high; ++j) {
      const size_t substitution = previous[j - 1] + (x[i - 1] == y[j - 1] ? 0 : 1);
      const size_t value = std::min({previous[j] + 1, current[j - 1] + 1, substitution});
      current[j] = std::min(value, over);
      row_minimum = std::min(row_minimum, current[j]);
    }
    if (high < m) current[high + 1] = over;
    *cells += high - low + 1;
    if (row_minimum > limit) return over;
    std::swap(previous, current);
  }
  return std::min(previous[m], over);
}

bool page_compatible(const docv1::OutlineEntry& entry, const HeaderHeight& header) {
  return !(entry.has_page_no() && entry.page_no() > 0 && header.page > 0 &&
           entry.page_no() != header.page);
}

}  // namespace

std::map<std::string, int32_t> bookmark_levels(
    const std::vector<HeaderHeight>& headers,
    const google::protobuf::RepeatedPtrField<docv1::OutlineEntry>& outline,
    const HeadingOptions& options) {
  std::map<std::string, int32_t> levels;
  if (!options.use_bookmarks || outline.empty()) return levels;
  const int ceiling = level_ceiling(options);
  // Normalized once; exact titles indexed so an equal title is found
  // without an edit distance.
  std::vector<std::string> titles;
  titles.reserve(static_cast<size_t>(outline.size()));
  std::map<std::string, std::vector<int>> by_title;
  for (int index = 0; index < outline.size(); ++index) {
    titles.push_back(normalized_title(outline.Get(index).title()));
    if (outline.Get(index).level() > 0) by_title[titles.back()].push_back(index);
  }
  size_t cells = 0;
  for (const HeaderHeight& header : headers) {
    const std::string text = normalized_title(header.text);
    double best = -1.0;
    int32_t best_level = 0;
    // The first page-compatible entry with an equal normalized title is the
    // best match outright: similarity 1, and no earlier entry can beat it.
    if (const auto exact = by_title.find(text); exact != by_title.end()) {
      for (const int index : exact->second) {
        if (page_compatible(outline.Get(index), header)) {
          best = 1.0;
          best_level = outline.Get(index).level();
          break;
        }
      }
    }
    if (best < 1.0 && cells <= kBookmarkEditCellBudget) {
      for (int index = 0; index < outline.size(); ++index) {
        const docv1::OutlineEntry& entry = outline.Get(index);
        if (entry.level() <= 0 || !page_compatible(entry, header)) continue;
        const std::string& title = titles[static_cast<size_t>(index)];
        double similarity = 0.0;
        if (text.empty() || title.empty()) {
          similarity = text.empty() && title.empty() ? 1.0 : 0.0;
        } else {
          const double longer = static_cast<double>(std::max(text.size(), title.size()));
          // Only a distance that could reach the threshold and beat the best
          // so far matters; anything larger is cut off early.
          const double floor_similarity = std::max(options.bookmark_match_threshold, best);
          if (floor_similarity > 1.0) continue;
          const auto limit =
              static_cast<size_t>(std::floor((1.0 - floor_similarity) * longer + 1e-9));
          const size_t distance = bounded_edit_distance(text, title, limit, &cells);
          if (distance > limit) continue;
          similarity = 1.0 - static_cast<double>(distance) / longer;
        }
        if (similarity > best) {
          best = similarity;
          best_level = entry.level();
        }
        if (cells > kBookmarkEditCellBudget) break;
      }
    }
    if (best >= options.bookmark_match_threshold && best_level > 0) {
      levels[header.self_ref] = std::min(ceiling, best_level);
    }
  }
  return levels;
}

}  // namespace grparse
