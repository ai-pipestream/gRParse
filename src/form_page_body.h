#pragma once

// The body of a document, one page at a time.
//
// The fold of a page looks through the body's children for the blocks of
// that page and puts its fields among them. Done on the whole body that
// costs the pages multiplied by the children, so each page is given a body
// of its own blocks, and what the fold made of it goes back into the whole:
// the document comes out as if every page had been folded in the whole body.

#include <list>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse::pdf_form {

class PageBody {
 public:
  // Takes the children out of the document's body. `pages` are the pages
  // that will be opened.
  PageBody(ai::pipestream::document::v1::Document* document, const std::set<int>& pages);

  // Closes the open page, if it is another one, and makes the body the
  // children with something on `page`: the items there, and the groups with
  // such an item in them. Pages are opened in ascending order.
  void open(int page);
  // Names the region of the fields after the open page's last block, which
  // stays right after that block. A region that is not in the body, for want
  // of a block, goes after the last child of this page or an earlier one.
  // A page folded twice has one of each fold.
  void add_last_region(const std::string& region) { last_regions_.push_back(region); }
  // Closes the open page and gives the document its whole body back.
  void restore();

 private:
  struct Child {
    ai::pipestream::document::v1::RefItem item;
    // Put there by the fold of a page.
    bool added = false;
  };
  using Place = std::list<Child>::iterator;

  void close();
  // Where what goes after the last child of `page` or an earlier page goes.
  Place after_page(int page);
  void insert(Place before, const std::vector<std::string>& refs);

  ai::pipestream::document::v1::Document* document_;
  std::list<Child> all_;
  // The children with something on a page, in the body's order.
  std::map<int, std::vector<Place>> on_page_;
  // For each page some child runs on (running_pages), the last child of it
  // or of an earlier page, and its position among the children.
  std::map<int, std::pair<size_t, Place>> last_of_;
  int open_ = 0;
  std::vector<std::string> last_regions_;
};

}  // namespace grparse::pdf_form
