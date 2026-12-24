// The lists of a text document: which items make one, and which of them stand
// under another.
#pragma once

#include <map>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse::office_fold {

// Where an item stands: its depth, from 0, and the number of its list, 0 when
// the worker does not say.
struct ListPlace {
  int level = 0;
  int list = 0;
};

// Wraps each run of list items in the body in LIST groups. An item deeper than
// the one before it starts a group under that item, and an item of another list
// starts a group beside it, as does one with the number of the item before. places holds the items by their reference.
void group_office_lists(const std::map<std::string, ListPlace>& places,
                        ai::pipestream::document::v1::Document* document);

}  // namespace grparse::office_fold
