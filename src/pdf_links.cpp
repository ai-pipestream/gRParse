#include "pdf_links.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "chunking/token_counter.h"
#include "grparse/arena_ref.h"
#include "grparse/document_assembly.h"
#include "grparse/document_geometry.h"
#include "page_words.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using Provenance = google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>;
using Spans = google::protobuf::RepeatedPtrField<docv1::InlineSpan>;

constexpr std::string_view kPagePrefix = "#/pages/";

std::string page_ref(int page_no) { return std::string(kPagePrefix) + std::to_string(page_no); }

// The page an internal reference leads to; zero for any other reference.
int page_of(const docv1::FineRef& target) {
  return arena_index(target.ref(), kPagePrefix).value_or(0);
}

// Code has its text and its places in fields of its own.
const std::string& text_of(const docv1::BaseTextItem& item) {
  const docv1::TextItemBase* base = text_base_of(item);
  return base != nullptr ? base->text() : item.code().text();
}

const Provenance& provenance_of(const docv1::BaseTextItem& item) {
  const docv1::TextItemBase* base = text_base_of(item);
  return base != nullptr ? base->prov() : item.code().prov();
}

// What one page of a Document holds, and the size its boxes are measured
// against.
struct Page {
  int page_no = 0;
  docv1::Size size;
  std::vector<docv1::BaseTextItem*> texts;
  std::vector<docv1::TableItem*> tables;
  std::vector<docv1::PictureItem*> pictures;
};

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

std::vector<TopDownBox> shares_of_page(const Provenance& prov, const Page& page) {
  std::vector<TopDownBox> boxes;
  for (const docv1::ProvenanceItem& place : prov) {
    if (place.page_no() == page.page_no && place.has_bbox()) {
      boxes.push_back(share_of_page(place.bbox(), page.size));
    }
  }
  return boxes;
}

// Adds links to texts and table cells, each link once.
class LinkSpans {
 public:
  void add(Spans* spans, int start, int end, const PdfHyperlinkRegion& link) {
    if (start >= end) return;
    const bool on_page = link.uri.empty();
    std::string leads_to = on_page ? page_ref(link.dest_page_no) : link.uri;
    const auto [known, first] = known_.try_emplace(spans);
    if (first) {
      for (const docv1::InlineSpan& span : *spans) {
        const int from = span.range().start();
        const int to = span.range().end();
        if (span.has_hyperlink()) known->second.emplace(from, to, false, span.hyperlink());
        if (span.has_target()) known->second.emplace(from, to, true, span.target().ref());
      }
    }
    if (!known->second.emplace(start, end, on_page, leads_to).second) return;
    docv1::InlineSpan* span = spans->Add();
    span->mutable_range()->set_start(start);
    span->mutable_range()->set_end(end);
    if (on_page) {
      span->mutable_target()->set_ref(std::move(leads_to));
    } else {
      span->set_hyperlink(std::move(leads_to));
    }
  }

 private:
  // For each text what is linked in it: from where to where, whether to a
  // page of the document, and which page or address.
  std::unordered_map<const Spans*, std::set<std::tuple<int, int, bool, std::string>>> known_;
};

// What the inspector read on a page, its boxes as shares of `size`.
PageWords inspector_words(const std::vector<PdfPageText>& texts, const docv1::Size& size) {
  PageWords words;
  for (const PdfPageText& text : texts) words.add(text.text, {share_of_page(text.bbox, size)});
  return words;
}

// The texts of a page that the words of a link can be in: its text items, the
// cells of its tables, and its code, which has no place for a link.
class PageTexts {
 public:
  explicit PageTexts(const Page& page) {
    for (docv1::BaseTextItem* item : page.texts) {
      words_.add(text_of(*item), shares_of_page(provenance_of(*item), page));
      homes_.push_back({.item = mutable_text_base_of(item)});
    }
    for (docv1::TableItem* table : page.tables) {
      const std::vector<TopDownBox> whole = shares_of_page(table->prov(), page);
      for (int cell = 0; cell < table->data().table_cells_size(); ++cell) {
        const docv1::TableCell& read = table->data().table_cells(cell);
        words_.add(read.text(), read.has_bbox()
                                    ? std::vector{share_of_page(read.bbox(), page.size)}
                                    : whole);
        homes_.push_back({.table = table->mutable_data(), .cell = cell});
      }
    }
  }

  // Puts a link on its words, which stand in what the inspector read.
  void link(PageWords* inspector, const PdfHyperlinkRegion& link, LinkSpans* spans) {
    const TextPart words{link.words->text, link.words->start, link.words->end};
    for (const TextPart& part : inspector->find_in(words_, words)) {
      const auto start = static_cast<int>(part.start);
      const auto end = static_cast<int>(part.end);
      const Home& home = homes_[part.text];
      if (home.item != nullptr) {
        spans->add(home.item->mutable_spans(), start, end, link);
        if (!link.uri.empty() && !home.item->has_hyperlink() && words_.is_whole(part)) {
          home.item->set_hyperlink(link.uri);
        }
      } else if (home.table != nullptr) {
        spans->add(home.table->mutable_table_cells(home.cell)->mutable_spans(), start, end, link);
        linked_cells_.emplace(home.table, home.cell);
      }
    }
  }

  // The grid of a table has a copy of a cell at every place it covers. Gives
  // the copies the links of their cells.
  void repeat_in_grids() const {
    for (const auto& [table, cell] : linked_cells_) {
      repeat_in_grid(table->table_cells(cell), table);
    }
  }

 private:
  // Where the links of a text go: into a text item or a cell of a table.
  struct Home {
    docv1::TextItemBase* item = nullptr;
    docv1::TableData* table = nullptr;
    int cell = 0;
  };

  static void repeat_in_grid(const docv1::TableCell& cell, docv1::TableData* table) {
    const int rows = std::min(cell.end_row_offset_idx(), table->grid_size());
    for (int row = std::max(cell.start_row_offset_idx(), 0); row < rows; ++row) {
      docv1::TableRow* cells = table->mutable_grid(row);
      const int columns = std::min(cell.end_col_offset_idx(), cells->cells_size());
      for (int column = std::max(cell.start_col_offset_idx(), 0); column < columns; ++column) {
        docv1::TableCell* copy = cells->mutable_cells(column);
        if (copy->start_row_offset_idx() == cell.start_row_offset_idx() &&
            copy->start_col_offset_idx() == cell.start_col_offset_idx()) {
          *copy->mutable_spans() = cell.spans();
        }
      }
    }
  }

  PageWords words_;
  std::vector<Home> homes_;
  std::set<std::pair<docv1::TableData*, int>> linked_cells_;
};

// Puts a link that has only a place on each line and picture whose middle it
// covers.
void put_by_place(const PdfHyperlinkRegion& link, const TopDownBox& place, const Page& page,
                  LinkSpans* spans) {
  const auto covers = [&](const docv1::ProvenanceItem& prov) {
    if (prov.page_no() != page.page_no || !prov.has_bbox()) return false;
    const TopDownBox box = share_of_page(prov.bbox(), page.size);
    const double x = (box.left + box.right) / 2;
    const double y = (box.top + box.bottom) / 2;
    return x >= place.left && x <= place.right && y >= place.top && y <= place.bottom;
  };
  for (docv1::BaseTextItem* item : page.texts) {
    docv1::TextItemBase* base = mutable_text_base_of(item);
    if (base == nullptr) continue;
    for (const docv1::ProvenanceItem& prov : base->prov()) {
      if (!covers(prov)) continue;
      if (prov.has_charspan()) {
        spans->add(base->mutable_spans(), prov.charspan().start(), prov.charspan().end(), link);
      } else {
        spans->add(base->mutable_spans(), 0, static_cast<int>(utf8_codepoint_count(base->text())),
                   link);
      }
    }
  }
  for (docv1::PictureItem* picture : page.pictures) {
    if (picture->has_hyperlink() || picture->has_target() ||
        std::ranges::none_of(picture->prov(), covers)) {
      continue;
    }
    if (link.uri.empty()) {
      picture->mutable_target()->set_ref(page_ref(link.dest_page_no));
    } else {
      picture->set_hyperlink(link.uri);
    }
  }
}

void put_links_on_page(const PdfCatalog& catalog, Page page) {
  const auto found = catalog.pages.find(page.page_no);
  const PdfPageCatalog inspected =
      found != catalog.pages.end() ? found->second : PdfPageCatalog{};
  const docv1::Size measured =
      known_size(inspected.size.value_or(docv1::Size::default_instance()), page.size);
  page.size = known_size(page.size, measured);
  LinkSpans spans;
  std::optional<PageWords> read;
  std::optional<PageTexts> texts;
  for (const PdfHyperlinkRegion& link : catalog.hyperlinks) {
    if (link.page_no != page.page_no || (link.uri.empty() && link.dest_page_no <= 0)) continue;
    if (!link.words.has_value()) {
      put_by_place(link, share_of_page(link.bbox, measured), page, &spans);
      continue;
    }
    if (inspected.texts == nullptr || link.words->text >= inspected.texts->size()) continue;
    if (!texts.has_value()) {
      read = inspector_words(*inspected.texts, measured);
      texts.emplace(page);
    }
    texts->link(&*read, link, &spans);
  }
  if (texts.has_value()) texts->repeat_in_grids();
}

// Appends the links of one of the inspector's texts, which is number `text`
// of page `page_no`.
void append_text_links(const docv1::TextItemBase& base, int page_no, size_t text,
                       std::vector<PdfHyperlinkRegion>* links) {
  const auto add = [&](const std::string& uri, int dest_page_no, size_t start, size_t end) {
    if (start >= end) return;
    PdfHyperlinkRegion link;
    link.page_no = page_no;
    link.words = PdfLinkWords{text, start, end};
    link.uri = uri;
    link.dest_page_no = dest_page_no;
    links->push_back(std::move(link));
  };
  bool in_spans = false;
  for (const docv1::InlineSpan& span : base.spans()) {
    const int page = span.has_target() ? page_of(span.target()) : 0;
    if (!span.has_range() || (!span.has_hyperlink() && page == 0)) continue;
    in_spans = true;
    add(span.hyperlink(), page, static_cast<size_t>(std::max(span.range().start(), 0)),
        static_cast<size_t>(std::max(span.range().end(), 0)));
  }
  if (!in_spans && base.has_hyperlink()) add(base.hyperlink(), 0, 0, base.text().size());
}

}  // namespace

void read_links(const docv1::Document& inspector, PdfCatalog* catalog) {
  std::vector<PdfHyperlinkRegion>& links = catalog->hyperlinks;
  // The texts of each page. One without a box is not on its page, and neither
  // is a link in it.
  std::map<int, std::vector<const docv1::BaseTextItem*>> pages;
  for (const docv1::BaseTextItem& item : inspector.texts()) {
    const Provenance& prov = provenance_of(item);
    if (!prov.empty() && prov[0].has_bbox()) pages[prov[0].page_no()].push_back(&item);
  }
  for (const auto& [page_no, items] : pages) {
    const size_t links_before = links.size();
    for (size_t number = 0; number < items.size(); ++number) {
      const docv1::TextItemBase* base = text_base_of(*items[number]);
      if (base != nullptr) append_text_links(*base, page_no, number, &links);
    }
    if (links.size() == links_before) continue;
    std::vector<PdfPageText> texts;
    texts.reserve(items.size());
    for (const docv1::BaseTextItem* item : items) {
      texts.push_back({text_of(*item), provenance_of(*item)[0].bbox()});
    }
    PdfPageCatalog& page = catalog->pages[page_no];
    page.page_no = page_no;
    page.texts = std::make_shared<const std::vector<PdfPageText>>(std::move(texts));
  }
  for (const docv1::PictureItem& picture : inspector.pictures()) {
    const int page = picture.has_target() ? page_of(picture.target()) : 0;
    if (!picture.has_hyperlink() && page == 0) continue;
    for (const docv1::ProvenanceItem& prov : picture.prov()) {
      if (!prov.has_bbox()) continue;
      PdfHyperlinkRegion link;
      link.page_no = prov.page_no();
      link.bbox = prov.bbox();
      link.uri = picture.hyperlink();
      link.dest_page_no = page;
      links.push_back(std::move(link));
    }
  }
}

void put_links(const PdfCatalog& catalog, docv1::Document* document) {
  if (catalog.hyperlinks.empty()) return;
  std::map<int, Page> linked;
  for (const PdfHyperlinkRegion& link : catalog.hyperlinks) {
    linked[link.page_no].page_no = link.page_no;
  }
  // An item stands once on each page it has a place on.
  const auto sort_in = [&linked](auto* item, const Provenance& prov, auto Page::* kind) {
    for (const docv1::ProvenanceItem& place : prov) {
      const auto page = linked.find(place.page_no());
      if (page == linked.end()) continue;
      auto& items = page->second.*kind;
      if (items.empty() || items.back() != item) items.push_back(item);
    }
  };
  for (docv1::BaseTextItem& item : *document->mutable_texts()) {
    sort_in(&item, provenance_of(item), &Page::texts);
  }
  for (docv1::TableItem& table : *document->mutable_tables()) {
    sort_in(&table, table.prov(), &Page::tables);
  }
  for (docv1::PictureItem& picture : *document->mutable_pictures()) {
    sort_in(&picture, picture.prov(), &Page::pictures);
  }
  for (auto& [page_no, page] : linked) {
    if (const auto found = document->pages().find(page_no); found != document->pages().end()) {
      page.size = found->second.size();
    }
    put_links_on_page(catalog, std::move(page));
  }
}

void put_links(const PdfCatalog& catalog, parsev1::PageData* data) {
  Page page;
  page.page_no = data->page_number();
  page.size = data->page_meta().size();
  for (docv1::BaseTextItem& item : *data->mutable_texts()) page.texts.push_back(&item);
  for (docv1::TableItem& table : *data->mutable_tables()) page.tables.push_back(&table);
  for (docv1::PictureItem& picture : *data->mutable_pictures()) page.pictures.push_back(&picture);
  put_links_on_page(catalog, std::move(page));
}

}  // namespace grparse
