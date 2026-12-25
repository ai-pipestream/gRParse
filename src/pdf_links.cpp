#include "pdf_links.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <numeric>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "chunking/token_counter.h"
#include "grparse/document_geometry.h"
#include "letter_places.h"
#include "linked_letters.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using Places = google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>;
using Spans = google::protobuf::RepeatedPtrField<docv1::InlineSpan>;
using Letters = std::vector<char32_t>;

// The rectangle of a link often misses the middle of its words by a hair, so
// it is taken for this much higher at its top and at its bottom, in shares of
// the page's height.
constexpr double kMargin = 0.001;
// A table cell this many times as high as a link has more lines than the link.
constexpr double kMoreLines = 1.8;
// One this many times as high may have. A link on all of its lines then has its
// middle within this share of the cell's height from the middle of the cell.
constexpr double kMaybeMoreLines = 1.2;
constexpr double kNearMiddle = 0.2;

std::string page_ref(int page_no) { return "#/pages/" + std::to_string(page_no); }

// The size `size` of a page, with a side it does not know taken from the
// other reading of the page.
docv1::Size known_size(docv1::Size size, const docv1::Size& other) {
  const auto known = [](double side, double other_side) {
    return side > 0 ? side : other_side > 0 ? other_side : 1;
  };
  size.set_width(known(size.width(), other.width()));
  size.set_height(known(size.height(), other.height()));
  return size;
}

// A box as shares of its page's sides, down from the page's top left corner.
TopDownBox share_of_page(const docv1::BoundingBox& box, const docv1::Size& page) {
  const TopDownBox down = top_down_box(box, page.height());
  return {down.left / page.width(), down.top / page.height(), down.right / page.width(),
          down.bottom / page.height()};
}

// How many times as high as wide a page is.
double shape_of(const docv1::Size& page) { return page.height() / page.width(); }

// Where a box is on its page, in shares of its sides, after the page was turned
// clockwise.
TopDownBox turned(const TopDownBox& box, int degrees) {
  switch (degrees) {
    case 90:
      return {1 - box.bottom, box.left, 1 - box.top, box.right};
    case 180:
      return {1 - box.right, 1 - box.bottom, 1 - box.left, 1 - box.top};
    case 270:
      return {box.top, 1 - box.right, box.bottom, 1 - box.left};
    default:
      return box;
  }
}

struct PlacedLink {
  TopDownBox box;
  const PdfHyperlinkRegion* leads_to = nullptr;
};

bool same_target(const PlacedLink& one, const PlacedLink& other) {
  return one.leads_to == other.leads_to ||
         (one.leads_to->uri == other.leads_to->uri &&
          one.leads_to->dest_page_no == other.leads_to->dest_page_no);
}

// A unit of a text and the link it is under. A picture is a unit as well, one
// without letters.
struct LinkedUnit : TextUnit {
  const PlacedLink* link = nullptr;
  // Links can lie side by side on a row. The smallest come first.
  std::vector<const PlacedLink*> on_row = {};

  bool is_row() const { return kind == UnitKind::kWordOverLines; }
};

// The middle of a box from its top to its bottom.
double middle_of(const TopDownBox& box) { return (box.top + box.bottom) / 2; }

// The middles and the rows of the units on a page. A link takes those inside its
// rectangle, a row also in part. A middle that one link has taken the next does
// not get. Besides the units it takes, a link looks at about the square root of
// all there are.
class UnitsOnPage {
 public:
  void add(LinkedUnit* unit) {
    if (std::isfinite(unit->x) && std::isfinite(unit->y)) units_.push_back(unit);
  }

  void take(const std::vector<PlacedLink>& links) {
    if (units_.empty()) return;
    sort_in();
    for (const PlacedLink& link : links) {
      take(link);
      if (on_rows_ > kMostOnRows + kOneOnRows * links.size()) give_up_rows();
    }
  }

 private:
  // So few units are looked at one by one.
  static constexpr size_t kFew = 8;

  // The rows of a page take this many links together, and some more for each link it
  // has. A page with more on them has links over very many rows, and is made to be
  // slow. A row that lacks some of its links can tell a wrong one, so they have none.
  static constexpr size_t kMostOnRows = 1'000'000;
  static constexpr size_t kOneOnRows = 8;

  // From now on the rows have no links and take none.
  void give_up_rows() {
    for (LinkedUnit* unit : units_) unit->on_row = {};
    on_rows_ = 0;
    rows_are_given_up_ = true;
    sort_in();
  }

  bool has_room(const LinkedUnit& unit) const {
    return unit.is_row() ? !rows_are_given_up_ : unit.link == nullptr;
  }

  // Gives a link the units inside its rectangle, or else those of a line it is in
  // the upper half of.
  void take(const PlacedLink& link) {
    const auto [left, top, right, bottom] = link.box;
    if (take(0, {left, top - kMargin, right, bottom + kMargin}, link) > 0) return;
    // A raised number makes the box of its line higher, and then its link can
    // be all above the middle of the line. Its own middle is in the upper half
    // of that box then, where it is in the lower half of the box above.
    const LinkedUnit* line = nullptr;
    double off = std::numeric_limits<double>::infinity();
    find_line(0, link.box, &off, &line);
    if (line != nullptr) take(0, {left, line->y - kMargin, right, line->y + kMargin}, link);
  }

  // The units from `first` to `last`: the box around their middles and rows, the
  // highest of their lines, how many of them have room for a link, and where the
  // two halves of them are, if they are not few.
  struct Node {
    TopDownBox around;
    double line_height = 0;
    size_t first = 0;
    size_t last = 0;
    size_t with_room = 0;
    size_t half = 0;
    size_t other_half = 0;
  };

  void sort_in() {
    nodes_.clear();
    split(0, units_.size());
  }

  size_t split(size_t first, size_t last) {
    const auto at = [this](size_t index) {
      return units_.begin() + static_cast<std::ptrdiff_t>(index);
    };
    TopDownBox around{(*at(first))->x, (*at(first))->y, (*at(first))->x, (*at(first))->y};
    double line_height = 0;
    size_t with_room = 0;
    std::for_each(at(first), at(last), [&](const LinkedUnit* unit) {
      if (has_room(*unit)) ++with_room;
      line_height = std::max(line_height, unit->line_height);
      around.left = std::min(around.left, unit->x - unit->reach);
      around.top = std::min(around.top, unit->y);
      around.right = std::max(around.right, unit->x + unit->reach);
      around.bottom = std::max(around.bottom, unit->y);
    });
    const size_t node = nodes_.size();
    nodes_.push_back({.around = around,
                      .line_height = line_height,
                      .first = first,
                      .last = last,
                      .with_room = with_room});
    if (last - first <= kFew) return node;
    const size_t middle = first + (last - first) / 2;
    const bool across = around.width() > around.height();
    std::nth_element(at(first), at(middle), at(last),
                     [across](const LinkedUnit* one, const LinkedUnit* other) {
                       return across ? one->x < other->x : one->y < other->y;
                     });
    const size_t half = split(first, middle);
    const size_t other_half = split(middle, last);
    nodes_[node].half = half;
    nodes_[node].other_half = other_half;
    return node;
  }

  // Gives the link the units of a node inside `box`, and says how many.
  size_t take(size_t index, const TopDownBox& box, const PlacedLink& link) {
    Node& node = nodes_[index];
    if (node.with_room == 0 || node.around.left > box.right || node.around.right < box.left ||
        node.around.top > box.bottom || node.around.bottom < box.top) {
      return 0;
    }
    size_t taken = 0;
    if (node.half != 0) {
      taken = take(node.half, box, link) + take(node.other_half, box, link);
      node.with_room = nodes_[node.half].with_room + nodes_[node.other_half].with_room;
      return taken;
    }
    for (size_t at = node.first; at < node.last; ++at) {
      LinkedUnit& unit = *units_[at];
      if (!has_room(unit) || unit.x + unit.reach < box.left || unit.x - unit.reach > box.right ||
          unit.y < box.top || unit.y > box.bottom) {
        continue;
      }
      ++taken;
      if (unit.is_row()) {
        unit.on_row.push_back(&link);
        ++on_rows_;
      } else {
        unit.link = &link;
        --node.with_room;
      }
    }
    return taken;
  }

  // Finds the line of a node that has the middle of a link in the upper half of
  // its box, by one of its units under that. It is the nearest to it, and less
  // than `off` away. Then `off` is how far.
  void find_line(size_t index, const TopDownBox& link, double* off,
                 const LinkedUnit** line) const {
    const Node& node = nodes_[index];
    const double middle = middle_of(link);
    const double least = node.around.top - middle;
    if (node.around.left > link.right || node.around.right < link.left ||
        node.around.bottom < middle || least >= *off || 2 * least >= node.line_height) {
      return;
    }
    if (node.half != 0) {
      find_line(node.half, link, off, line);
      find_line(node.other_half, link, off, line);
      return;
    }
    for (size_t at = node.first; at < node.last; ++at) {
      const LinkedUnit& unit = *units_[at];
      const double away = unit.y - middle;
      if (unit.x < link.left || unit.x > link.right || away < 0 || away >= *off ||
          2 * away >= unit.line_height) {
        continue;
      }
      *off = away;
      *line = &unit;
    }
  }

  std::vector<LinkedUnit*> units_;
  std::vector<Node> nodes_;
  size_t on_rows_ = 0;
  bool rows_are_given_up_ = false;
};

// A page with links on it: the size that what was read there is measured
// against, the size of the page in the file, how it was turned to be read, and
// the links, the smallest first.
struct Page {
  docv1::Size size;
  docv1::Size size_in_file;
  int turn = 0;
  std::vector<PlacedLink> links;
  UnitsOnPage units;
};

// What links can lie on.
struct LinkedText {
  docv1::TextItemBase* item = nullptr;
  Letters letters;
  std::vector<LinkedUnit> units;
};
struct LinkedCell {
  docv1::TableData* table = nullptr;
  int number = 0;
  TopDownBox box;
  Letters letters;
  std::vector<LinkedUnit> units;
};
struct LinkedPicture {
  docv1::PictureItem* item = nullptr;
  std::vector<LinkedUnit> units;
};

std::vector<LinkedUnit> not_linked_yet(const std::vector<TextUnit>& found) {
  std::vector<LinkedUnit> units;
  units.reserve(found.size());
  for (const TextUnit& unit : found) units.push_back({unit});
  return units;
}

// The link of a broken word or of some words on lines. Half of its places are on
// its first line, the others on its last.
const PlacedLink* link_on_lines(std::span<const LinkedUnit> places) {
  const size_t half = places.size() / 2;
  const bool is_word = places.front().kind == UnitKind::kBrokenWord;
  for (const LinkedUnit& first : places.first(half)) {
    for (const LinkedUnit& last : places.subspan(half)) {
      if (first.link == nullptr || last.link == nullptr) {
        // A link on one line of a broken word is on the whole word. But one on
        // what may be a single line can be on a raised number there.
        if (!is_word) continue;
        return first.link == nullptr ? last.link : first.link;
      }
      // One that is on both lines is around all of them. Two are on both lines of
      // a word, if they lead to the same place, but only on some of several words,
      // and on which, nobody says.
      if (first.link == last.link || (is_word && same_target(*first.link, *last.link))) {
        return first.link;
      }
    }
  }
  return nullptr;
}

// What of a row no link has yet.
class OpenParts {
 public:
  OpenParts(double left, double right) : parts_{{left, right}} {}

  // Takes what is open between two places, and says how wide it is.
  double take(double left, double right) {
    double width = 0;
    auto part = parts_.upper_bound(left);
    if (part != parts_.begin()) --part;
    while (part != parts_.end() && part->first < right) {
      const auto [from, to] = *part;
      const double start = std::max(from, left);
      const double end = std::min(to, right);
      if (start >= end) {
        ++part;
        continue;
      }
      width += end - start;
      part = parts_.erase(part);
      if (from < start) parts_.emplace(from, start);
      if (end < to) parts_.emplace(end, to);
    }
    return width;
  }

 private:
  // Where each part ends, by where it begins.
  std::map<double, double> parts_;
};

// A word by itself that goes over lines, and the links on its rows. What is beside
// it can reach into its box, so not every one of them has to be its own.
class WordOverLines {
 public:
  explicit WordOverLines(std::span<const LinkedUnit> rows)
      : rows_(rows),
        left_(rows[0].x - rows[0].reach),
        right_(rows[0].x + rows[0].reach),
        first_line_(rows.front().y),
        last_line_(rows.back().y),
        half_line_(rows[1].y - rows[0].y) {}

  // A link all over the word lies behind those on its lines.
  const PlacedLink* link() const {
    const PlacedLink* in_front = link_of_most(shares(false));
    return in_front != nullptr ? in_front : link_of_most(shares(true));
  }

 private:
  // Links with one target are those of the word when they are on its first line
  // and on its last and have at least this part of all rows. Others may have no
  // more than this part of one row, as the number of a note does, or this part of
  // each, as what stands beside all the lines does when it reaches into the box.
  static constexpr double kLeastOfAll = 0.2;
  static constexpr double kMostOfOne = 0.25;
  static constexpr double kMostOfEach = 0.125;

  // How much of a row a link has. Where two lie, the first has it.
  struct Share {
    const PlacedLink* link = nullptr;
    size_t row = 0;
    double width = 0;
  };

  bool goes_across(const TopDownBox& link) const {
    return link.left <= left_ && link.right >= right_;
  }
  bool goes_down(const TopDownBox& link) const {
    return link.top <= first_line_ && link.bottom >= last_line_;
  }

  // Whether a link is on the word and not on what stands beside it, above it or
  // below it. One on all of its lines is around them, so it is on their middle.
  // Any other has its own middle in the word, or goes from side to side of it.
  bool is_on_word(const TopDownBox& link) const {
    if (goes_down(link)) return link.left <= rows_[0].x && link.right >= rows_[0].x;
    const double across = (link.left + link.right) / 2;
    const double down = middle_of(link);
    return ((across >= left_ && across <= right_) || goes_across(link)) &&
           down >= first_line_ - half_line_ && down <= last_line_ + half_line_;
  }

  // What the links on the word have of its rows, with or without those that are
  // all over it.
  std::vector<Share> shares(bool with_all_over) const {
    std::vector<Share> all;
    for (size_t row = 0; row < rows_.size(); ++row) {
      OpenParts open(left_, right_);
      for (const PlacedLink* link : rows_[row].on_row) {
        const TopDownBox& box = link->box;
        if (!is_on_word(box) || (!with_all_over && goes_across(box) && goes_down(box))) continue;
        all.push_back({link, row, open.take(box.left, box.right)});
      }
    }
    return all;
  }

  const PlacedLink* link_of_most(const std::vector<Share>& shares) const {
    // What another target has is taken away from what this one has. If one target
    // has more than half of it all, it is the one that is left. So the targets are
    // not all compared with each other.
    const PlacedLink* most = nullptr;
    double more = 0;
    for (const Share& share : shares) {
      if (most == nullptr) most = share.link;
      more += same_target(*share.link, *most) ? share.width : -share.width;
      if (more >= 0) continue;
      most = share.link;
      more = -more;
    }
    if (most == nullptr) return nullptr;
    double with_it = 0;
    bool on_first = false;
    bool on_last = false;
    std::vector<double> with_others(rows_.size());
    for (const Share& share : shares) {
      if (!same_target(*share.link, *most)) {
        with_others[share.row] += share.width;
        continue;
      }
      with_it += share.width;
      on_first = on_first || share.row == 0;
      on_last = on_last || share.row + 1 == rows_.size();
    }
    const double row = right_ - left_;
    const double all = static_cast<double>(rows_.size()) * row;
    if (!on_first || !on_last || with_it < kLeastOfAll * all) return nullptr;
    const double in_all = std::accumulate(with_others.begin(), with_others.end(), 0.0);
    const double of_one = *std::max_element(with_others.begin(), with_others.end());
    return in_all <= kMostOfOne * row || of_one <= kMostOfEach * row ? most : nullptr;
  }

  std::span<const LinkedUnit> rows_;
  double left_;
  double right_;
  double first_line_;
  double last_line_;
  double half_line_;
};

// Decides which link the units have that go over lines.
void choose_links_over_lines(std::vector<LinkedUnit>* units) {
  for (auto first = units->begin(); first != units->end();) {
    const auto next = std::find_if(first, units->end(), [first](const LinkedUnit& unit) {
      return unit.start != first->start;
    });
    if (next - first > 1) {
      const std::span<const LinkedUnit> places{first, next};
      const PlacedLink* link = first->kind == UnitKind::kWordOverLines
                                   ? WordOverLines(places).link()
                                   : link_on_lines(places);
      std::for_each(first, next, [link](LinkedUnit& unit) { unit.link = link; });
    }
    first = next;
  }
}

// Whether a text has only spaces from `start` to `end`.
bool only_spaces(const Letters& letters, int start, int end) {
  for (int at = start; at < end; ++at) {
    if (!chunking::is_wordish_whitespace(letters[at])) return false;
  }
  return true;
}

// Adds the links of a text. Units with one target and only spaces between them
// have one span. What is linked already stays as it is.
void add_spans(const Letters& letters, const std::vector<LinkedUnit>& units, Spans* spans) {
  std::vector<bool> linked = linked_letters(*spans, letters.size());
  docv1::InlineSpan* open = nullptr;
  const PlacedLink* open_link = nullptr;
  for (const LinkedUnit& unit : units) {
    const auto start = linked.begin() + unit.start;
    const auto end = linked.begin() + unit.end;
    if (unit.link == nullptr || std::find(start, end, true) != end) continue;
    std::fill(start, end, true);
    if (open != nullptr && same_target(*open_link, *unit.link) &&
        only_spaces(letters, open->range().end(), unit.start)) {
      open->mutable_range()->set_end(unit.end);
      continue;
    }
    open = spans->Add();
    open_link = unit.link;
    open->mutable_range()->set_start(unit.start);
    open->mutable_range()->set_end(unit.end);
    if (unit.link->leads_to->uri.empty()) {
      open->mutable_target()->set_ref(page_ref(unit.link->leads_to->dest_page_no));
    } else {
      open->set_hyperlink(unit.link->leads_to->uri);
    }
  }
}

// The address that all letters, numbers and signs of a text lead to; null when
// they do not have one in common.
const std::string* address_of_all(const Letters& letters, const Spans& spans) {
  const std::string* address = nullptr;
  for (const docv1::InlineSpan& span : spans) {
    if (span.has_target()) return nullptr;
    if (!span.has_hyperlink()) continue;
    if (address != nullptr && *address != span.hyperlink()) return nullptr;
    address = &span.hyperlink();
  }
  if (address == nullptr) return nullptr;
  const std::vector<bool> linked = linked_letters(spans, letters.size());
  for (int at = 0; at < static_cast<int>(letters.size()); ++at) {
    if (!linked[at] && !only_spaces(letters, at, at + 1)) return nullptr;
  }
  return address;
}

void put(LinkedText* text) {
  // An address of its own is the link of all its letters.
  if (text->item->has_hyperlink()) return;
  choose_links_over_lines(&text->units);
  add_spans(text->letters, text->units, text->item->mutable_spans());
  const std::string* address = address_of_all(text->letters, text->item->spans());
  if (address != nullptr) text->item->set_hyperlink(*address);
}

// Whether a link is on one line of a cell that has several.
bool is_on_one_line_of(const TopDownBox& cell, const TopDownBox& link) {
  const double lines = cell.height() / link.height();
  const double off = std::abs(middle_of(cell) - middle_of(link));
  return lines >= kMoreLines || (lines >= kMaybeMoreLines && off > kNearMiddle * cell.height());
}

// Links the cell and the copies of it that the grid has at every place the
// cell covers.
void put(LinkedCell* cell) {
  choose_links_over_lines(&cell->units);
  // Which of the words of several lines a link is on, the cell does not say.
  for (LinkedUnit& unit : cell->units) {
    const bool has_other_words =
        unit.kind == UnitKind::kInCell || unit.kind == UnitKind::kWordsOnLines;
    if (has_other_words && unit.link != nullptr && is_on_one_line_of(cell->box, unit.link->box)) {
      unit.link = nullptr;
    }
  }
  docv1::TableData* table = cell->table;
  add_spans(cell->letters, cell->units,
            table->mutable_table_cells(cell->number)->mutable_spans());
  const docv1::TableCell& linked = table->table_cells(cell->number);
  const int rows = std::min(linked.end_row_offset_idx(), table->grid_size());
  for (int row = std::max(linked.start_row_offset_idx(), 0); row < rows; ++row) {
    docv1::TableRow* cells = table->mutable_grid(row);
    const int columns = std::min(linked.end_col_offset_idx(), cells->cells_size());
    for (int column = std::max(linked.start_col_offset_idx(), 0); column < columns; ++column) {
      docv1::TableCell* copy = cells->mutable_cells(column);
      if (copy->text() == linked.text()) {
        add_spans(cell->letters, cell->units, copy->mutable_spans());
      }
    }
  }
}

void put(const LinkedPicture& picture) {
  for (const LinkedUnit& unit : picture.units) {
    if (unit.link == nullptr) continue;
    if (unit.link->leads_to->uri.empty()) {
      picture.item->mutable_target()->set_ref(page_ref(unit.link->leads_to->dest_page_no));
    } else {
      picture.item->set_hyperlink(unit.link->leads_to->uri);
    }
    return;
  }
}

// The links of a catalog and what lies under them.
class Links {
 public:
  // `page_read` gives a page as it was read, and null for one whose links are
  // not wanted.
  template <typename PageRead>
  Links(const PdfCatalog& catalog, const PageRead& page_read) {
    for (const PdfHyperlinkRegion& link : catalog.hyperlinks) {
      if (!can_be_put(link)) continue;
      auto page = pages_.find(link.page_no);
      if (page == pages_.end()) {
        const docv1::PageItem* read = page_read(link.page_no);
        if (read == nullptr) continue;
        page = pages_.try_emplace(link.page_no).first;
        const auto listed = catalog.pages.find(link.page_no);
        docv1::Size in_file;
        if (listed != catalog.pages.end()) in_file = listed->second.size.value_or(in_file);
        const int turn = turn_of(*read);
        const auto turned_too = [turn](const docv1::Size& size) {
          return turned_size(size.width(), size.height(), turn);
        };
        page->second.turn = turn;
        page->second.size_in_file = known_size(in_file, turned_too(read->size()));
        page->second.size = known_size(read->size(), turned_too(in_file));
      }
      const TopDownBox box =
          turned(share_of_page(link.bbox, page->second.size_in_file), page->second.turn);
      page->second.links.push_back({box, &link});
    }
    for (auto& [page_no, page] : pages_) {
      // Of two as large as each other the later one in the file lies on top.
      std::ranges::reverse(page.links);
      std::ranges::stable_sort(page.links, {}, [](const PlacedLink& link) {
        return link.box.width() * link.box.height();
      });
    }
  }

  // Puts the links on a document or on a page of one.
  template <typename Read>
  void put_on(Read* read) {
    if (pages_.empty()) return;
    for (docv1::BaseTextItem& item : *read->mutable_texts()) {
      // Code has no place for a link.
      if (docv1::TextItemBase* base = mutable_text_base_of(&item)) add(base);
    }
    for (docv1::TableItem& table : *read->mutable_tables()) add(&table);
    for (docv1::PictureItem& picture : *read->mutable_pictures()) add(&picture);
    for (LinkedText& text : texts_) add_units(&text.units);
    for (LinkedCell& cell : cells_) add_units(&cell.units);
    for (LinkedPicture& picture : pictures_) add_units(&picture.units);
    for (auto& [page_no, page] : pages_) page.units.take(page.links);
    for (LinkedText& text : texts_) put(&text);
    for (LinkedCell& cell : cells_) put(&cell);
    for (const LinkedPicture& picture : pictures_) put(picture);
  }

 private:
  // The page an item has a place on, if there are links on it.
  const Page* page_of(const docv1::ProvenanceItem& place) const {
    const auto page = pages_.find(place.page_no());
    return page != pages_.end() && place.has_bbox() ? &page->second : nullptr;
  }

  void add(docv1::TextItemBase* item) {
    const auto is_on_linked_page = [this](const docv1::ProvenanceItem& place) {
      return page_of(place) != nullptr;
    };
    if (std::ranges::none_of(item->prov(), is_on_linked_page)) return;
    Letters letters = chunking::decode_utf8(item->text());
    // Charspans count in `orig`, which has the marker of a list item in front
    // of the text.
    Letters read = letters;
    if (item->orig().size() > item->text().size() && item->orig().ends_with(item->text())) {
      read = chunking::decode_utf8(item->orig());
    }
    const int marker = static_cast<int>(read.size() - letters.size());
    std::vector<TextPiece> pieces;
    for (const docv1::ProvenanceItem& place : item->prov()) {
      const Page* page = page_of(place);
      if (page == nullptr) continue;
      TextPiece piece{0, static_cast<int>(read.size()), place.page_no(),
                      share_of_page(place.bbox(), page->size), shape_of(page->size)};
      if (place.has_charspan()) {
        piece.start = place.charspan().start();
        piece.end = place.charspan().end();
      }
      pieces.push_back(piece);
    }
    std::vector<LinkedUnit> units =
        not_linked_yet(units_on_pages(read, marker, std::move(pieces)));
    texts_.push_back({item, std::move(letters), std::move(units)});
  }

  // The cells of a table do not say on which page they are, so it has to
  // stand on one.
  void add(docv1::TableItem* item) {
    const Places& places = item->prov();
    if (places.empty()) return;
    const int page_no = places[0].page_no();
    const auto page = pages_.find(page_no);
    if (page == pages_.end() ||
        std::ranges::any_of(places, [page_no](const docv1::ProvenanceItem& place) {
          return place.page_no() != page_no;
        })) {
      return;
    }
    docv1::TableData* table = item->mutable_data();
    for (int number = 0; number < table->table_cells_size(); ++number) {
      const docv1::TableCell& cell = table->table_cells(number);
      if (!cell.has_bbox()) continue;
      const docv1::Size& size = page->second.size;
      Letters letters = chunking::decode_utf8(cell.text());
      const TextPiece piece{.end = static_cast<int>(letters.size()),
                            .page_no = page_no,
                            .box = share_of_page(cell.bbox(), size),
                            .page_shape = shape_of(size),
                            .is_cell = true};
      std::vector<LinkedUnit> units = not_linked_yet(units_on_pages(letters, 0, {piece}));
      cells_.push_back({table, number, piece.box, std::move(letters), std::move(units)});
    }
  }

  void add(docv1::PictureItem* item) {
    if (item->has_hyperlink() || item->has_target()) return;
    LinkedPicture picture{item, {}};
    for (const docv1::ProvenanceItem& place : item->prov()) {
      const Page* page = page_of(place);
      if (page == nullptr) continue;
      const TopDownBox box = share_of_page(place.bbox(), page->size);
      picture.units.push_back(
          {{0, 0, place.page_no(), (box.left + box.right) / 2, (box.top + box.bottom) / 2}});
    }
    pictures_.push_back(std::move(picture));
  }

  void add_units(std::vector<LinkedUnit>* units) {
    for (LinkedUnit& unit : *units) pages_.at(unit.page_no).units.add(&unit);
  }

  std::map<int, Page> pages_;
  std::vector<LinkedText> texts_;
  std::vector<LinkedCell> cells_;
  std::vector<LinkedPicture> pictures_;
};

}  // namespace

bool can_be_put(const PdfHyperlinkRegion& link) {
  const TopDownBox box = top_down_box(link.bbox, 0);
  return (!link.uri.empty() || link.dest_page_no > 0) && std::isfinite(box.width()) &&
         std::isfinite(box.height()) && box.width() > 0 && box.height() > 0;
}

void put_links(const PdfCatalog& catalog, docv1::Document* document) {
  Links links(catalog, [document](int page_no) {
    const auto page = document->pages().find(page_no);
    return page != document->pages().end() ? &page->second : &docv1::PageItem::default_instance();
  });
  links.put_on(document);
}

void put_links(const PdfCatalog& catalog, parsev1::PageData* page) {
  Links links(catalog, [page](int page_no) {
    return page_no == page->page_number() ? &page->page_meta() : nullptr;
  });
  links.put_on(page);
}

}  // namespace grparse
