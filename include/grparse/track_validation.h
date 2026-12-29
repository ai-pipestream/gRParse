#pragma once

// Schema 1.12 TrackItem, MediaRef, and TrackSource rules applied when a
// Document from a collector or DocLang <track> parse is accepted.

#include <optional>
#include <string>
#include <string_view>

#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse {

struct CollectorOutcome;

// Returns the MIME string (for example "audio/mpeg") for a closed MediaMimeType
// member, or nullopt for UNSPECIFIED / unknown values.
std::optional<std::string_view> media_mimetype_string(
    ai::pipestream::document::v1::MediaMimeType mimetype);

// Parses a MIME string (or short extension name such as "mp3") to the closed
// MediaMimeType enum, or nullopt when unsupported. video/matroska is accepted
// as an alias of MEDIA_MIME_TYPE_MKV; the canonical string stays
// video/x-matroska.
std::optional<ai::pipestream::document::v1::MediaMimeType> parse_media_mimetype(
    std::string_view value);

// True for audio/* members (MP3..AIFF); false otherwise.
bool is_audio_media_mimetype(ai::pipestream::document::v1::MediaMimeType mimetype);

// True for video/* members (MP4..FLV); false otherwise.
bool is_video_media_mimetype(ai::pipestream::document::v1::MediaMimeType mimetype);

// Returns the first validation error across TrackItem, MediaRef, and
// TrackSource messages in `document` as "<path>: <rule>", or nullopt when valid.
std::optional<std::string> track_validation_error(
    const ai::pipestream::document::v1::Document& document);

// Turns a successful CollectorOutcome carrying an invalid track, MediaRef, or
// TrackSource into an INVALID_ARGUMENT collector failure naming the rule.
bool reject_invalid_tracks(CollectorOutcome* outcome);

}  // namespace grparse
