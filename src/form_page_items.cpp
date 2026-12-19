#include "form_page_items.h"

#include <utility>

#include "grparse/document_geometry.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;

}  // namespace

std::map<int, PageItems> items_by_page(const docv1::Document& document,
                                       const std::set<int>& pages) {
  std::map<int, PageItems> found;
  for (const int page : pages) {
    PageItems items;
    items.page_ = page;
    items.added_from_ = document.texts_size();
    found.emplace(page, std::move(items));
  }
  // Lists `index` once on each page `prov` names.
  const auto list = [&found](const auto& prov, int index, std::vector<int> PageItems::*items,
                             bool text) {
    for (const docv1::ProvenanceItem& entry : prov) {
      const auto page = found.find(entry.page_no());
      if (page == found.end()) continue;
      std::vector<int>& listed = page->second.*items;
      if (listed.empty() || listed.back() != index) listed.push_back(index);
      if (text) ++page->second.pieces_;
    }
  };
  for (int index = 0; index < document.texts_size(); ++index) {
    const docv1::BaseTextItem& item = document.texts(index);
    if (item.item_case() == docv1::BaseTextItem::kCode) {
      list(item.code().prov(), index, &PageItems::texts_, true);
    } else if (const docv1::TextItemBase* base = text_base_of(item); base != nullptr) {
      list(base->prov(), index, &PageItems::texts_, true);
    }
  }
  for (int index = 0; index < document.tables_size(); ++index) {
    list(document.tables(index).prov(), index, &PageItems::tables_, false);
  }
  for (int index = 0; index < document.pictures_size(); ++index) {
    list(document.pictures(index).prov(), index, &PageItems::pictures_, false);
  }
  return found;
}

PageItems::PageItems(const docv1::Document& document, int page)
    : PageItems(std::move(items_by_page(document, {page}).at(page))) {}

std::vector<int> PageItems::texts(const docv1::Document& document) const {
  std::vector<int> all = texts_;
  for (int index = added_from_; index < document.texts_size(); ++index) all.push_back(index);
  return all;
}

void PageItems::begin(const docv1::Document& document) { added_from_ = document.texts_size(); }

}  // namespace grparse::pdf_form
