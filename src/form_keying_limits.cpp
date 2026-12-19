#include "form_keying_limits.h"

#include <algorithm>
#include <format>
#include <utility>

#include "form_keying/assign.h"
#include "form_keying/plan.h"
#include "form_keying_fold.h"
#include "form_keying_page.h"
#include "grparse/document_geometry.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace fk = form_keying;

void count_words(const auto& prov, std::map<int, size_t>* words) {
  for (const auto& entry : prov) ++(*words)[entry.page_no()];
}

size_t segments(const PdfPageWidgets& page) {
  size_t count = 0;
  for (const auto& shape : page.shapes) count += static_cast<size_t>(shape.segments_size());
  return count;
}

}  // namespace

DocumentSize measure(const docv1::Document& document,
                     const std::vector<const PdfPageWidgets*>& pages) {
  DocumentSize size;
  size.items = static_cast<size_t>(document.texts_size() + document.tables_size() +
                                   document.pictures_size() + document.body().children_size());
  for (const PdfPageWidgets* page : pages) size.items += page->fields.size();
  for (const auto& item : document.texts()) {
    if (item.item_case() == docv1::BaseTextItem::kCode) {
      count_words(item.code().prov(), &size.words);
    } else if (const auto* base = text_base_of(item); base != nullptr) {
      count_words(base->prov(), &size.words);
    }
  }
  return size;
}

std::optional<std::string> past_page_limit(const PdfPageWidgets& page, const DocumentSize& size) {
  const size_t widgets = page.fields.size();
  const auto found = size.words.find(page.page_number);
  const size_t words =
      std::max(page.text_cells.size(), found == size.words.end() ? size_t{0} : found->second);
  if (widgets > kMaxPageWidgets || words > kMaxPageWords ||
      widgets * words > kMaxPageWidgetWords) {
    return std::format("{} widgets x {} words exceed the page limit", widgets, words);
  }
  if (const size_t painted = segments(page); painted > kMaxPageSegments) {
    return std::format("{} painted segments exceed the page limit", painted);
  }
  return std::nullopt;
}

std::optional<std::string> past_document_limit(const std::vector<const PdfPageWidgets*>& pages,
                                               const DocumentSize& size) {
  if (pages.size() * size.items <= kMaxDocumentWork) return std::nullopt;
  return std::format("{} pages with widgets x {} document items exceed the document limit",
                     pages.size(), size.items);
}

void fold_unread_pages(const std::vector<const PdfPageWidgets*>& pages, const std::string& engine,
                       docv1::Document* document) {
  if (pages.empty()) return;
  const PageOrigins origins = page_origins(*document);
  // Where each page's region goes: after the last body child whose running
  // page is that page or an earlier one, as the fold places the fields of a
  // page without blocks.
  const std::vector<int> running = running_pages(*document);
  std::vector<std::pair<int, size_t>> after;
  after.reserve(running.size());
  for (size_t index = 0; index < running.size(); ++index) {
    after.emplace_back(running[index], index + 1);
  }
  std::ranges::sort(after);
  for (size_t at = 1; at < after.size(); ++at) {
    after[at].second = std::max(after[at].second, after[at - 1].second);
  }
  std::vector<std::pair<size_t, std::string>> inserts;
  for (const PdfPageWidgets* page : pages) {
    const PageSpace space =
        page_space(*document, page->page_number, page->page_info, origins);
    const KeyingPage read = read_keying_widgets(space, *page);
    const fk::Assignment assignment = fk::abstained(read.widgets, "skipped");
    const fk::Plan plan = fk::plan(assignment, read.regions);
    const auto last = std::ranges::upper_bound(after, page->page_number, {},
                                               &std::pair<int, size_t>::first);
    inserts.emplace_back(last == after.begin() ? 0 : std::prev(last)->second,
                         add_unread_region({*page, read, assignment, plan, engine, document}));
  }
  std::ranges::stable_sort(inserts, {}, &std::pair<size_t, std::string>::first);
  google::protobuf::RepeatedPtrField<docv1::RefItem> children;
  const auto& existing = document->body().children();
  size_t next = 0;
  for (int index = 0; index <= existing.size(); ++index) {
    while (next < inserts.size() && inserts[next].first == static_cast<size_t>(index)) {
      children.Add()->set_ref(inserts[next].second);
      ++next;
    }
    if (index < existing.size()) *children.Add() = existing.Get(index);
  }
  *document->mutable_body()->mutable_children() = std::move(children);
}

}  // namespace grparse::pdf_form
