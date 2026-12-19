#include "form_page_body.h"

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "document_tree_edit.h"
#include "grparse/document_geometry.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;

constexpr std::string_view kTexts = "#/texts/";
constexpr std::string_view kRegions = "#/field_regions/";

}  // namespace

PageBody::PageBody(docv1::Document* document, const std::set<int>& pages)
    : document_(document) {
  const std::vector<int> running = running_pages(*document);
  std::map<std::string, size_t> position;
  std::vector<Place> places;
  for (docv1::RefItem& child : *document->mutable_body()->mutable_children()) {
    position.emplace(child.ref(), places.size());
    all_.push_back({std::move(child), false});
    places.push_back(std::prev(all_.end()));
    last_of_[running[places.size() - 1]] = {places.size() - 1, places.back()};
  }
  document->mutable_body()->clear_children();
  // The last child of a page or any before it.
  const std::pair<size_t, Place>* last = nullptr;
  for (auto& [page, child] : last_of_) {
    if (last != nullptr && last->first > child.first) child = *last;
    last = &child;
  }

  std::map<int, std::set<size_t>> found;
  const auto list = [&](const std::string& ref, const auto& prov) {
    std::set<int> on;
    for (const docv1::ProvenanceItem& entry : prov) {
      if (pages.contains(entry.page_no())) on.insert(entry.page_no());
    }
    if (on.empty()) return;
    const std::string top = outermost_group(document, ref);
    const auto at = position.find(top);
    if (at == position.end()) return;
    for (const int page : on) found[page].insert(at->second);
  };
  for (int index = 0; index < document->texts_size(); ++index) {
    const docv1::BaseTextItem& item = document->texts(index);
    const std::string ref = std::string(kTexts) + std::to_string(index);
    if (item.item_case() == docv1::BaseTextItem::kCode) {
      list(ref, item.code().prov());
    } else if (const docv1::TextItemBase* base = text_base_of(item); base != nullptr) {
      list(ref, base->prov());
    }
  }
  for (int index = 0; index < document->tables_size(); ++index) {
    list("#/tables/" + std::to_string(index), document->tables(index).prov());
  }
  for (int index = 0; index < document->pictures_size(); ++index) {
    list("#/pictures/" + std::to_string(index), document->pictures(index).prov());
  }
  for (const auto& [page, positions] : found) {
    std::vector<Place>& here = on_page_[page];
    for (const size_t at : positions) here.push_back(places[at]);
  }
}

void PageBody::open(int page) {
  if (page == open_) return;
  close();
  open_ = page;
  for (const Place child : on_page_[page]) {
    *document_->mutable_body()->add_children() = child->item;
  }
}

void PageBody::insert(Place before, const std::vector<std::string>& refs) {
  for (const std::string& ref : refs) {
    Child child;
    child.item.set_ref(ref);
    child.added = true;
    all_.insert(before, std::move(child));
  }
}

PageBody::Place PageBody::after_page(int page) {
  const auto past = last_of_.upper_bound(page);
  Place place = past == last_of_.begin() ? all_.begin() : std::next(std::prev(past)->second.second);
  while (place != all_.end() && place->added) ++place;
  return place;
}

void PageBody::close() {
  if (open_ == 0) return;
  auto* children = document_->mutable_body()->mutable_children();
  std::set<std::string> now;
  for (const docv1::RefItem& child : *children) now.insert(child.ref());
  // The page's children by what they are called now: a paragraph that
  // became a field's key is under the field that took its place.
  std::map<std::string, Place> known;
  for (const Place child : on_page_[open_]) {
    if (!now.contains(child->item.ref())) {
      const docv1::RefItem* field = parent_of(document_, child->item.ref());
      if (field == nullptr || !now.contains(field->ref())) {
        throw std::logic_error("the fold of page " + std::to_string(open_) + " lost " +
                               child->item.ref() + " from the body");
      }
      child->item.set_ref(field->ref());
    }
    known.emplace(child->item.ref(), child);
  }
  // What the fold added stands between two of them, and other pages'
  // children may stand there too: a region of fields was put right before
  // the child after it, the rest of a block and the page's last region right
  // after the block.
  std::vector<std::string> rest;
  std::vector<std::string> regions;
  bool any = false;
  Place before = all_.end();
  const auto settle = [&](Place next) {
    insert(any ? std::next(before) : next, rest);
    insert(next, regions);
    rest.clear();
    regions.clear();
  };
  for (const docv1::RefItem& child : *children) {
    if (const auto found = known.find(child.ref()); found != known.end()) {
      settle(found->second);
      before = found->second;
      any = true;
    } else if (child.ref().starts_with(kRegions) &&
               !std::ranges::contains(last_regions_, child.ref())) {
      regions.push_back(child.ref());
    } else {
      rest.insert(rest.end(), regions.begin(), regions.end());
      regions.clear();
      rest.push_back(child.ref());
    }
  }
  // After the page's last child everything stands together.
  settle(any ? std::next(before) : after_page(open_));
  for (const std::string& region : last_regions_) {
    if (!now.contains(region)) insert(after_page(open_), {region});
  }
  last_regions_.clear();
  children->Clear();
  open_ = 0;
}

void PageBody::restore() {
  close();
  for (Child& child : all_) {
    *document_->mutable_body()->add_children() = std::move(child.item);
  }
  all_.clear();
  on_page_.clear();
  last_of_.clear();
}

}  // namespace grparse::pdf_form
