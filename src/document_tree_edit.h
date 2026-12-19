#pragma once

// Edits of a finished Document's tree that a pass needs after the merge:
// reach a node's child list by reference, swap one child for another, and
// take text items out of the document altogether.

#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse {

// The child list of the node `ref` names: a root, a group or an item of any
// arena. nullptr when it names none.
google::protobuf::RepeatedPtrField<ai::pipestream::document::v1::RefItem>* children_of(
    ai::pipestream::document::v1::Document* document, std::string_view ref);

// The parent link of the arena item `ref` names; nullptr for a root or a
// reference that names no item.
ai::pipestream::document::v1::RefItem* parent_of(
    ai::pipestream::document::v1::Document* document, std::string_view ref);

// Puts `to` where `list` first names `from`; false when it does not.
bool replace_child(
    google::protobuf::RepeatedPtrField<ai::pipestream::document::v1::RefItem>* list,
    std::string_view from, std::string_view to);

// Puts `refs` into a child list right after the entry that names `after`;
// false when there is no such entry.
bool insert_after(google::protobuf::RepeatedPtrField<ai::pipestream::document::v1::RefItem>* list,
                  std::string_view after, const std::vector<std::string>& refs);

// The outermost of the groups `ref` is in, one in the other; `ref` itself
// when it is in none.
std::string outermost_group(ai::pipestream::document::v1::Document* document, std::string ref);

// Takes the text items `refs` name ("#/texts/N") out of the document. Each
// one's own children take its place under its parent; every other list that
// named it (children, captions, footnotes, references) drops it; the items
// after it move up and every reference to them is renumbered
// (rewrite_references, so an open ReferenceRenameLog hears of it). A
// reference that names no text item is ignored.
void remove_text_items(ai::pipestream::document::v1::Document* document,
                       const std::set<std::string>& refs);

}  // namespace grparse
