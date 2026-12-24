#pragma once

// A chunk while the chunker's passes still work on it.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace grparse::chunking {

// One chunk while it is still being built. The proto is materialized only
// once every pass has run, so merging and splitting stay plain data folds.
struct WorkChunk {
  std::string text;
  std::vector<std::string> headings;
  std::vector<std::string> captions;
  std::vector<std::string> doc_items;
  std::set<int> pages;
  // The offset span is reported only when every text item the chunk consumed
  // had an entry (offsets_complete) and at least one did (offsets_known).
  bool offsets_known = false;
  bool offsets_complete = true;
  std::uint64_t start = 0;
  std::uint64_t end = 0;
  // True when the chunk is exactly one offset-table entry's text, which is
  // the only case where a split piece's own span can be derived.
  bool offsets_exact = false;
  std::optional<double> min_confidence;
  bool saw_digital = false;
  bool saw_ocr = false;
  // The language tags of the chunk's text items (each item's own, else the
  // document's), and whether any text item had none. The chunk reports a
  // language only when every item agrees on one.
  std::set<std::string> languages;
  bool language_unknown = false;
};

// The headings block a chunk is contextualized with: the trail joined with
// newlines, then a newline before the text. Empty trail, no prefix.
inline std::string contextualized(const WorkChunk& chunk) {
  std::string out;
  for (const auto& heading : chunk.headings) {
    out += heading;
    out.push_back('\n');
  }
  out += chunk.text;
  return out;
}

inline std::string join(const std::vector<std::string>& parts, std::string_view separator) {
  std::string out;
  for (std::size_t index = 0; index < parts.size(); ++index) {
    if (index != 0) out += separator;
    out += parts[index];
  }
  return out;
}

}  // namespace grparse::chunking
