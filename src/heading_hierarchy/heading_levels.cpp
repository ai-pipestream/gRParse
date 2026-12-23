// The levels a document's headings take from each other: their numbering,
// their heights and their font styles.

#include "grparse/heading_hierarchy.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../heading_numbering_lexicon.h"
#include "heading_common.h"
#include "heading_numbering.h"

namespace grparse {

using namespace headings;

namespace {

// The share of the founding height below which a heading is one level
// deeper (the same ratio decides that a first-page heading block is a title
// and that an unnumbered heading is smaller than the smallest numbered
// cluster) is HeadingOptions::deeper_below(), 0.85 by default.
// Lines of one title block are within this share of each other's height.
constexpr double kTitleLineHeightShare = 0.7;

// The heights headings compare by: declared font sizes when every heading
// has one, else the measured line heights.
std::vector<HeaderHeight> normalized(std::vector<HeaderHeight> headers) {
  const bool by_font = !headers.empty() &&
                       std::ranges::all_of(headers, [](const HeaderHeight& header) {
                         return header.font_size > 0;
                       });
  if (by_font) {
    for (auto& header : headers) header.height = header.font_size;
  }
  return headers;
}

// Font-style rank, highest first: bold, then upright, then all-caps.
int style_rank(const HeaderHeight& header) {
  const bool has_letters = std::ranges::any_of(header.text, is_letter);
  const bool all_caps =
      has_letters && std::ranges::none_of(header.text, [](char c) { return is_lower(c); });
  return (header.bold ? 4 : 0) + (header.italic ? 0 : 2) + (all_caps ? 1 : 0);
}

// The size clustering used when nothing is numbered. Tallest first, a
// heading founds a new size bucket when visibly smaller than the current
// bucket's founding height; each bucket takes the depths below the previous
// one. With use_font_style, a bucket spans one depth per distinct style
// rank among its styled headings (highest rank shallowest), so headings of
// one size and one style share a depth whatever their exact heights. A
// heading without font information takes the bucket's first depth.
void cluster_by_height(const std::vector<const HeaderHeight*>& headers, double deeper_below,
                       bool use_font_style, std::map<std::string, int>* depths) {
  std::vector<const HeaderHeight*> sorted;
  for (const HeaderHeight* header : headers) {
    if (header->height <= 0) {
      (*depths)[header->self_ref] = 1;
    } else {
      sorted.push_back(header);
    }
  }
  std::ranges::stable_sort(sorted, [](const HeaderHeight* a, const HeaderHeight* b) {
    return a->height > b->height;
  });
  const auto ranked = [use_font_style](const HeaderHeight* header) {
    return use_font_style && header->has_font_style ? style_rank(*header) : -1;
  };
  int base = 1;
  size_t at = 0;
  while (at < sorted.size()) {
    const double founding = sorted[at]->height;
    size_t end = at;
    while (end < sorted.size() && !(sorted[end]->height < deeper_below * founding)) ++end;
    std::set<int, std::greater<>> ranks;
    for (size_t i = at; i < end; ++i) {
      if (const int rank = ranked(sorted[i]); rank >= 0) ranks.insert(rank);
    }
    for (size_t i = at; i < end; ++i) {
      const int rank = ranked(sorted[i]);
      const int offset =
          rank < 0 ? 0 : static_cast<int>(std::distance(ranks.begin(), ranks.find(rank)));
      (*depths)[sorted[i]->self_ref] = base + offset;
    }
    base += std::max<int>(1, static_cast<int>(ranks.size()));
    at = end;
  }
}

// The depth an unnumbered heading takes from the numbered clusters'
// median heights: the nearest one, one deeper than the deepest when it is
// visibly smaller than every cluster, depth 1 when visibly taller than all.
int depth_by_nearest_cluster(double height, const std::map<int, double>& medians,
                             double deeper_below) {
  if (height <= 0) return 1;
  const double largest = medians.begin()->second;
  const double smallest = medians.rbegin()->second;
  if (height > largest / deeper_below) return 1;
  if (height < smallest * deeper_below) return medians.rbegin()->first + 1;
  int best_depth = medians.begin()->first;
  double best_distance = std::numeric_limits<double>::infinity();
  for (const auto& [depth, median] : medians) {
    const double distance = std::abs(median - height);
    if (distance < best_distance) {
      best_distance = distance;
      best_depth = depth;
    }
  }
  return best_depth;
}

}  // namespace

std::vector<std::string> title_lines(const std::vector<HeaderHeight>& input,
                                     const HeadingOptions& options) {
  // A title is elected by size alone; without the style signal there is
  // no basis for one.
  if (!options.use_style) return {};
  const std::vector<HeaderHeight> headers = normalized(input);
  int first_page = 0;
  for (const auto& header : headers) {
    if (header.page > 0 && (first_page == 0 || header.page < first_page)) first_page = header.page;
  }
  if (first_page == 0) return {};
  std::vector<const HeaderHeight*> opening;
  for (const auto& header : headers) {
    if (header.page == first_page) opening.push_back(&header);
  }
  std::ranges::stable_sort(opening, [](const HeaderHeight* a, const HeaderHeight* b) {
    return a->top < b->top;
  });
  std::optional<HeadingNumberingLexicon> lexicon;
  if (uses_custom_lexicon(options)) {
    lexicon.emplace(options.numbering_keywords, options.numbering_number_words);
  }
  std::vector<const HeaderHeight*> block;
  for (const HeaderHeight* header : opening) {
    const bool numbered =
        lexicon.has_value()
            ? custom_heading_depth(header->text, options, *lexicon).has_value()
            : (options.numbering_schemes.empty()
                   ? heading_numbering_depth(header->text).has_value()
                   : heading_scheme_depth(header->text, options.numbering_schemes).has_value());
    if ((options.use_numbering && numbered) ||
        header->height <= 0) {
      break;
    }
    if (!block.empty()) {
      const HeaderHeight* previous = block.back();
      const double gap = header->top - previous->bottom;
      const double smaller = std::min(previous->height, header->height);
      const double larger = std::max(previous->height, header->height);
      if (gap > larger || smaller < kTitleLineHeightShare * larger) break;
    }
    block.push_back(header);
  }
  if (block.empty() || block.size() == headers.size()) return {};
  double tallest = 0;
  std::set<std::string> members;
  for (const HeaderHeight* header : block) {
    tallest = std::max(tallest, header->height);
    members.insert(header->self_ref);
  }
  bool others = false;
  for (const auto& header : headers) {
    if (members.contains(header.self_ref) || header.height <= 0) continue;
    others = true;
    if (header.height >= options.deeper_below() * tallest) return {};
  }
  if (!others) return {};
  std::vector<std::string> lines;
  for (const HeaderHeight* header : block) lines.push_back(header->self_ref);
  return lines;
}

std::map<std::string, int32_t> infer_heading_levels(std::vector<HeaderHeight> input,
                                                    const HeadingOptions& options) {
  std::map<std::string, int32_t> levels;
  if (input.empty()) return levels;
  const std::vector<HeaderHeight> headers = normalized(std::move(input));
  const std::vector<std::string> title = title_lines(headers, options);
  const std::set<std::string> title_set(title.begin(), title.end());
  const double deeper_below = options.deeper_below();

  std::optional<HeadingNumberingLexicon> lexicon;
  if (uses_custom_lexicon(options)) {
    lexicon.emplace(options.numbering_keywords, options.numbering_number_words);
  }
  std::map<std::string, int> depths;
  std::map<int, std::vector<double>> cluster_heights;
  std::vector<const HeaderHeight*> unnumbered;
  for (const auto& header : headers) {
    if (title_set.contains(header.self_ref)) continue;
    std::optional<int> depth;
    if (options.use_numbering && lexicon.has_value()) {
      depth = custom_heading_depth(header.text, options, *lexicon);
      if (!depth.has_value() && options.numbering_schemes.empty() &&
          options.numbering_scheme_names.empty() && is_section_word_heading(header.text)) {
        depth = 1;
      }
    } else if (options.use_numbering && !options.numbering_schemes.empty()) {
      depth = heading_scheme_depth(header.text, options.numbering_schemes);
    } else if (options.use_numbering) {
      depth = heading_numbering_depth(header.text);
      if (!depth.has_value() && is_section_word_heading(header.text)) depth = 1;
    }
    if (!depth.has_value()) {
      unnumbered.push_back(&header);
      continue;
    }
    depths[header.self_ref] = *depth;
    if (header.height > 0) cluster_heights[*depth].push_back(header.height);
  }
  if (!options.use_style) {
    // Nothing decides an unnumbered heading's depth but its size; with the
    // style signal off it stays at the top.
    for (const HeaderHeight* header : unnumbered) depths[header->self_ref] = 1;
  } else if (cluster_heights.empty()) {
    cluster_by_height(unnumbered, deeper_below, options.use_font_style, &depths);
  } else {
    std::map<int, double> medians;
    for (const auto& [depth, heights] : cluster_heights) medians[depth] = median_of(heights);
    for (const HeaderHeight* header : unnumbered) {
      depths[header->self_ref] = depth_by_nearest_cluster(header->height, medians, deeper_below);
    }
  }
  const int ceiling = level_ceiling(options);
  for (const auto& header : headers) {
    if (title_set.contains(header.self_ref)) {
      levels[header.self_ref] = 1;
      continue;
    }
    const int depth = depths[header.self_ref];
    levels[header.self_ref] = std::min(ceiling, std::max(depth, 1));
  }
  return levels;
}

}  // namespace grparse
