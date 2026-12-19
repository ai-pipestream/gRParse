#include "document_tree_edit.h"

#include <charconv>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "grparse/document_geometry.h"
#include "grparse/document_merge.h"

namespace grparse {
namespace {

namespace docv1 = ai::pipestream::document::v1;
using RefList = google::protobuf::RepeatedPtrField<docv1::RefItem>;

constexpr std::string_view kTexts = "#/texts/";

// The index a reference names in the arena `prefix` ("#/texts/"), when it
// names one of its `size` items.
std::optional<int> index_in(std::string_view ref, std::string_view prefix, int size) {
  if (!ref.starts_with(prefix)) return std::nullopt;
  const std::string_view digits = ref.substr(prefix.size());
  int index = 0;
  const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), index);
  if (error != std::errc() || end != digits.data() + digits.size() || index < 0 ||
      index >= size) {
    return std::nullopt;
  }
  return index;
}

// What every tree node has: a child list and, below the roots, a parent.
struct Node {
  RefList* children = nullptr;
  docv1::RefItem* parent = nullptr;
};

template <typename Item>
Node node_of(Item* item) {
  return {item->mutable_children(), item->mutable_parent()};
}

Node find_node(docv1::Document* document, std::string_view ref) {
  if (ref == "#/body") return {document->mutable_body()->mutable_children(), nullptr};
  if (ref == "#/furniture") return {document->mutable_furniture()->mutable_children(), nullptr};
  if (const auto at = index_in(ref, kTexts, document->texts_size())) {
    docv1::BaseTextItem* item = document->mutable_texts(*at);
    if (item->item_case() == docv1::BaseTextItem::kCode) return node_of(item->mutable_code());
    docv1::TextItemBase* base = mutable_text_base_of(item);
    return base == nullptr ? Node{} : node_of(base);
  }
  if (const auto at = index_in(ref, "#/groups/", document->groups_size())) {
    return node_of(document->mutable_groups(*at));
  }
  if (const auto at = index_in(ref, "#/tables/", document->tables_size())) {
    return node_of(document->mutable_tables(*at));
  }
  if (const auto at = index_in(ref, "#/pictures/", document->pictures_size())) {
    return node_of(document->mutable_pictures(*at));
  }
  if (const auto at = index_in(ref, "#/field_regions/", document->field_regions_size())) {
    return node_of(document->mutable_field_regions(*at));
  }
  if (const auto at = index_in(ref, "#/field_items/", document->field_items_size())) {
    return node_of(document->mutable_field_items(*at));
  }
  if (const auto at = index_in(ref, "#/key_value_items/", document->key_value_items_size())) {
    return node_of(document->mutable_key_value_items(*at));
  }
  if (const auto at = index_in(ref, "#/form_items/", document->form_items_size())) {
    return node_of(document->mutable_form_items(*at));
  }
  return {};
}

// Drops every entry of every repeated RefItem field under `message` that
// names one of `gone`: child lists, and the captions, footnotes and
// references a table or a picture keeps.
void drop_references(const std::set<std::string>& gone, google::protobuf::Message* message) {
  const google::protobuf::Reflection* reflection = message->GetReflection();
  std::vector<const google::protobuf::FieldDescriptor*> fields;
  reflection->ListFields(*message, &fields);
  for (const google::protobuf::FieldDescriptor* field : fields) {
    if (field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) continue;
    if (field->is_map()) {
      // Map values are reached through the entry messages.
      for (int i = 0; i < reflection->FieldSize(*message, field); ++i) {
        drop_references(gone, reflection->MutableRepeatedMessage(message, field, i));
      }
      continue;
    }
    if (!field->is_repeated()) {
      drop_references(gone, reflection->MutableMessage(message, field));
      continue;
    }
    if (field->message_type() == docv1::RefItem::descriptor()) {
      // Kept entries move forward in order; the dropped ones end up last.
      const int size = reflection->FieldSize(*message, field);
      int kept = 0;
      for (int i = 0; i < size; ++i) {
        const auto& entry =
            static_cast<const docv1::RefItem&>(reflection->GetRepeatedMessage(*message, field, i));
        if (gone.contains(entry.ref())) continue;
        if (kept != i) reflection->SwapElements(message, field, kept, i);
        ++kept;
      }
      for (int i = kept; i < size; ++i) reflection->RemoveLast(message, field);
      continue;
    }
    for (int i = 0; i < reflection->FieldSize(*message, field); ++i) {
      drop_references(gone, reflection->MutableRepeatedMessage(message, field, i));
    }
  }
}

}  // namespace

RefList* children_of(docv1::Document* document, std::string_view ref) {
  return find_node(document, ref).children;
}

docv1::RefItem* parent_of(docv1::Document* document, std::string_view ref) {
  return find_node(document, ref).parent;
}

bool replace_child(RefList* list, std::string_view from, std::string_view to) {
  if (list == nullptr) return false;
  for (docv1::RefItem& entry : *list) {
    if (entry.ref() == from) {
      entry.set_ref(std::string(to));
      return true;
    }
  }
  return false;
}

bool insert_after(RefList* list, std::string_view after, const std::vector<std::string>& refs) {
  if (list == nullptr) return false;
  const int size = list->size();
  int at = 0;
  while (at < size && list->Get(at).ref() != after) ++at;
  if (at == size) return false;
  const int added = static_cast<int>(refs.size());
  for (const std::string& ref : refs) list->Add()->set_ref(ref);
  // The entries after it move up, last one first.
  for (int from = size - 1; from > at; --from) list->SwapElements(from, from + added);
  // That left the new entries turned by the number that moved.
  for (int i = 0; i < added; ++i) list->Mutable(at + 1 + i)->set_ref(refs[static_cast<size_t>(i)]);
  return true;
}

std::string outermost_group(docv1::Document* document, std::string ref) {
  // A chain longer than there are groups goes round in a circle.
  for (int step = 0; step <= document->groups_size(); ++step) {
    const docv1::RefItem* parent = parent_of(document, ref);
    if (parent == nullptr || !parent->ref().starts_with("#/groups/")) return ref;
    ref = parent->ref();
  }
  return ref;
}

void remove_text_items(docv1::Document* document, const std::set<std::string>& refs) {
  std::set<std::string> gone;
  for (const std::string& ref : refs) {
    if (index_in(ref, kTexts, document->texts_size()).has_value()) gone.insert(ref);
  }
  if (gone.empty()) return;
  // Children of a removed item move up into its place, last item first so a
  // removed child of a removed item has already handed its own on.
  for (auto ref = gone.rbegin(); ref != gone.rend(); ++ref) {
    const Node node = find_node(document, *ref);
    if (node.children == nullptr || node.children->empty() || node.parent == nullptr) continue;
    const std::string parent_ref = node.parent->ref();
    RefList* siblings = children_of(document, parent_ref);
    if (siblings == nullptr) continue;
    RefList spliced;
    for (const docv1::RefItem& entry : *siblings) {
      if (entry.ref() != *ref) {
        *spliced.Add() = entry;
        continue;
      }
      for (const docv1::RefItem& child : *node.children) *spliced.Add() = child;
    }
    for (const docv1::RefItem& child : *node.children) {
      if (docv1::RefItem* link = parent_of(document, child.ref())) link->set_ref(parent_ref);
    }
    node.children->Clear();
    siblings->Swap(&spliced);
  }
  drop_references(gone, document);
  std::map<std::string, std::string> renumbering;
  google::protobuf::RepeatedPtrField<docv1::BaseTextItem> kept;
  int next = 0;
  for (int index = 0; index < document->texts_size(); ++index) {
    const std::string old_ref = std::string(kTexts) + std::to_string(index);
    if (gone.contains(old_ref)) continue;
    const std::string new_ref = std::string(kTexts) + std::to_string(next++);
    if (old_ref != new_ref) renumbering[old_ref] = new_ref;
    *kept.Add() = std::move(*document->mutable_texts(index));
  }
  document->mutable_texts()->Swap(&kept);
  if (!renumbering.empty()) rewrite_references(renumbering, document);
}

}  // namespace grparse
