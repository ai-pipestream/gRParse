#pragma once

#include <filesystem>
#include <optional>
#include <string_view>

#include "ai/pipestream/parse/v1/parse_types.pb.h"

namespace grparse {

// Maps a resolved origin mimetype (and filename as a tie-breaker for
// ambiguous types like application/xml) onto the ConvertDocumentOptions
// InputFormat allowlist vocabulary. nullopt means the type is outside the
// InputFormat enum (or unknown), so a non-empty from_formats list rejects it.
std::optional<ai::pipestream::parse::v1::InputFormat> input_format_for(
    std::string_view mimetype, const std::filesystem::path& filename);

// input_format_for, then what only the bytes can tell: a MediaWiki export
// (an XML root, bare or gzipped, or a gzipped .wiki file) is
// INPUT_FORMAT_MEDIAWIKI whatever its name and type say otherwise
// (is_mediawiki_input). The InputFormat a request's document is held to:
// from_formats, and input_format_unparsed below.
std::optional<ai::pipestream::parse::v1::InputFormat> detect_input_format(
    std::string_view mimetype, const std::filesystem::path& filename, std::string_view bytes);

// True for the formats this server types but no collector reads
// (INPUT_FORMAT_CALENDAR, INPUT_FORMAT_MEDIAWIKI). A document detected as
// one is refused NOT_IMPLEMENTED on every surface before routing, so its
// bytes never reach a collector that would read them as something else.
bool input_format_unparsed(ai::pipestream::parse::v1::InputFormat format);

// True when from_formats is empty (Docling default: all formats) or when
// detected is one of the listed tags.
bool from_formats_allows(
    const google::protobuf::RepeatedField<int>& from_formats,
    ai::pipestream::parse::v1::InputFormat detected);

}  // namespace grparse
