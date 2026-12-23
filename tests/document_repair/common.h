#pragma once

// The documents the repair cases are made of.

#include <stdexcept>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "support/check.h"

namespace document_repair_test {

namespace docv1 = ai::pipestream::document::v1;

using grparse_test::require;

inline docv1::Document base_document() {
  docv1::Document document;
  document.set_name("repair.pdf");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  document.mutable_furniture()->set_self_ref("#/furniture");
  document.mutable_furniture()->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
  return document;
}

inline void add_pages(docv1::Document* document, int count, double height = 1000.0,
               double width = 800.0) {
  for (int page = 1; page <= count; ++page) {
    auto& item = (*document->mutable_pages())[page];
    item.set_page_no(page);
    item.mutable_size()->set_width(width);
    item.mutable_size()->set_height(height);
  }
}

inline void place(docv1::TextItemBase* base, int page, double top, double bottom) {
  auto* prov = base->add_prov();
  prov->set_page_no(page);
  auto* box = prov->mutable_bbox();
  box->set_l(60.0);
  box->set_t(top);
  box->set_r(740.0);
  box->set_b(bottom);
  box->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
}

// A body-level TextItem with the given label, placed on a page.
inline std::string add_prose(docv1::Document* document, const std::string& text, int page, double top,
                      double bottom, docv1::DocItemLabel label = docv1::DOC_ITEM_LABEL_TEXT) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* base = document->add_texts()->mutable_text()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(label);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(text);
  place(base, page, top, bottom);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

inline std::string add_section_header(docv1::Document* document, const std::string& text, int page,
                               double top, double bottom) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* item = document->add_texts()->mutable_section_header();
  item->set_level(1);
  auto* base = item->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_SECTION_HEADER);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_text(text);
  place(base, page, top, bottom);
  document->mutable_body()->add_children()->set_ref(ref);
  return ref;
}

inline const docv1::TextItemBase& base_at(const docv1::Document& document, const std::string& ref) {
  const int index = std::stoi(ref.substr(std::string("#/texts/").size()));
  require(index < document.texts_size(), "reference " + ref + " names an arena slot");
  const auto& item = document.texts(index);
  switch (item.item_case()) {
    case docv1::BaseTextItem::kText: return item.text().base();
    case docv1::BaseTextItem::kSectionHeader: return item.section_header().base();
    case docv1::BaseTextItem::kListItem: return item.list_item().base();
    default: throw std::runtime_error("unexpected item kind at " + ref);
  }
}

inline std::vector<std::string> refs_of(const docv1::GroupItem& group) {
  std::vector<std::string> refs;
  for (const auto& child : group.children()) refs.push_back(child.ref());
  return refs;
}

// Every reference the body and furniture trees hold names an arena item
// whose self_ref agrees with it.
inline void require_tree_resolves(const docv1::Document& document) {
  for (const auto* group : {&document.body(), &document.furniture()}) {
    for (const auto& child : group->children()) {
      if (!child.ref().starts_with("#/texts/")) continue;
      require(base_at(document, child.ref()).self_ref() == child.ref(),
              "tree reference " + child.ref() + " resolves to an item that agrees");
    }
  }
}

bool same(const docv1::Document& left, const docv1::Document& right);

// A five-page report with a running header on four pages and a body
// paragraph on every page.
inline docv1::Document report_with_running_header() {
  docv1::Document document = base_document();
  add_pages(&document, 5);
  for (int page = 1; page <= 5; ++page) {
    if (page <= 4) add_prose(&document, "ACME Quarterly Report", page, 20.0, 40.0);
    add_prose(&document, "Body paragraph " + std::to_string(page) + ".", page, 300.0, 320.0);
  }
  return document;
}

}  // namespace document_repair_test

