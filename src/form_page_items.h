#pragma once

// Which items of a Document are on which page.
//
// The fold reads a document page by page, and its passes ask for the items
// of the page at hand. Looking through every item for each page costs the
// pages multiplied by the items, a minute for 8,000 pages of one label and
// one field, so the items are sorted by page once.

#include <cstddef>
#include <map>
#include <set>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse::pdf_form {

// The text items, tables and pictures with a box on one page, by their
// position in the document's lists, in that order.
class PageItems {
 public:
  // Looks through the whole document for page `page`.
  PageItems(const ai::pipestream::document::v1::Document& document, int page);

  int page() const { return page_; }
  // The page's text items, and after them every text item added since
  // begin(), or since this was made: what the fold of a page adds is that
  // page's.
  std::vector<int> texts(const ai::pipestream::document::v1::Document& document) const;
  const std::vector<int>& tables() const { return tables_; }
  const std::vector<int>& pictures() const { return pictures_; }
  // The pieces of text (provenance entries) the document had on the page.
  size_t pieces() const { return pieces_; }

  // The fold of this page starts: what was added before is another page's.
  void begin(const ai::pipestream::document::v1::Document& document);

 private:
  friend std::map<int, PageItems> items_by_page(
      const ai::pipestream::document::v1::Document& document, const std::set<int>& pages);
  PageItems() = default;

  int page_ = 0;
  std::vector<int> texts_;
  std::vector<int> tables_;
  std::vector<int> pictures_;
  size_t pieces_ = 0;
  int added_from_ = 0;
};

// The items of each of `pages`, found in one look through the document.
std::map<int, PageItems> items_by_page(const ai::pipestream::document::v1::Document& document,
                                       const std::set<int>& pages);

}  // namespace grparse::pdf_form
