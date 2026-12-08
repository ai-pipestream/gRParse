#include "grparse/doclang_track.h"

#include <cctype>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "grparse/track_validation.h"

namespace docv1 = ai::pipestream::document::v1;

namespace grparse {
namespace {

struct XmlNode {
  enum class Kind { kElement, kText };
  Kind kind = Kind::kText;
  std::string tag;
  std::vector<std::pair<std::string, std::string>> attrs;
  std::string text;
  std::vector<XmlNode> children;
};

bool is_ascii_ws(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v';
}

bool is_name_start(char ch) {
  return std::isalpha(static_cast<unsigned char>(ch)) != 0 || ch == '_' || ch == ':';
}

bool is_name_char(char ch) {
  return is_name_start(ch) || std::isdigit(static_cast<unsigned char>(ch)) != 0 || ch == '-' ||
         ch == '.';
}

std::string_view local_name(std::string_view tag) {
  const size_t colon = tag.rfind(':');
  return colon == std::string_view::npos ? tag : tag.substr(colon + 1);
}

std::optional<std::string> attr_value(const XmlNode& node, std::string_view key) {
  for (const auto& [name, val] : node.attrs) {
    if (name == key || local_name(name) == key) return val;
  }
  return std::nullopt;
}

void append_utf8(std::uint32_t cp, std::string& out) {
  if (cp <= 0x7F) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

std::optional<std::string> decode_entities(std::string_view raw, std::string& decoded) {
  decoded.clear();
  decoded.reserve(raw.size());
  size_t pos = 0;
  while (pos < raw.size()) {
    if (raw[pos] != '&') {
      decoded.push_back(raw[pos++]);
      continue;
    }
    const size_t semi = raw.find(';', pos + 1);
    if (semi == std::string_view::npos) return "unterminated XML entity reference";
    const std::string_view ref = raw.substr(pos + 1, semi - pos - 1);
    if (ref == "amp") {
      decoded.push_back('&');
    } else if (ref == "lt") {
      decoded.push_back('<');
    } else if (ref == "gt") {
      decoded.push_back('>');
    } else if (ref == "quot") {
      decoded.push_back('"');
    } else if (ref == "apos") {
      decoded.push_back('\'');
    } else if (ref.size() > 1 && ref[0] == '#') {
      std::uint32_t cp = 0;
      const int base = (ref.size() > 2 && (ref[1] == 'x' || ref[1] == 'X')) ? 16 : 10;
      const std::string_view digits = base == 16 ? ref.substr(2) : ref.substr(1);
      if (digits.empty()) return "empty numeric XML character reference";
      const auto [ptr, ec] =
          std::from_chars(digits.data(), digits.data() + digits.size(), cp, base);
      if (ec != std::errc{} || ptr != digits.data() + digits.size() || cp == 0 || cp > 0x10FFFF ||
          (cp >= 0xD800 && cp <= 0xDFFF)) {
        return "invalid numeric XML character reference";
      }
      append_utf8(cp, decoded);
    } else {
      return "unknown XML entity reference '&" + std::string(ref) + ";'";
    }
    pos = semi + 1;
  }
  return std::nullopt;
}

class XmlParser {
 public:
  explicit XmlParser(std::string_view input) : input_(input) {
    if (input_.starts_with("\xEF\xBB\xBF")) pos_ = 3;
  }

  std::optional<std::string> parse(std::vector<XmlNode>& roots) {
    while (pos_ < input_.size()) {
      skip_ws();
      if (pos_ >= input_.size()) break;
      if (input_[pos_] != '<') return "unexpected character data outside root XML element";
      if (auto err = skip_misc_or_parse_element(roots)) return err;
    }
    if (roots.empty()) return "empty XML document";
    return std::nullopt;
  }

 private:
  std::string_view input_;
  size_t pos_ = 0;

  void skip_ws() {
    while (pos_ < input_.size() && is_ascii_ws(input_[pos_])) ++pos_;
  }

  std::optional<std::string> skip_misc_or_parse_element(std::vector<XmlNode>& out) {
    if (input_.substr(pos_).starts_with("<!--")) {
      const size_t end = input_.find("-->", pos_ + 4);
      if (end == std::string_view::npos) return "unterminated XML comment";
      pos_ = end + 3;
      return std::nullopt;
    }
    if (input_.substr(pos_).starts_with("<?")) {
      const size_t end = input_.find("?>", pos_ + 2);
      if (end == std::string_view::npos) return "unterminated XML processing instruction";
      pos_ = end + 2;
      return std::nullopt;
    }
    if (input_.substr(pos_).starts_with("<!DOCTYPE")) {
      size_t end = input_.find('>', pos_ + 9);
      if (end == std::string_view::npos) return "unterminated XML DOCTYPE declaration";
      pos_ = end + 1;
      return std::nullopt;
    }
    XmlNode el;
    if (auto err = parse_element(el)) return err;
    out.push_back(std::move(el));
    return std::nullopt;
  }

  std::optional<std::string> read_name(std::string& name) {
    if (pos_ >= input_.size() || !is_name_start(input_[pos_])) {
      return "expected XML identifier";
    }
    const size_t start = pos_++;
    while (pos_ < input_.size() && is_name_char(input_[pos_])) ++pos_;
    name.assign(input_.substr(start, pos_ - start));
    return std::nullopt;
  }

  std::optional<std::string> parse_element(XmlNode& node) {
    node.kind = XmlNode::Kind::kElement;
    ++pos_;  // consume '<'
    if (auto err = read_name(node.tag)) return err;

    while (pos_ < input_.size()) {
      skip_ws();
      if (pos_ >= input_.size()) return "unterminated XML start tag <" + node.tag + ">";
      if (input_.substr(pos_).starts_with("/>")) {
        pos_ += 2;
        return std::nullopt;
      }
      if (input_[pos_] == '>') {
        ++pos_;
        break;
      }
      std::string attr_name;
      if (auto err = read_name(attr_name)) return err;
      skip_ws();
      if (pos_ >= input_.size() || input_[pos_] != '=') {
        return "expected '=' after XML attribute '" + attr_name + "'";
      }
      ++pos_;
      skip_ws();
      if (pos_ >= input_.size() || (input_[pos_] != '"' && input_[pos_] != '\'')) {
        return "expected quoted value for XML attribute '" + attr_name + "'";
      }
      const char quote = input_[pos_++];
      const size_t val_start = pos_;
      const size_t val_end = input_.find(quote, val_start);
      if (val_end == std::string_view::npos) {
        return "unterminated value for XML attribute '" + attr_name + "'";
      }
      std::string val;
      if (auto err = decode_entities(input_.substr(val_start, val_end - val_start), val)) {
        return err;
      }
      pos_ = val_end + 1;
      node.attrs.emplace_back(std::move(attr_name), std::move(val));
    }

    while (pos_ < input_.size()) {
      if (input_.substr(pos_).starts_with("</")) {
        pos_ += 2;
        std::string close_tag;
        if (auto err = read_name(close_tag)) return err;
        skip_ws();
        if (pos_ >= input_.size() || input_[pos_] != '>') {
          return "expected '>' in closing tag </" + close_tag + ">";
        }
        ++pos_;
        if (close_tag != node.tag) {
          return "mismatched XML closing tag </" + close_tag + "> for <" + node.tag + ">";
        }
        return std::nullopt;
      }
      if (input_.substr(pos_).starts_with("<![CDATA[")) {
        const size_t end = input_.find("]]>", pos_ + 9);
        if (end == std::string_view::npos) return "unterminated CDATA section";
        XmlNode text_node;
        text_node.kind = XmlNode::Kind::kText;
        text_node.text.assign(input_.substr(pos_ + 9, end - (pos_ + 9)));
        node.children.push_back(std::move(text_node));
        pos_ = end + 3;
        continue;
      }
      if (input_[pos_] == '<') {
        if (auto err = skip_misc_or_parse_element(node.children)) return err;
        continue;
      }
      const size_t text_end = input_.find('<', pos_);
      if (text_end == std::string_view::npos) {
        return "unclosed XML element <" + node.tag + ">";
      }
      std::string text;
      if (auto err = decode_entities(input_.substr(pos_, text_end - pos_), text)) return err;
      XmlNode text_node;
      text_node.kind = XmlNode::Kind::kText;
      text_node.text = std::move(text);
      node.children.push_back(std::move(text_node));
      pos_ = text_end;
    }
    return "unclosed XML element <" + node.tag + ">";
  }
};

std::string gather_plain_text(const XmlNode& node) {
  if (node.kind == XmlNode::Kind::kText) return node.text;
  std::string out;
  for (const auto& child : node.children) out.append(gather_plain_text(child));
  return out;
}

std::string collapse_ascii_ws(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  bool prev_ws = false;
  for (char ch : input) {
    if (is_ascii_ws(ch)) {
      if (!prev_ws) {
        out.push_back(' ');
        prev_ws = true;
      }
    } else {
      out.push_back(ch);
      prev_ws = false;
    }
  }
  return out;
}

std::string trim_ascii_edges(std::string_view input) {
  size_t start = 0;
  size_t end = input.size();
  while (start < end && is_ascii_ws(input[start])) ++start;
  while (end > start && is_ascii_ws(input[end - 1])) --end;
  return std::string(input.substr(start, end - start));
}

std::string track_turn_text(const std::vector<const XmlNode*>& nodes) {
  struct Segment {
    std::string text;
    bool preserved = false;
  };
  std::vector<Segment> segments;
  segments.reserve(nodes.size());
  for (const XmlNode* node : nodes) {
    if (node->kind == XmlNode::Kind::kText) {
      segments.push_back(Segment{collapse_ascii_ws(node->text), false});
    } else {
      const bool preserved = local_name(node->tag) == "content";
      segments.push_back(Segment{gather_plain_text(*node), preserved});
    }
  }
  for (auto& seg : segments) {
    if (seg.preserved) break;
    size_t start = 0;
    while (start < seg.text.size() && is_ascii_ws(seg.text[start])) ++start;
    seg.text.erase(0, start);
    if (!seg.text.empty()) break;
  }
  for (size_t idx = segments.size(); idx > 0; --idx) {
    auto& seg = segments[idx - 1];
    if (seg.preserved) break;
    while (!seg.text.empty() && is_ascii_ws(seg.text.back())) seg.text.pop_back();
    if (!seg.text.empty()) break;
  }
  std::string joined;
  for (const auto& seg : segments) joined.append(seg.text);
  return joined;
}

std::optional<long long> parse_nonneg_decimal(std::string_view raw) {
  if (raw.empty()) return std::nullopt;
  for (char ch : raw) {
    if (ch < '0' || ch > '9') return std::nullopt;
  }
  long long value = 0;
  const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), value, 10);
  if (ec != std::errc{} || ptr != raw.data() + raw.size() || value < 0) return std::nullopt;
  return value;
}

std::optional<long long> timestamp_unit_multiplier(std::string_view unit) {
  if (unit == "hours") return 3600000LL;
  if (unit == "minutes") return 60000LL;
  if (unit == "seconds") return 1000LL;
  if (unit == "msecs") return 1LL;
  return std::nullopt;
}

bool is_track_head_tag(std::string_view name) {
  return name == "location" || name == "layer" || name == "label" || name == "caption" ||
         name == "footnote" || name == "index" || name == "head" || name == "custom";
}

std::string first_src_uri(const XmlNode& container) {
  for (const auto& child : container.children) {
    if (child.kind == XmlNode::Kind::kElement && local_name(child.tag) == "src") {
      if (const auto uri = attr_value(child, "uri"); uri.has_value() && !uri->empty()) {
        return *uri;
      }
    }
  }
  return std::string();
}

// Cue times in seconds. nullopt marks an untimed cue (DocLang 0.11 cue block
// without timestamps, schema 1.13): the TrackSource times are left unset.
struct CueTimes {
  double start = 0.0;
  double end = 0.0;
};

void set_cue_times(docv1::TrackSource& ts, const std::optional<CueTimes>& times) {
  if (!times.has_value()) return;
  ts.set_start_time(times->start);
  ts.set_end_time(times->end);
}

docv1::TextItemBase* add_cue_text(docv1::Document& doc, docv1::TrackItem& track,
                                  const std::string& text, const std::optional<CueTimes>& times,
                                  const std::optional<std::string>& voice) {
  const int index = doc.texts_size();
  const std::string ref = "#/texts/" + std::to_string(index);
  auto* base = doc.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref(track.self_ref());
  base->set_content_layer(track.content_layer());
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_label_raw("text");
  base->set_text(text);
  auto* ts = base->add_source()->mutable_track();
  set_cue_times(*ts, times);
  if (voice.has_value() && !voice->empty()) ts->set_voice(*voice);
  track.add_children()->set_ref(ref);
  return base;
}

void add_cue_frame(docv1::Document& doc, docv1::TrackItem& track, const XmlNode& frame_node,
                   const std::optional<CueTimes>& times) {
  const int index = doc.pictures_size();
  const std::string ref = "#/pictures/" + std::to_string(index);
  auto* pic = doc.add_pictures();
  pic->set_self_ref(ref);
  pic->mutable_parent()->set_ref(track.self_ref());
  pic->set_content_layer(track.content_layer());
  pic->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  pic->set_label_raw("picture");
  if (const std::string uri = first_src_uri(frame_node); !uri.empty()) {
    pic->mutable_image()->set_uri(uri);
  }
  auto* ts = pic->add_source()->mutable_track();
  // A frame is an instant at the start of its cue block.
  if (times.has_value()) set_cue_times(*ts, CueTimes{times->start, times->start});
  track.add_children()->set_ref(ref);
}

std::optional<std::string> parse_cue_block(const std::vector<const XmlNode*>& nodes,
                                           docv1::Document& doc, docv1::TrackItem& track) {
  std::vector<long long> runs;
  long long current_run_ms = 0;
  bool run_has_any = false;
  bool run_has_seconds = false;
  std::vector<const XmlNode*> content;

  const auto flush_run = [&]() {
    if (run_has_any) {
      runs.push_back(current_run_ms);
      current_run_ms = 0;
      run_has_any = false;
      run_has_seconds = false;
    }
  };

  for (size_t i = 1; i < nodes.size(); ++i) {
    const XmlNode* node = nodes[i];
    if (content.empty() && node->kind == XmlNode::Kind::kElement) {
      const std::string_view name = local_name(node->tag);
      if (const auto mult = timestamp_unit_multiplier(name); mult.has_value()) {
        if (run_has_seconds && name != "msecs") flush_run();
        const auto val_str = attr_value(*node, "value");
        const auto val = val_str.has_value() ? parse_nonneg_decimal(*val_str) : std::nullopt;
        if (!val.has_value()) {
          return "<track> cue block has invalid <" + std::string(name) + "> value";
        }
        current_run_ms += (*val) * (*mult);
        run_has_any = true;
        if (name == "seconds") run_has_seconds = true;
        continue;
      }
      content.push_back(node);
      continue;
    }
    if (content.empty() && node->kind == XmlNode::Kind::kText &&
        trim_ascii_edges(node->text).empty()) {
      continue;
    }
    if (content.empty()) flush_run();
    content.push_back(node);
  }
  flush_run();

  // DocLang 0.11: a cue block without timestamps is an untimed cue.
  std::optional<CueTimes> times;
  if (!runs.empty()) {
    const long long start_ms = runs[0];
    const long long end_ms = runs.size() > 1 ? runs[1] : start_ms;
    if (end_ms < start_ms) {
      return "<track> cue block end_time (" + std::to_string(end_ms) +
             "ms) must be >= start_time (" + std::to_string(start_ms) + "ms)";
    }
    times = CueTimes{static_cast<double>(start_ms) / 1000.0,
                     static_cast<double>(end_ms) / 1000.0};
  }
  std::optional<std::string> voice;
  std::vector<const XmlNode*> turn;
  bool in_turn = false;
  bool has_items = false;

  const auto flush_turn = [&](bool force) {
    const std::string text = track_turn_text(turn);
    if (force || !text.empty() || in_turn) {
      add_cue_text(doc, track, text, times, voice);
      has_items = true;
    }
  };

  for (const XmlNode* node : content) {
    if (node->kind == XmlNode::Kind::kElement) {
      const std::string_view name = local_name(node->tag);
      if (name == "frame") {
        add_cue_frame(doc, track, *node, times);
        has_items = true;
        continue;
      }
      if (name == "chapter" || name == "audio") continue;
      if (name == "voice") {
        flush_turn(false);
        const std::string raw_voice = trim_ascii_edges(gather_plain_text(*node));
        voice = raw_voice.empty() ? std::nullopt : std::optional<std::string>(raw_voice);
        turn.clear();
        in_turn = true;
        continue;
      }
    }
    turn.push_back(node);
  }
  flush_turn(in_turn || !has_items);
  return std::nullopt;
}

std::optional<std::string> parse_track_element(const XmlNode& track_node, docv1::Document& doc) {
  if (doc.body().self_ref().empty()) {
    doc.mutable_body()->set_self_ref("#/body");
    doc.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  }
  const int index = doc.tracks_size();
  const std::string self_ref = "#/tracks/" + std::to_string(index);
  docv1::TrackItem* track = doc.add_tracks();
  track->set_self_ref(self_ref);
  track->mutable_parent()->set_ref(doc.body().self_ref());
  track->set_content_layer(docv1::CONTENT_LAYER_BODY);
  track->set_label(docv1::DOC_ITEM_LABEL_TRACK);
  track->set_label_raw("track");
  doc.mutable_body()->add_children()->set_ref(self_ref);

  std::vector<const XmlNode*> block;
  bool seen_body = false;
  for (const auto& child : track_node.children) {
    if (child.kind == XmlNode::Kind::kText && trim_ascii_edges(child.text).empty() &&
        block.empty()) {
      continue;
    }
    if (!seen_body && child.kind == XmlNode::Kind::kElement &&
        is_track_head_tag(local_name(child.tag))) {
      continue;
    }
    seen_body = true;
    if (child.kind == XmlNode::Kind::kElement && local_name(child.tag) == "bdiv") {
      if (!block.empty()) {
        if (auto err = parse_cue_block(block, doc, *track)) return err;
      }
      block = {&child};
    } else if (!block.empty()) {
      block.push_back(&child);
    } else if (child.kind == XmlNode::Kind::kElement && local_name(child.tag) == "cover") {
      if (const std::string uri = first_src_uri(child); !uri.empty()) {
        track->mutable_image()->set_uri(uri);
      }
    }
  }
  if (!block.empty()) {
    if (auto err = parse_cue_block(block, doc, *track)) return err;
  }
  return std::nullopt;
}

std::optional<std::string> walk_for_tracks(const XmlNode& node, docv1::Document& doc) {
  if (node.kind != XmlNode::Kind::kElement) return std::nullopt;
  if (local_name(node.tag) == "track") {
    return parse_track_element(node, doc);
  }
  for (const auto& child : node.children) {
    if (auto err = walk_for_tracks(child, doc)) return err;
  }
  return std::nullopt;
}

}  // namespace

std::optional<std::string> parse_doclang_tracks(std::string_view xml, docv1::Document* out) {
  if (out == nullptr) return "output document pointer is null";
  std::vector<XmlNode> roots;
  XmlParser parser(xml);
  if (auto err = parser.parse(roots)) return err;
  if (roots.size() != 1) return "expected a single XML root element";
  const std::string_view root_name = local_name(roots[0].tag);
  if (root_name != "doclang" && root_name != "track") {
    return "expected <doclang> or <track> root element, got <" + std::string(root_name) + ">";
  }
  if (auto err = walk_for_tracks(roots[0], *out)) return err;
  return track_validation_error(*out);
}

}  // namespace grparse
