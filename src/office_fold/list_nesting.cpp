#include "grparse/office_fold/list_nesting.h"

#include <optional>
#include <vector>

#include "grparse/arena_ref.h"

namespace grparse::office_fold {

namespace docv1 = ai::pipestream::document::v1;

namespace {

// A group that items can still join.
struct OpenList {
  int group = 0;
  ListPlace place;
  // The number of its last item, as printed.
  std::string number = {};
};

// The list item with this reference, or null.
docv1::TextItemBase* list_item(const std::string& ref, docv1::Document* document) {
  const auto index = arena_index(ref, "#/texts/");
  if (!index.has_value() || *index >= document->texts_size()) return nullptr;
  docv1::BaseTextItem* text = document->mutable_texts(*index);
  return text->has_list_item() ? text->mutable_list_item()->mutable_base() : nullptr;
}

int add_list(const std::string& parent, docv1::Document* document) {
  const int index = document->groups_size();
  docv1::GroupItem* group = document->add_groups();
  group->set_self_ref("#/groups/" + std::to_string(index));
  group->mutable_parent()->set_ref(parent);
  group->set_content_layer(docv1::CONTENT_LAYER_BODY);
  group->set_label(docv1::GROUP_LABEL_LIST);
  group->set_name("list");
  return index;
}

}  // namespace

void group_office_lists(const std::map<std::string, ListPlace>& places, docv1::Document* document) {
  google::protobuf::RepeatedPtrField<docv1::RefItem> children;
  // The lists around the item before, the outermost first.
  std::vector<OpenList> open;
  for (const docv1::RefItem& child : document->body().children()) {
    docv1::TextItemBase* item = list_item(child.ref(), document);
    if (item == nullptr || item->parent().ref() != "#/body") {
      open.clear();
      *children.Add() = child;
      continue;
    }
    const auto known = places.find(child.ref());
    const ListPlace place = known == places.end() ? ListPlace{} : known->second;
    while (!open.empty() && open.back().place.level > place.level) open.pop_back();
    const docv1::ListItem& own = document->texts(*arena_index(child.ref(), "#/texts/")).list_item();
    const std::string number = own.enumerated() ? own.marker() : std::string();
    // The same number again is a list that starts anew.
    if (!open.empty() && open.back().place.level == place.level &&
        (open.back().place.list != place.list || (!number.empty() && open.back().number == number))) {
      open.pop_back();
    }
    if (open.empty()) {
      const int group = add_list("#/body", document);
      children.Add()->set_ref(document->groups(group).self_ref());
      open.push_back({group, place});
    } else if (open.back().place.level < place.level) {
      const auto& items = document->groups(open.back().group).children();
      docv1::TextItemBase* above = list_item(items[items.size() - 1].ref(), document);
      const int group = add_list(above->self_ref(), document);
      above->add_children()->set_ref(document->groups(group).self_ref());
      open.push_back({group, place});
    }
    open.back().number = number;
    docv1::GroupItem* group = document->mutable_groups(open.back().group);
    item->mutable_parent()->set_ref(group->self_ref());
    group->add_children()->set_ref(child.ref());
  }
  document->mutable_body()->mutable_children()->Swap(&children);
}

}  // namespace grparse::office_fold
