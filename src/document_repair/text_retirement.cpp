// Taking absorbed text items out of the document: their children adopted,
// their references removed or followed, the arena renumbered.

#include "grparse/document_repair.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>

#include <google/protobuf/repeated_ptr_field.h>

#include "grparse/document_geometry.h"
#include "grparse/document_merge.h"
#include "repair_items.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;

using namespace repair;

namespace {

std::string texts_ref(int index) { return std::string(kTextsPrefix) + std::to_string(index); }

std::string self_ref_of(const docv1::BaseTextItem& item, int index) {
  if (item.item_case() == docv1::BaseTextItem::kCode) {
    return item.code().self_ref().empty() ? texts_ref(index) : item.code().self_ref();
  }
  const auto* base = base_of(item);
  if (base == nullptr || base->self_ref().empty()) return texts_ref(index);
  return base->self_ref();
}

template <typename Node>
void prune_children(Node* node, const std::set<std::string>& retired) {
  auto* children = node->mutable_children();
  children->erase(std::remove_if(children->begin(), children->end(),
                                 [&retired](const docv1::RefItem& child) {
                                   return retired.contains(child.ref());
                                 }),
                  children->end());
}

// The children list of a text item, whichever arm carries it.
google::protobuf::RepeatedPtrField<docv1::RefItem>* text_children(docv1::BaseTextItem* item) {
  if (item->item_case() == docv1::BaseTextItem::kCode) {
    return item->mutable_code()->mutable_children();
  }
  docv1::TextItemBase* base = mutable_text_base_of(item);
  return base == nullptr ? nullptr : base->mutable_children();
}

// The groups and the roots drop a retired reference wherever it sits, as
// they always did. An item arena node (a table, a picture, a text) drops
// it only where it is the retired item's own parent: a caption a table
// lists is gone with the caption, while any other reference an item holds
// follows the retired item to its survivor like every reference does.
template <typename Node>
void prune_if_parent(Node* node, const std::set<std::string>& parents,
                     const std::set<std::string>& retired) {
  if (parents.contains(node->self_ref())) prune_children(node, retired);
}

void prune_retired(docv1::Document* document, const std::set<std::string>& retired,
                   const std::set<std::string>& parents) {
  prune_children(document->mutable_body(), retired);
  prune_children(document->mutable_furniture(), retired);
  for (auto& item : *document->mutable_groups()) prune_children(&item, retired);
  for (auto& item : *document->mutable_texts()) {
    if (item.item_case() == docv1::BaseTextItem::kCode) {
      prune_if_parent(item.mutable_code(), parents, retired);
    } else if (docv1::TextItemBase* base = mutable_text_base_of(&item); base != nullptr) {
      prune_if_parent(base, parents, retired);
    }
  }
  for (auto& item : *document->mutable_pictures()) prune_if_parent(&item, parents, retired);
  for (auto& item : *document->mutable_tables()) prune_if_parent(&item, parents, retired);
  for (auto& item : *document->mutable_key_value_items()) prune_if_parent(&item, parents, retired);
  for (auto& item : *document->mutable_form_items()) prune_if_parent(&item, parents, retired);
  for (auto& item : *document->mutable_field_regions()) prune_if_parent(&item, parents, retired);
  for (auto& item : *document->mutable_field_items()) prune_if_parent(&item, parents, retired);
}

// A retired item's own children move to the item that absorbed it: the
// renumbering below points their parent links at the survivor, so the
// survivor must list them or they would be orphans.
void adopt_children(docv1::Document* document,
                    const std::map<std::string, std::string>& absorbed_by) {
  std::map<std::string, int> position;
  for (int index = 0; index < document->texts_size(); ++index) {
    position.emplace(self_ref_of(document->texts(index), index), index);
  }
  for (const auto& [ref, absorber] : absorbed_by) {
    std::string survivor = absorber;
    for (int hops = 0; absorbed_by.contains(survivor) && hops < document->texts_size(); ++hops) {
      survivor = absorbed_by.at(survivor);
    }
    const auto from = position.find(ref);
    const auto to = position.find(survivor);
    if (from == position.end() || to == position.end() || from->second == to->second) continue;
    auto* moving = text_children(document->mutable_texts(from->second));
    auto* adopting = text_children(document->mutable_texts(to->second));
    if (moving == nullptr || adopting == nullptr) continue;
    for (const docv1::RefItem& child : *moving) {
      const bool listed = std::ranges::any_of(
          *adopting, [&child](const docv1::RefItem& have) { return have.ref() == child.ref(); });
      if (!listed) *adopting->Add() = child;
    }
    moving->Clear();
  }
}

}  // namespace

void retire_text_items(docv1::Document* document,
                       const std::map<std::string, std::string>& absorbed_by) {
  std::set<std::string> retired;
  for (const auto& [ref, _] : absorbed_by) retired.insert(ref);
  std::set<std::string> parents;
  for (int index = 0; index < document->texts_size(); ++index) {
    const docv1::BaseTextItem& item = document->texts(index);
    if (!retired.contains(self_ref_of(item, index))) continue;
    const docv1::RefItem* parent = nullptr;
    if (item.item_case() == docv1::BaseTextItem::kCode) {
      if (item.code().has_parent()) parent = &item.code().parent();
    } else if (const auto* base = base_of(item); base != nullptr && base->has_parent()) {
      parent = &base->parent();
    }
    if (parent != nullptr) parents.insert(parent->ref());
  }
  adopt_children(document, absorbed_by);
  std::map<std::string, std::string> renumbering;
  google::protobuf::RepeatedPtrField<docv1::BaseTextItem> kept;
  int next = 0;
  for (int index = 0; index < document->texts_size(); ++index) {
    auto* item = document->mutable_texts(index);
    const std::string old_ref = self_ref_of(*item, index);
    if (retired.contains(old_ref)) continue;
    const std::string new_ref = texts_ref(next++);
    if (old_ref != new_ref) renumbering[old_ref] = new_ref;
    *kept.Add() = std::move(*item);
  }
  document->mutable_texts()->Swap(&kept);
  for (const auto& [ref, survivor] : absorbed_by) {
    const auto renamed = renumbering.find(survivor);
    renumbering[ref] = renamed == renumbering.end() ? survivor : renamed->second;
  }
  prune_retired(document, retired, parents);
  // The rewrite walks the whole Document by reflection, not the tree, so
  // orphans (items no parent lists), graph cells' item_refs, captions,
  // anchors and span targets are renumbered as well; a reference into a
  // retired item follows it to its survivor. docling-core's delete_items
  // only walked the body tree until #810, and clears a graph cell whose
  // item is deleted; here the item's content lives on in the survivor, so
  // the cell follows it.
  if (!renumbering.empty()) rewrite_references(renumbering, document);
}

}  // namespace grparse
