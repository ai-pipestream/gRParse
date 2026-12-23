// Repair 1: running headers and footers.

#include "grparse/document_repair.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>

#include "grparse/arena_ref.h"
#include "grparse/document_geometry.h"
#include "repair_items.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

using namespace repair;

namespace {

constexpr std::string_view kFurnitureRef = "#/furniture";

constexpr std::string_view kPageNumberPattern = "<page number>";

enum class Band { kNone, kTop, kBottom };

// The band a vertical extent lies wholly inside on a page of `height`: the
// whole extent, not its first line or its center, because a paragraph that
// starts in the band and runs down the page is body text.
Band band_of_extent(double top, double bottom, double height, double fraction) {
  if (height <= 0 || top < 0 || bottom > height || bottom < top) return Band::kNone;
  if (bottom <= height * fraction) return Band::kTop;
  if (top >= height * (1.0 - fraction)) return Band::kBottom;
  return Band::kNone;
}

// One body prose item placed on its page, for the block test below.
struct PlacedProse {
  int body_index = 0;
  int arena_index = 0;
  TopDownBox box;
};

// The vertical extent of the text block each item belongs to: the item
// plus every body prose item on the page reachable through neighbours that
// overlap it horizontally and sit within one line height (the shorter of
// the two boxes) above or below. A running header stands apart from the
// body by more than a line; the first line of a repeated paragraph does
// not, and neither does a line inside one. The relation is symmetric, so
// each block is walked once and its extent shared by all its members.
std::vector<std::pair<double, double>> block_extents(const std::vector<PlacedProse>& page_items) {
  std::vector<std::pair<double, double>> extents(page_items.size());
  std::vector<bool> visited(page_items.size(), false);
  for (size_t seed = 0; seed < page_items.size(); ++seed) {
    if (visited[seed]) continue;
    std::vector<size_t> members{seed};
    std::vector<size_t> pending{seed};
    visited[seed] = true;
    double top = page_items[seed].box.top;
    double bottom = page_items[seed].box.bottom;
    while (!pending.empty()) {
      const TopDownBox current = page_items[pending.back()].box;
      pending.pop_back();
      for (size_t index = 0; index < page_items.size(); ++index) {
        if (visited[index]) continue;
        const TopDownBox& other = page_items[index].box;
        const double overlap =
            std::min(current.right, other.right) - std::max(current.left, other.left);
        if (overlap <= 0) continue;
        const double gap = std::max({0.0, other.top - current.bottom, current.top - other.bottom});
        if (gap > std::min(current.height(), other.height())) continue;
        visited[index] = true;
        pending.push_back(index);
        members.push_back(index);
        top = std::min(top, other.top);
        bottom = std::max(bottom, other.bottom);
      }
    }
    for (const size_t member : members) extents[member] = {top, bottom};
  }
  return extents;
}

int page_count(const docv1::Document& document) {
  if (!document.pages().empty()) return static_cast<int>(document.pages().size());
  std::set<int> pages;
  for (const auto& item : document.texts()) {
    if (const auto* base = base_of(item); base != nullptr) {
      for (const auto& entry : base->prov()) {
        if (entry.page_no() > 0) pages.insert(entry.page_no());
      }
    }
  }
  return static_cast<int>(pages.size());
}

// Strict roman numeral grammar (thousands, hundreds, tens, units), all
// lowercase because the text was normalized first.
bool is_roman_numeral(std::string_view token) {
  if (token.empty()) return false;
  size_t i = 0;
  const auto take = [&](std::string_view literal) {
    if (token.substr(i).starts_with(literal)) {
      i += literal.size();
      return true;
    }
    return false;
  };
  // One decimal place: the subtractive pairs, else the five with up to
  // three ones.
  const auto place = [&](std::string_view nine, std::string_view four, std::string_view five,
                         std::string_view one) {
    if (take(nine) || take(four)) return;
    take(five);
    for (int count = 0; count < 3 && take(one); ++count) {
    }
  };
  for (int count = 0; count < 4 && take("m"); ++count) {
  }
  place("cm", "cd", "d", "c");
  place("xc", "xl", "l", "x");
  place("ix", "iv", "v", "i");
  return i == token.size();
}

constexpr std::string_view kTokenDecoration = "-|[](){}*_~.,:";
constexpr std::string_view kSentencePunctuation = ".,;:!?";

// The dressings a page number comes in, with '#' standing for the number
// (digits or a roman numeral); the first '#' is the page.
constexpr std::array<std::string_view, 11> kPageNumberShapes = {
    "#",      "# of #",  "page #",   "page # of #", "page # / #", "p #",
    "pg #",   "seite #", "pagina #", "# / #",       "# of # pages",
};

// How far past the last page a page number may run (front matter numbered
// apart, a section excerpt) before it stops being plausible.
constexpr int kPageNumberSlack = 20;
// Numbers that read as years never number a page unless the document
// really has that many.
constexpr int kFirstYear = 1800;
constexpr int kLastYear = 2100;

int roman_value(std::string_view token) {
  constexpr std::array<std::pair<char, int>, 7> values = {{
      {'i', 1}, {'v', 5}, {'x', 10}, {'l', 50}, {'c', 100}, {'d', 500}, {'m', 1000},
  }};
  const auto value_of = [&values](char c) {
    for (const auto& [letter, value] : values) {
      if (letter == c) return value;
    }
    return 0;
  };
  int total = 0;
  for (size_t i = 0; i < token.size(); ++i) {
    const int value = value_of(token[i]);
    const int next = i + 1 < token.size() ? value_of(token[i + 1]) : 0;
    total += value < next ? -value : value;
  }
  return total;
}

// The numeric value a token carries as digits or a roman numeral.
std::optional<int> number_of(std::string_view token) {
  if (token.empty()) return std::nullopt;
  if (std::ranges::all_of(token, is_ascii_digit)) {
    if (token.size() > 6) return std::nullopt;
    return std::stoi(std::string(token));
  }
  if (is_roman_numeral(token)) return roman_value(token);
  return std::nullopt;
}

// Case folded with whitespace collapsed, digits kept.
std::string fold_text(std::string_view text) {
  std::string out;
  bool pending_space = false;
  for (const char c : text) {
    if (is_ascii_space(c)) {
      pending_space = !out.empty();
      continue;
    }
    if (pending_space) out.push_back(' ');
    pending_space = false;
    out.push_back(ascii_lower(c));
  }
  return out;
}

// True when a digit run in `folded` is followed by sentence punctuation,
// which is how a wrapped reference line ("2023.") or a sentence fragment
// ("3, 4") reads, and never how a page number does. The one exception is
// an item that is nothing but a number and a single period.
bool number_punctuated(std::string_view folded) {
  for (size_t i = 0; i + 1 < folded.size(); ++i) {
    if (!is_ascii_digit(folded[i]) || is_ascii_digit(folded[i + 1])) continue;
    if (!kSentencePunctuation.contains(folded[i + 1])) continue;
    const bool bare = folded[i + 1] == '.' && i + 2 == folded.size() &&
                      std::ranges::all_of(folded.substr(0, i + 1), is_ascii_digit);
    if (!bare) return true;
  }
  return false;
}

struct PageNumberTokens {
  std::vector<std::string> shape;
  std::optional<int> value;
};


PageNumberTokens page_number_tokens(std::string_view folded) {
  PageNumberTokens tokens;
  std::string token;
  const auto flush = [&] {
    std::string_view view(token);
    while (!view.empty() && kTokenDecoration.contains(view.front())) view.remove_prefix(1);
    while (!view.empty() && kTokenDecoration.contains(view.back())) view.remove_suffix(1);
    if (!view.empty()) {
      if (const auto number = number_of(view); number.has_value()) {
        if (!tokens.value.has_value()) tokens.value = number;
        tokens.shape.emplace_back("#");
      } else {
        tokens.shape.emplace_back(view);
      }
    }
    token.clear();
  };
  for (const char c : folded) {
    if (c == ' ') {
      flush();
    } else if (c == '/') {
      flush();
      tokens.shape.emplace_back("/");
    } else {
      token.push_back(c);
    }
  }
  flush();
  return tokens;
}

bool plausible_page_number(int value, int page_count) {
  if (value < 1 || value > page_count + kPageNumberSlack) return false;
  if (value >= kFirstYear && value <= kLastYear && page_count < value) return false;
  return true;
}

struct FurnitureCandidate {
  int body_index = 0;
  int arena_index = 0;
  int page = 0;
  Band band = Band::kNone;
  std::string normalized;
};

}  // namespace

std::string normalize_running_text(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool pending_space = false;
  for (const char c : text) {
    if (is_ascii_space(c)) {
      pending_space = !out.empty();
      continue;
    }
    if (pending_space) out.push_back(' ');
    pending_space = false;
    if (is_ascii_digit(c)) {
      if (out.empty() || out.back() != '#') out.push_back('#');
      continue;
    }
    out.push_back(ascii_lower(c));
  }
  return out;
}

bool is_page_number(std::string_view text, int page_count) {
  const std::string folded = fold_text(text);
  if (folded.empty() || number_punctuated(folded)) return false;
  const PageNumberTokens tokens = page_number_tokens(folded);
  if (tokens.shape.empty() || !tokens.value.has_value()) return false;
  std::string joined;
  for (const auto& token : tokens.shape) {
    if (!joined.empty()) joined.push_back(' ');
    joined += token;
  }
  if (std::ranges::find(kPageNumberShapes, joined) == kPageNumberShapes.end()) return false;
  return plausible_page_number(*tokens.value, page_count);
}

int demote_running_furniture(docv1::Document* document, const RepairOptions& options,
                             std::vector<std::string>* patterns) {
  const int pages = page_count(*document);
  if (pages < 2) return 0;
  const std::map<int, double> heights = page_heights(*document);
  const auto* body = &document->body();

  // Decide first: every direct body child that is prose with a page and a
  // box, whose whole text block lies in a band, is a candidate; nothing
  // inside a group ever is.
  std::map<int, std::vector<PlacedProse>> placed_by_page;
  for (int index = 0; index < body->children_size(); ++index) {
    const auto* base = prose_base(document, body->children(index));
    if (base == nullptr || base->children_size() > 0) continue;
    // With the furniture tree migrated, furniture lives in the body: an
    // item already on the furniture layer is not demoted again.
    if (options.migrate_furniture_tree &&
        base->content_layer() == docv1::CONTENT_LAYER_FURNITURE) {
      continue;
    }
    const auto placement = provenance_placement(base->prov(), heights);
    if (!placement.has_value()) continue;
    placed_by_page[placement->page].push_back(
        {index, *text_index(body->children(index).ref()), placement->box});
  }
  std::vector<FurnitureCandidate> candidates;
  for (const auto& [page, page_items] : placed_by_page) {
    const double height = heights.at(page);
    const std::vector<std::pair<double, double>> extents = block_extents(page_items);
    for (size_t item = 0; item < page_items.size(); ++item) {
      const auto [block_top, block_bottom] = extents[item];
      const Band band = band_of_extent(block_top, block_bottom, height, options.band_fraction);
      if (band == Band::kNone) continue;
      const auto& placed = page_items[item];
      const std::string& text = document->texts(placed.arena_index).text().base().text();
      int words = 0;
      bool in_word = false;
      for (const char c : text) {
        if (!is_ascii_space(c) && !in_word) ++words;
        in_word = !is_ascii_space(c);
      }
      if (words > options.maximum_furniture_words) continue;
      std::string normalized = normalize_running_text(text);
      if (normalized.empty()) continue;
      candidates.push_back({placed.body_index, placed.arena_index, page, band, std::move(normalized)});
    }
  }
  if (candidates.empty()) return 0;
  std::ranges::sort(candidates, [](const FurnitureCandidate& a, const FurnitureCandidate& b) {
    return a.body_index < b.body_index;
  });

  std::map<std::string, std::set<int>> pages_by_pattern;
  for (const auto& candidate : candidates) {
    pages_by_pattern[candidate.normalized].insert(candidate.page);
  }
  const int threshold = std::max(
      options.minimum_repeat_pages,
      static_cast<int>(std::ceil(options.minimum_repeat_share * static_cast<double>(pages))));

  std::vector<const FurnitureCandidate*> demoted;
  std::set<std::string> matched;
  bool page_numbers = false;
  for (const auto& candidate : candidates) {
    const bool recurring =
        static_cast<int>(pages_by_pattern[candidate.normalized].size()) >= threshold;
    const bool page_number =
        is_page_number(document->texts(candidate.arena_index).text().base().text(), pages);
    if (!recurring && !page_number) continue;
    demoted.push_back(&candidate);
    if (recurring) {
      matched.insert(candidate.normalized);
    } else {
      page_numbers = true;
    }
  }
  if (demoted.empty()) return 0;

  // Then move: relabel, re-parent, and hand the references to the
  // furniture tree in page order (body order within a page).
  std::ranges::stable_sort(demoted, [](const auto* left, const auto* right) {
    return std::pair(left->page, left->body_index) < std::pair(right->page, right->body_index);
  });
  std::set<int> retired_positions;
  for (const auto* candidate : demoted) {
    auto* base = document->mutable_texts(candidate->arena_index)->mutable_text()->mutable_base();
    base->set_label(candidate->band == Band::kTop ? docv1::DOC_ITEM_LABEL_PAGE_HEADER
                                                  : docv1::DOC_ITEM_LABEL_PAGE_FOOTER);
    base->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
    base->mutable_parent()->set_ref(std::string(kFurnitureRef));
    *document->mutable_furniture()->add_children() = body->children(candidate->body_index);
    retired_positions.insert(candidate->body_index);
  }
  google::protobuf::RepeatedPtrField<docv1::RefItem> kept;
  for (int index = 0; index < body->children_size(); ++index) {
    if (!retired_positions.contains(index)) *kept.Add() = body->children(index);
  }
  document->mutable_body()->mutable_children()->Swap(&kept);

  if (patterns != nullptr) {
    for (const auto& pattern : matched) patterns->push_back(pattern);
    if (page_numbers) patterns->emplace_back(kPageNumberPattern);
  }
  return static_cast<int>(demoted.size());
}

}  // namespace grparse
