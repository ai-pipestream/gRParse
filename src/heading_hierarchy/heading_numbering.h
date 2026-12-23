#pragma once

// The numbering a request's own keyword lexicon and scheme names read off a
// heading; without one, the built-in schemes of heading_hierarchy.h.

#include <optional>
#include <string_view>

#include "grparse/heading_hierarchy.h"
#include "../heading_numbering_lexicon.h"

namespace grparse::headings {

std::optional<int> custom_heading_depth(std::string_view text, const HeadingOptions& options,
                                        const HeadingNumberingLexicon& lexicon);

bool uses_custom_lexicon(const HeadingOptions& options);

}  // namespace grparse::headings
