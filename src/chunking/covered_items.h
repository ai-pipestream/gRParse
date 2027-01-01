#pragma once

// The items of a Document as a chunk cut by another chunker covers them:
// what each one adds to the chunk's metadata, folded exactly as the
// hierarchical walk folds the items of its own chunks. Internal seam of the
// chunking module (turbo_chunk_map.cpp is the caller).

#include <optional>
#include <string>
#include <vector>

#include "chunker.h"
#include "document_walk.h"
#include "work_chunk.h"

namespace grparse::chunking {

class CoveredItems {
 public:
  // `document`, `offsets` and `options` must outlive this object.
  CoveredItems(const ai::pipestream::document::v1::Document& document,
               const OffsetTable& offsets, const ChunkOptions& options)
      : offsets_(offsets), walk_(document, offsets, options) {}

  // The text of the text item at `ref` as the offset table measures it;
  // null when `ref` names no text item.
  const std::string* text(const std::string& ref) const;

  // The item's place in the document's text stream; null when the offset
  // table has no row for it.
  const OffsetEntry* offsets(const std::string& ref) const;

  // Whether `ref` is in a layer the chunkers chunk (the body).
  bool in_body(const std::string& ref) const;

  // Records the title or section header at `ref` on the heading trail and
  // returns its level (0 for a title); nothing, and no change, for any
  // other item.
  std::optional<int> heading(const std::string& ref);

  // The headings on the trail that are above `level`, outermost first: the
  // ones still in force over a heading of that level.
  std::vector<std::string> trail_above(int level) const;

  // Adds the item to `chunk`: its reference, pages, confidence, language
  // and text source, and its offset row into the chunk's span.
  void cover(WorkChunk* chunk, const std::string& ref) { walk_.absorb(chunk, ref); }

  // The language the document declares, in canonical case; empty when it
  // declares none. A chunk with no text item of its own is in it.
  std::string document_language() const;

  // The texts of the captions the table or picture at `ref` names, in
  // reference order; empty for any other item.
  std::vector<std::string> captions(const std::string& ref) const;

 private:
  const OffsetTable& offsets_;
  Chunker walk_;
};

}  // namespace grparse::chunking
