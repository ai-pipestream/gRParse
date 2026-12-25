#pragma once

#include <cstddef>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse {

// Which of the `size` letters of a text have a link: those that a span with an
// address or a target is on.
std::vector<bool> linked_letters(
    const google::protobuf::RepeatedPtrField<ai::pipestream::document::v1::InlineSpan>& spans,
    size_t size);

}  // namespace grparse
