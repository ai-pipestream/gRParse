#include "grparse/track_validation.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>

#include "grparse/collector_coordinator.h"

namespace grparse {
namespace {

namespace docv1 = ai::pipestream::document::v1;

struct MediaMimeSpec {
  docv1::MediaMimeType tag;
  std::string_view short_name;
  std::string_view mime;
  bool is_audio;
};

constexpr std::array<MediaMimeSpec, 18> kMediaMimeSpecs = {{
    {docv1::MEDIA_MIME_TYPE_MP3, "mp3", "audio/mpeg", true},
    {docv1::MEDIA_MIME_TYPE_M4A, "m4a", "audio/mp4", true},
    {docv1::MEDIA_MIME_TYPE_AAC, "aac", "audio/aac", true},
    {docv1::MEDIA_MIME_TYPE_OGG, "ogg", "audio/ogg", true},
    {docv1::MEDIA_MIME_TYPE_WAV, "wav", "audio/wav", true},
    {docv1::MEDIA_MIME_TYPE_FLAC, "flac", "audio/flac", true},
    {docv1::MEDIA_MIME_TYPE_WMA, "wma", "audio/x-ms-wma", true},
    {docv1::MEDIA_MIME_TYPE_AIFF, "aiff", "audio/x-aiff", true},
    {docv1::MEDIA_MIME_TYPE_MP4, "mp4", "video/mp4", false},
    {docv1::MEDIA_MIME_TYPE_WEBM, "webm", "video/webm", false},
    {docv1::MEDIA_MIME_TYPE_MKV, "mkv", "video/x-matroska", false},
    {docv1::MEDIA_MIME_TYPE_MOV, "mov", "video/quicktime", false},
    {docv1::MEDIA_MIME_TYPE_M4V, "m4v", "video/x-m4v", false},
    {docv1::MEDIA_MIME_TYPE_WMV, "wmv", "video/x-ms-wmv", false},
    {docv1::MEDIA_MIME_TYPE_ASF, "asf", "video/x-ms-asf", false},
    {docv1::MEDIA_MIME_TYPE_AVI, "avi", "video/x-msvideo", false},
    {docv1::MEDIA_MIME_TYPE_MPG, "mpg", "video/mpeg", false},
    {docv1::MEDIA_MIME_TYPE_FLV, "flv", "video/x-flv", false},
}};

const MediaMimeSpec* find_spec(docv1::MediaMimeType mimetype) {
  for (const auto& spec : kMediaMimeSpecs) {
    if (spec.tag == mimetype) return &spec;
  }
  return nullptr;
}

std::string ascii_lower(std::string_view text) {
  std::string out(text);
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

std::optional<std::string> media_ref_error(const docv1::MediaRef& ref, const std::string& path,
                                           std::optional<bool> expect_audio) {
  const MediaMimeSpec* spec = find_spec(ref.mimetype());
  if (spec == nullptr) {
    return path + ".mimetype (" + std::to_string(static_cast<int>(ref.mimetype())) +
           ") is not a known MediaMimeType";
  }
  if (expect_audio.has_value()) {
    if (*expect_audio && !spec->is_audio) {
      return path + ".mimetype (" + std::string(spec->mime) + ") is not an audio media type";
    }
    if (!*expect_audio && spec->is_audio) {
      return path + ".mimetype (" + std::string(spec->mime) + ") is not a video media type";
    }
  }
  if (ref.uri_case() == docv1::MediaRef::URI_NOT_SET) {
    return path + ".uri must set url or file_path";
  }
  if (ref.has_url()) {
    if (ref.url().empty()) return path + ".url must not be empty";
    const std::string lower = ascii_lower(ref.url());
    if (lower.starts_with("data:")) {
      return path + ".url must not use data: URI";
    }
  } else if (ref.file_path().empty()) {
    return path + ".file_path must not be empty";
  } else if (ascii_lower(ref.file_path()).starts_with("data:")) {
    return path + ".file_path must not use data: URI";
  }
  return std::nullopt;
}

std::optional<std::string> track_source_error(const docv1::TrackSource& source,
                                              const std::string& path) {
  // Schema 1.13: a cue has both times or neither (an untimed cue). Presence
  // is tracked, so an unset time is absent and a set 0 is the origin.
  if (source.has_start_time() != source.has_end_time()) {
    return path + " must have both start_time and end_time, or neither";
  }
  if (!source.has_start_time()) return std::nullopt;
  if (!std::isfinite(source.start_time())) {
    return path + ".start_time must be finite";
  }
  if (!std::isfinite(source.end_time())) {
    return path + ".end_time must be finite";
  }
  if (source.end_time() < source.start_time()) {
    return path + ".end_time (" + std::to_string(source.end_time()) +
           ") must be >= start_time (" + std::to_string(source.start_time()) + ")";
  }
  return std::nullopt;
}

std::optional<std::string> track_item_error(const docv1::TrackItem& item,
                                            const std::string& path) {
  if (item.label() != docv1::DOC_ITEM_LABEL_UNSPECIFIED &&
      item.label() != docv1::DOC_ITEM_LABEL_TRACK) {
    return path + ".label must be DOC_ITEM_LABEL_TRACK";
  }
  if (item.has_audio()) {
    if (auto err = media_ref_error(item.audio(), path + ".audio", true)) return err;
  }
  if (item.has_video()) {
    if (auto err = media_ref_error(item.video(), path + ".video", false)) return err;
  }
  return std::nullopt;
}

std::optional<std::string> walk(const google::protobuf::Message& message, const std::string& path) {
  if (const auto* track_src = dynamic_cast<const docv1::TrackSource*>(&message)) {
    return track_source_error(*track_src, path);
  }
  if (const auto* media_ref = dynamic_cast<const docv1::MediaRef*>(&message)) {
    return media_ref_error(*media_ref, path, std::nullopt);
  }
  if (const auto* track_item = dynamic_cast<const docv1::TrackItem*>(&message)) {
    if (auto err = track_item_error(*track_item, path)) return err;
  }
  const google::protobuf::Reflection* reflection = message.GetReflection();
  std::vector<const google::protobuf::FieldDescriptor*> fields;
  reflection->ListFields(message, &fields);
  for (const auto* field : fields) {
    if (field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) continue;
    const std::string field_path =
        path.empty() ? std::string(field->name()) : path + "." + std::string(field->name());
    if (field->is_map()) {
      const int size = reflection->FieldSize(message, field);
      const auto* value_field = field->message_type()->map_value();
      if (value_field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) continue;
      for (int index = 0; index < size; ++index) {
        const auto& entry = reflection->GetRepeatedMessage(message, field, index);
        const auto& value = entry.GetReflection()->GetMessage(entry, value_field);
        if (auto error = walk(value, field_path + "[" + std::to_string(index) + "]")) {
          return error;
        }
      }
    } else if (field->is_repeated()) {
      const int size = reflection->FieldSize(message, field);
      for (int index = 0; index < size; ++index) {
        if (auto error = walk(reflection->GetRepeatedMessage(message, field, index),
                              field_path + "[" + std::to_string(index) + "]")) {
          return error;
        }
      }
    } else if (auto error = walk(reflection->GetMessage(message, field), field_path)) {
      return error;
    }
  }
  return std::nullopt;
}

}  // namespace

std::optional<std::string_view> media_mimetype_string(docv1::MediaMimeType mimetype) {
  const MediaMimeSpec* spec = find_spec(mimetype);
  return spec != nullptr ? std::optional<std::string_view>(spec->mime) : std::nullopt;
}

std::optional<docv1::MediaMimeType> parse_media_mimetype(std::string_view value) {
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
    value.remove_prefix(1);
  }
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
    value.remove_suffix(1);
  }
  const std::string lower = ascii_lower(value);
  for (const auto& spec : kMediaMimeSpecs) {
    if (lower == spec.mime || lower == spec.short_name) return spec.tag;
  }
  // IANA registers video/matroska; video/x-matroska remains the canonical
  // string MEDIA_MIME_TYPE_MKV renders and the extension table emits.
  if (lower == "video/matroska") return docv1::MEDIA_MIME_TYPE_MKV;
  return std::nullopt;
}

bool is_audio_media_mimetype(docv1::MediaMimeType mimetype) {
  const MediaMimeSpec* spec = find_spec(mimetype);
  return spec != nullptr && spec->is_audio;
}

bool is_video_media_mimetype(docv1::MediaMimeType mimetype) {
  const MediaMimeSpec* spec = find_spec(mimetype);
  return spec != nullptr && !spec->is_audio;
}

std::optional<std::string> track_validation_error(const docv1::Document& document) {
  return walk(document, std::string());
}

bool reject_invalid_tracks(CollectorOutcome* outcome) {
  if (outcome == nullptr || !outcome->success) return false;
  auto error = track_validation_error(outcome->document);
  if (!error.has_value()) return false;
  outcome->success = false;
  outcome->code = grpc::StatusCode::INVALID_ARGUMENT;
  outcome->error = "collector returned an invalid track: " + std::move(*error);
  return true;
}

}  // namespace grparse
