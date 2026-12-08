// The WebVTT renderer behind render_vtt; semantics documented on the
// declaration in include/grparse/document_render.h.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "grparse/document_render.h"
#include "renderer_base.h"

namespace docv1 = ai::pipestream::document::v1;

namespace grparse {
namespace {

using namespace grparse::render;

// "HH:MM:SS.mmm" with two-digit fields (hours widen past 99). The caller
// passes milliseconds already rounded, so 999.6 ms has become the next
// second instead of a four-digit millisecond count.
std::string vtt_timestamp_ms(long long total_ms) {
  if (total_ms < 0) total_ms = 0;
  const long long hours = total_ms / 3600000;
  const long long minutes = (total_ms / 60000) % 60;
  const long long secs = (total_ms / 1000) % 60;
  const long long millis = total_ms % 1000;
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%02lld:%02lld:%02lld.%03lld", hours,
                minutes, secs, millis);
  return std::string(buffer);
}

// Cue timings in milliseconds. WebVTT requires the end to be strictly after
// the start. A zero-length or negative-length cue, or one whose ends round
// to the same millisecond, takes docling-core's 1 ms floor: end = start + 1.
std::pair<long long, long long> vtt_cue_bounds_ms(double start_seconds, double end_seconds) {
  const long long start_ms = std::llround(std::max(start_seconds, 0.0) * 1000.0);
  long long end_ms = std::llround(end_seconds * 1000.0);
  if (end_ms <= start_ms) end_ms = start_ms + 1;
  return {start_ms, end_ms};
}

// Cue text safe for a WebVTT payload: & < > become character references (so
// text cannot open a cue span or form "-->"), and line terminators collapse
// so no blank line ends the cue early and lets the rest parse as cue timing.
std::string vtt_cue_text(const std::string& text) {
  std::string safe;
  safe.reserve(text.size());
  for (const char c : text) {
    switch (c) {
      case '&': safe.append("&amp;"); break;
      case '<': safe.append("&lt;"); break;
      case '>': safe.append("&gt;"); break;
      case '\r':
      case '\n':
        if (!safe.empty() && safe.back() != '\n') safe.push_back('\n');
        break;
      default: safe.push_back(c);
    }
  }
  while (!safe.empty() && safe.back() == '\n') safe.pop_back();
  return safe;
}

// A header title or cue identifier as one line: a line break would end the
// header or the identifier early and let the rest parse as a cue.
std::string single_line(const std::string& text) {
  std::string line;
  line.reserve(text.size());
  for (const char c : text) line.push_back(c == '\n' || c == '\r' ? ' ' : c);
  return line;
}

class VttRenderer : RendererBase {
 public:
  explicit VttRenderer(const docv1::Document& document) : RendererBase(document) {}

  std::string render() {
    walk(document_.body());
    flush_cue();
    std::string out = title_.empty() ? "WEBVTT\n" : "WEBVTT " + title_ + "\n";
    for (const auto& block : blocks_) {
      out.push_back('\n');
      out.append(block);
    }
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
  }

 private:
  std::string title_;
  std::vector<std::string> blocks_;
  // The open cue being merged: consecutive items with the same identifier
  // and timing join into one payload.
  bool cue_open_ = false;
  std::string cue_identifier_;
  double cue_start_ = 0.0;
  double cue_end_ = 0.0;
  std::string cue_payload_;

  void flush_cue() {
    if (!cue_open_) return;
    std::string block;
    if (!cue_identifier_.empty()) block.append(cue_identifier_ + "\n");
    const auto [start_ms, end_ms] = vtt_cue_bounds_ms(cue_start_, cue_end_);
    block.append(vtt_timestamp_ms(start_ms) + " --> " + vtt_timestamp_ms(end_ms) + "\n");
    block.append(cue_payload_ + "\n");
    blocks_.push_back(std::move(block));
    cue_open_ = false;
    cue_payload_.clear();
  }

  void walk(const docv1::GroupItem& group) {
    for (const auto& child : group.children()) walk_ref(child.ref());
  }

  void walk_ref(const std::string& raw) {
    const ArenaRef ref = parse_ref(raw);
    if (ref.kind == ArenaRef::kGroup && ref.index < document_.groups_size()) {
      if (consume(raw)) walk(document_.groups(ref.index));
      return;
    }
    if (ref.kind == ArenaRef::kTrack && ref.index < document_.tracks_size()) {
      const auto& track = document_.tracks(ref.index);
      if (!excluded_layer(track.content_layer()) && consume(raw)) {
        for (const auto& child : track.children()) walk_ref(child.ref());
      }
      return;
    }
    if (ref.kind != ArenaRef::kText || ref.index >= document_.texts_size()) return;
    if (!consume(raw)) return;
    handle_text(document_.texts(ref.index));
  }

  // The item's first track source. Our wire also stamps CollectorSource
  // attribution into the same list, so the scan skips past those instead of
  // testing only the first entry as docling does.
  static const docv1::TrackSource* track_source(const docv1::TextItemBase& base) {
    for (const auto& source : base.source()) {
      if (source.has_track()) return &source.track();
    }
    return nullptr;
  }

  void handle_text(const docv1::BaseTextItem& item) {
    const auto* base = text_base(item);
    if (base == nullptr || excluded_layer(base->content_layer())) return;
    if (item.item_case() == docv1::BaseTextItem::kTitle ||
        base->label() == docv1::DOC_ITEM_LABEL_TITLE) {
      if (!base->text().empty()) title_ = trimmed(single_line(base->text()));
      return;
    }
    if (base->text().empty()) return;
    const docv1::TrackSource* track = track_source(*base);
    if (track == nullptr) return;
    // WebVTT cues need timing. Like docling-core #1125, an untimed cue
    // (schema 1.13) is left out of the WebVTT output.
    if (!track->has_start_time() || !track->has_end_time()) return;

    std::string text = vtt_cue_text(base->text());
    if (text.empty()) return;
    if (track->has_voice() && !track->voice().empty()) {
      text = "<v " + vtt_cue_text(track->voice()) + ">" + text + "</v>";
    }
    // An identifier may hold neither a line break nor "-->", which would make
    // it read as the timing line; one that holds the arrow is dropped (the
    // identifier is optional), a line break folds to a space.
    std::string identifier = track->has_identifier() ? single_line(track->identifier()) : "";
    if (identifier.find("-->") != std::string::npos) identifier.clear();
    if (cue_open_ && identifier == cue_identifier_ && track->start_time() == cue_start_ &&
        track->end_time() == cue_end_) {
      cue_payload_.append("\n" + text);
      return;
    }
    flush_cue();
    cue_open_ = true;
    cue_identifier_ = identifier;
    cue_start_ = track->start_time();
    cue_end_ = track->end_time();
    cue_payload_ = text;
  }
};

}  // namespace

std::string render_vtt(const docv1::Document& document) {
  return VttRenderer(document).render();
}

}  // namespace grparse
