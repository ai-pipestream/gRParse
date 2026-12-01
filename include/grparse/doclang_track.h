#pragma once

// Parses DocLang <track> XML markup into Schema 1.12 TrackItem and cue items.

#include <optional>
#include <string>
#include <string_view>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse {

// Parses `<doclang>...</doclang>` or standalone `<track>...</track>` XML markup
// into `out`, appending TrackItem entries to `out->tracks` and child cue items
// to `out->texts` and `out->pictures`. Returns nullopt on success, or an error
// description on malformed XML, invalid timestamps, or track validation failure.
std::optional<std::string> parse_doclang_tracks(
    std::string_view xml, ai::pipestream::document::v1::Document* out);

}  // namespace grparse
