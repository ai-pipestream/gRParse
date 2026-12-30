#pragma once

// Sets a Document's image bytes aside for as long as the guard lives.
//
// A chunker reads text, structure and layout; the encoded pictures a
// Document may carry (ImageRef.data, on pages, pictures, tables and other
// items) are most of a large Document's bytes and no part of what a chunker
// reads. A caller about to serialize the Document for one takes them out
// first, without copying the Document and without copying the bytes: each
// is moved into the guard and moved back when the guard goes away, on every
// path out of the scope.

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse::chunking {

class HeldImageBytes {
 public:
  // Takes every ImageRef.data out of `document`, wherever the contract
  // puts an ImageRef. `document` must outlive the guard, and no other
  // thread may read or change it meanwhile.
  explicit HeldImageBytes(ai::pipestream::document::v1::Document* document);
  ~HeldImageBytes();
  HeldImageBytes(const HeldImageBytes&) = delete;
  HeldImageBytes& operator=(const HeldImageBytes&) = delete;

  // How many images had bytes, and how many bytes they are together.
  std::size_t images() const { return held_.size(); }
  std::size_t bytes() const { return bytes_; }

  // The map fields of the contract that can hold an image and that the
  // guard does not reach, by full name. Empty, or the guard would leave
  // their bytes in the Document; the test fails on any entry.
  static std::vector<std::string> unwalked_image_maps();

 private:
  std::vector<std::pair<ai::pipestream::document::v1::ImageRef*, std::string>> held_;
  std::size_t bytes_ = 0;
};

}  // namespace grparse::chunking
