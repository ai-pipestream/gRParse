// The DocLang XML renderer behind render_doclang; semantics documented on
// the declaration in include/grparse/document_render.h.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "doclang_markup.h"
#include "grparse/document_render.h"
#include "grparse/image_ref.h"
#include "picture_image.h"
#include "renderer_base.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace grparse {
namespace {

using namespace grparse::render;

struct TrackTurn {
  std::string text;
  const docv1::TrackSource* source = nullptr;
};

// Cue times in milliseconds. Both are nullopt for an untimed cue (schema
// 1.13 TrackSource with neither time set); never defaulted to 0.
struct TrackCue {
  std::optional<long long> start_ms;
  std::optional<long long> end_ms;
  const docv1::PictureItem* frame = nullptr;
  const docv1::TrackSource* source = nullptr;
  std::string text;
};

struct TrackCueBlock {
  std::optional<long long> start_ms;
  std::optional<long long> end_ms;
  const docv1::PictureItem* frame = nullptr;
  std::vector<TrackTurn> turns;
};

const docv1::TrackSource* first_track_source(
    const google::protobuf::RepeatedPtrField<docv1::SourceType>& sources) {
  for (const auto& source : sources) {
    if (source.has_track()) return &source.track();
  }
  return nullptr;
}

bool has_edge_ascii_whitespace(std::string_view text) {
  if (text.empty()) return false;
  auto is_ws = [](char ch) {
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v';
  };
  return is_ws(text.front()) || is_ws(text.back());
}

long long to_ms(double seconds) {
  return std::llround(std::max(seconds, 0.0) * 1000.0);
}

// The start of a cue in ms, or nullopt when the source carries no times.
// A source with only one time is rejected by track validation; here it is
// treated as untimed rather than defaulting the missing time to 0.
std::optional<long long> start_ms_of(const docv1::TrackSource& source) {
  if (!source.has_start_time() || !source.has_end_time()) return std::nullopt;
  return to_ms(source.start_time());
}

std::optional<long long> end_ms_of(const docv1::TrackSource& source) {
  if (!source.has_start_time() || !source.has_end_time()) return std::nullopt;
  return to_ms(source.end_time());
}

bool same_timing(const docv1::TrackSource& a, const docv1::TrackSource& b) {
  if (a.has_start_time() != b.has_start_time() || a.has_end_time() != b.has_end_time()) {
    return false;
  }
  return (!a.has_start_time() || a.start_time() == b.start_time()) &&
         (!a.has_end_time() || a.end_time() == b.end_time());
}

// Groups cues into DocLang cue blocks. When every cue is timed, blocks are
// ordered by start time (frames join the text block with their start). When
// any cue is untimed (schema 1.13), there is no timeline to sort on, so
// blocks follow document order, as docling-core #1125 writes them, and
// consecutive cues with the same timing share a block.
std::vector<TrackCueBlock> group_untimed_track_cue_blocks(const std::vector<TrackCue>& cues) {
  std::vector<TrackCueBlock> blocks;
  for (const auto& cue : cues) {
    if (cue.frame != nullptr) {
      if (!blocks.empty() && blocks.back().frame == nullptr &&
          blocks.back().start_ms == cue.start_ms && blocks.back().end_ms == cue.end_ms) {
        blocks.back().frame = cue.frame;
      } else {
        blocks.push_back(TrackCueBlock{cue.start_ms, cue.end_ms, cue.frame, {}});
      }
      continue;
    }
    if (blocks.empty() || blocks.back().start_ms != cue.start_ms ||
        blocks.back().end_ms != cue.end_ms) {
      blocks.push_back(TrackCueBlock{cue.start_ms, cue.end_ms, nullptr, {}});
    }
    blocks.back().turns.push_back(TrackTurn{cue.text, cue.source});
  }
  return blocks;
}

std::vector<TrackCueBlock> group_track_cue_blocks(std::vector<TrackCue> cues) {
  if (std::ranges::any_of(cues, [](const TrackCue& cue) { return !cue.start_ms.has_value(); })) {
    return group_untimed_track_cue_blocks(cues);
  }
  std::ranges::stable_sort(cues, {}, [](const TrackCue& cue) { return *cue.start_ms; });
  std::vector<TrackCueBlock> blocks;
  for (const auto& cue : cues) {
    if (cue.frame != nullptr) continue;
    if (blocks.empty() || blocks.back().start_ms != cue.start_ms ||
        blocks.back().end_ms != cue.end_ms) {
      blocks.push_back(TrackCueBlock{cue.start_ms, cue.end_ms, nullptr, {}});
    }
    blocks.back().turns.push_back(TrackTurn{cue.text, cue.source});
  }
  for (const auto& cue : cues) {
    if (cue.frame == nullptr) continue;
    TrackCueBlock* target = nullptr;
    for (auto& block : blocks) {
      if (block.start_ms == cue.start_ms && block.frame == nullptr) {
        target = &block;
        break;
      }
    }
    if (target == nullptr) {
      blocks.push_back(TrackCueBlock{cue.start_ms, cue.start_ms, cue.frame, {}});
    } else {
      target->frame = cue.frame;
    }
  }
  std::ranges::stable_sort(blocks, {}, [](const TrackCueBlock& block) { return *block.start_ms; });
  return blocks;
}

class DoclangRenderer : RendererBase {
 public:
  DoclangRenderer(const docv1::Document& document, bool include_namespace, bool add_page_breaks,
                  const PictureUri& picture_uri)
      : RendererBase(document),
        include_namespace_(include_namespace),
        add_page_breaks_(add_page_breaks),
        picture_uri_(picture_uri) {
    if (add_page_breaks_) {
      for (const auto& [page_no, _] : document_.pages()) {
        if (page_no >= 1) declared_pages_.push_back(page_no);
      }
      std::ranges::sort(declared_pages_);
    }
    claim_satellites();
  }

  using RendererBase::report_omissions;

  std::string render() {
    out_.clear();
    render_children(document_.body(), 1);
    std::string body = std::move(out_);
    out_ = include_namespace_ ? "<doclang xmlns=\"http://docling-project.org/ns/doclang/v1\">\n"
                              : "<doclang>\n";
    if (add_page_breaks_ && !declared_pages_.empty()) {
      const int first_page = first_content_page_.value_or(declared_pages_.front());
      const int last_page = last_content_page_.value_or(first_page);
      const int leading = static_cast<int>(
          std::ranges::lower_bound(declared_pages_, first_page) - declared_pages_.begin());
      const int trailing = static_cast<int>(
          declared_pages_.end() - std::ranges::upper_bound(declared_pages_, last_page));
      for (int i = 0; i < leading; ++i) line(1, "<page_break/>");
      out_.append(body);
      for (int i = 0; i < trailing; ++i) line(1, "<page_break/>");
    } else {
      out_.append(body);
    }
    out_.append("</doclang>");
    return out_;
  }

 private:
  const bool include_namespace_;
  const bool add_page_breaks_;
  const PictureUri& picture_uri_;
  std::vector<int> declared_pages_;
  std::optional<int> first_content_page_;
  std::optional<int> prev_content_page_;
  std::optional<int> last_content_page_;
  std::string out_;
  // A table's or picture's captions and footnotes (its satellites) render
  // with it and nowhere else, and so does everything nested under them;
  // the tree walk skips both sets, wherever the producer also linked them.
  // Nested content renders while a satellite is open (satellite_depth_).
  std::set<std::string> satellites_;
  std::set<std::string> satellite_nested_;
  int satellite_depth_ = 0;

  void line(int depth, const std::string& text) {
    out_.append(static_cast<size_t>(depth) * 2, ' ');
    out_.append(text);
    out_.push_back('\n');
  }

  // Advance DocLang page-break tracking before an item whose first provenance
  // names a positive page_no, bounded by declared_pages_ (docling-core #993).
  void note_item_page(int page_no, int depth) {
    if (!add_page_breaks_ || satellite_depth_ > 0 || page_no < 1) return;
    if (!first_content_page_.has_value()) {
      first_content_page_ = page_no;
      prev_content_page_ = page_no;
      last_content_page_ = page_no;
      return;
    }
    if (page_no != *prev_content_page_) {
      const auto skipped = std::ranges::upper_bound(declared_pages_, page_no) -
                           std::ranges::upper_bound(declared_pages_, *prev_content_page_);
      const int breaks = std::max(1, static_cast<int>(skipped));
      for (int i = 0; i < breaks; ++i) line(depth, "<page_break/>");
      prev_content_page_ = page_no;
      last_content_page_ = std::max(*last_content_page_, page_no);
    }
  }

  static std::string element(const std::string& tag, const std::string& attributes,
                             const std::string& text) {
    return "<" + tag + attributes + ">" + escape_xml_text(text) + "</" + tag + ">";
  }

  void render_children(const docv1::GroupItem& group, int depth) {
    for (const auto& child : group.children()) render_ref(child.ref(), depth);
  }

  void render_ref(const std::string& raw, int depth) {
    if (claimed(raw) || !consume(raw)) return;
    const ArenaRef ref = parse_ref(raw);
    switch (ref.kind) {
      case ArenaRef::kText:
        if (ref.index < document_.texts_size()) render_text(document_.texts(ref.index), depth);
        break;
      case ArenaRef::kTable:
        if (ref.index < document_.tables_size()) render_table(document_.tables(ref.index), depth);
        break;
      case ArenaRef::kPicture:
        if (ref.index < document_.pictures_size()) {
          render_picture(document_.pictures(ref.index), depth);
        }
        break;
      case ArenaRef::kTrack:
        if (ref.index < document_.tracks_size()) {
          render_track(document_.tracks(ref.index), depth);
        }
        break;
      case ArenaRef::kGroup:
        if (ref.index < document_.groups_size()) render_group(document_.groups(ref.index), depth);
        break;
      case ArenaRef::kKeyValue:
        // No element in the vocabulary grpc-xml reads; a comment keeps the
        // omission visible without inventing schema.
        line(depth, "<!-- key-value item omitted -->");
        break;
      case ArenaRef::kForm:
        line(depth, "<!-- form item omitted -->");
        break;
      case ArenaRef::kFieldRegion:
        if (ref.index < document_.field_regions_size()) {
          for (const auto& child : document_.field_regions(ref.index).children()) {
            render_ref(child.ref(), depth);
          }
        }
        break;
      case ArenaRef::kFieldItem:
        if (ref.index < document_.field_items_size()) {
          for (const auto& child : document_.field_items(ref.index).children()) {
            render_ref(child.ref(), depth);
          }
        }
        break;
      case ArenaRef::kUnknown: break;
    }
  }

  // Whether the tree walk must leave a reference to its float: a satellite
  // always, the content nested in one unless a satellite is rendering it.
  bool claimed(const std::string& ref) const {
    return satellites_.contains(ref) ||
           (satellite_depth_ == 0 && satellite_nested_.contains(ref));
  }

  // The text satellites of every table and picture that renders, then
  // everything nested under them, so the walk can leave both to the float.
  // A float in an excluded layer claims nothing: it never renders, so a
  // satellite the producer also linked into the body renders there.
  void claim_satellites() {
    const auto claim = [this](const google::protobuf::RepeatedPtrField<docv1::RefItem>& refs) {
      for (const auto& ref : refs) {
        const ArenaRef parsed = parse_ref(ref.ref());
        if (parsed.kind == ArenaRef::kText && parsed.index < document_.texts_size()) {
          satellites_.insert(ref.ref());
        }
      }
    };
    for (const auto& table : document_.tables()) {
      if (excluded_layer(table.content_layer())) continue;
      claim(table.captions());
      claim(table.footnotes());
    }
    for (const auto& picture : document_.pictures()) {
      if (excluded_layer(picture.content_layer())) continue;
      claim(picture.captions());
      claim(picture.footnotes());
    }
    for (const auto& track : document_.tracks()) {
      if (excluded_layer(track.content_layer())) continue;
      claim(track.captions());
      claim(track.footnotes());
    }
    std::vector<std::string> pending;
    const auto push_children = [this, &pending](const std::string& ref) {
      if (const auto* children = children_of(ref)) {
        for (const auto& child : *children) pending.push_back(child.ref());
      }
    };
    for (const auto& ref : satellites_) push_children(ref);
    while (!pending.empty()) {
      const std::string ref = std::move(pending.back());
      pending.pop_back();
      if (satellites_.contains(ref) || !satellite_nested_.insert(ref).second) continue;
      push_children(ref);
    }
  }

  static const google::protobuf::RepeatedPtrField<docv1::RefItem>& text_children(
      const docv1::BaseTextItem& item) {
    static const google::protobuf::RepeatedPtrField<docv1::RefItem> kNone;
    if (item.item_case() == docv1::BaseTextItem::kCode) return item.code().children();
    const auto* base = text_base(item);
    return base != nullptr ? base->children() : kNone;
  }

  // The children of the item a reference names, for the arenas the walk
  // descends into; nullptr for the others and for a dangling reference.
  const google::protobuf::RepeatedPtrField<docv1::RefItem>* children_of(
      const std::string& raw) const {
    const ArenaRef ref = parse_ref(raw);
    switch (ref.kind) {
      case ArenaRef::kText:
        return ref.index < document_.texts_size() ? &text_children(document_.texts(ref.index))
                                                  : nullptr;
      case ArenaRef::kGroup:
        return ref.index < document_.groups_size() ? &document_.groups(ref.index).children()
                                                   : nullptr;
      case ArenaRef::kTable:
        return ref.index < document_.tables_size() ? &document_.tables(ref.index).children()
                                                   : nullptr;
      case ArenaRef::kPicture:
        return ref.index < document_.pictures_size()
                   ? &document_.pictures(ref.index).children()
                   : nullptr;
      case ArenaRef::kFieldRegion:
        return ref.index < document_.field_regions_size()
                   ? &document_.field_regions(ref.index).children()
                   : nullptr;
      case ArenaRef::kFieldItem:
        return ref.index < document_.field_items_size()
                   ? &document_.field_items(ref.index).children()
                   : nullptr;
      case ArenaRef::kTrack:
        return ref.index < document_.tracks_size()
                   ? &document_.tracks(ref.index).children()
                   : nullptr;
      default: return nullptr;
    }
  }

  // What a text host's element holds: its own text with the runs of an
  // inline group joined on, and the children that are not runs, in order.
  struct HostContent {
    std::string text;
    std::vector<std::string> blocks;
    bool runs = false;
  };

  // Folds one member of an inline flow into `content`: a text run joins the
  // text (its own children folding after it), a group's members fold in
  // turn, and anything else (a list, a table, a picture) stays a block.
  void append_inline(const std::string& raw, HostContent& content) {
    const ArenaRef ref = parse_ref(raw);
    if ((ref.kind != ArenaRef::kText && ref.kind != ArenaRef::kGroup) || list_group(ref)) {
      content.blocks.push_back(raw);
      return;
    }
    if (!consume(raw)) return;
    if (ref.kind == ArenaRef::kText) {
      if (ref.index >= document_.texts_size()) return;
      const auto& run = document_.texts(ref.index);
      const bool code = run.item_case() == docv1::BaseTextItem::kCode;
      const auto* base = text_base(run);
      if (!code && base == nullptr) return;
      if (excluded_layer(code ? run.code().content_layer() : base->content_layer())) return;
      // Runs carry their own boundary whitespace, so they concatenate.
      content.text.append(code ? run.code().text() : base->text());
      for (const auto& child : text_children(run)) append_inline(child.ref(), content);
      return;
    }
    if (ref.index >= document_.groups_size()) return;
    const auto& group = document_.groups(ref.index);
    if (excluded_layer(group.content_layer())) return;
    for (const auto& child : group.children()) append_inline(child.ref(), content);
  }

  // Whether a reference names a list group, which keeps its structure even
  // inside an inline flow.
  bool list_group(const ArenaRef& ref) const {
    if (ref.kind != ArenaRef::kGroup || ref.index >= document_.groups_size()) return false;
    const auto label = document_.groups(ref.index).label();
    return label == docv1::GROUP_LABEL_LIST || label == docv1::GROUP_LABEL_ORDERED_LIST;
  }

  // A host's own text, then the runs of its first child when that child is
  // an inline group (a text item with no text of its own over its runs,
  // DocLang's mixed content): the runs are part of the host's text, never
  // items of their own. The own text and the runs are two pieces of one
  // flow, so one space separates them, as docling joins them. Only that
  // first group nests (docling-core #752). A later inline group has no host
  // element of its own, so it stays a block: render_group wraps it as a
  // paragraph, this dialect's text element (docling-core #1059). A text-less
  // host whose first child is not a group already nests every child.
  HostContent host_content(const docv1::BaseTextItem& item, const std::string& own) {
    HostContent content{std::string(), {}, false};
    const auto& children = text_children(item);
    for (int index = 0; index < children.size(); ++index) {
      const std::string& raw = children[index].ref();
      const ArenaRef ref = parse_ref(raw);
      if (index == 0 && ref.kind == ArenaRef::kGroup && ref.index < document_.groups_size() &&
          document_.groups(ref.index).label() == docv1::GROUP_LABEL_INLINE) {
        content.runs = true;
        append_inline(raw, content);
        continue;
      }
      content.blocks.push_back(raw);
    }
    if (!own.empty()) {
      content.text = content.text.empty() ? own : own + " " + content.text;
    }
    return content;
  }

  // Where a host's block children go: after its element at the same depth,
  // inside it when the host has no text or runs of its own (a bare host's
  // children nest), or inside it always (a float's satellite).
  enum class Nest { kNever, kWhenBare, kAlways };

  // Renders a text host as the element `tag`. The text sits on the element's
  // line; with block children nested (or a `head` such as an <href/>) the
  // element opens on its own line and holds the text as a bare text line
  // followed by the blocks. An empty host with nothing nested is omitted
  // when `skip_empty`.
  void render_host(const docv1::BaseTextItem& item, const std::string& own,
                   const std::string& tag, const std::string& attributes, int depth, Nest nest,
                   bool skip_empty, const std::string& head = std::string()) {
    HostContent content = host_content(item, own);
    const bool inside = nest == Nest::kAlways ||
                        (nest == Nest::kWhenBare && own.empty() && !content.runs);
    std::string nested;
    if (inside) {
      std::swap(out_, nested);
      for (const auto& block : content.blocks) render_ref(block, depth + 1);
      std::swap(out_, nested);
    }
    if (content.text.empty() && nested.empty() && skip_empty) {
      if (!inside) {
        for (const auto& block : content.blocks) render_ref(block, depth);
      }
      return;
    }
    if (nested.empty() && head.empty()) {
      line(depth, element(tag, attributes, content.text));
    } else {
      line(depth, "<" + tag + attributes + ">");
      if (!head.empty()) line(depth + 1, head);
      if (!content.text.empty()) line(depth + 1, escape_xml_text(content.text));
      out_.append(nested);
      line(depth, "</" + tag + ">");
    }
    if (!inside) {
      for (const auto& block : content.blocks) render_ref(block, depth);
    }
  }

  void render_text(const docv1::BaseTextItem& item, int depth) {
    if (item.item_case() == docv1::BaseTextItem::kCode) {
      const auto& code = item.code();
      if (excluded_layer(code.content_layer())) return;
      if (!code.prov().empty()) note_item_page(code.prov(0).page_no(), depth);
      const std::string language = code_fence_language(code);
      const std::string attributes =
          language.empty() ? std::string()
                           : " language=\"" + escape_xml_attribute(language) + "\"";
      render_host(item, code.text(), "code", attributes, depth, Nest::kWhenBare, false);
      return;
    }
    const auto* base = text_base(item);
    if (base == nullptr || excluded_layer(base->content_layer())) return;
    if (!base->prov().empty()) note_item_page(base->prov(0).page_no(), depth);
    switch (item.item_case()) {
      case docv1::BaseTextItem::kTitle:
        render_host(item, base->text(), "title", "", depth, Nest::kWhenBare, false);
        return;
      case docv1::BaseTextItem::kSectionHeader:
        render_host(item, base->text(), "section-header",
                    " level=\"" + std::to_string(std::max(item.section_header().level(), 1)) +
                        "\"",
                    depth, Nest::kWhenBare, false);
        return;
      case docv1::BaseTextItem::kFormula:
        render_host(item, base->text(), "formula", "", depth, Nest::kWhenBare, false);
        return;
      case docv1::BaseTextItem::kListItem:
        // A nested list follows the item: inside it, grpc-xml would read the
        // list as part of the item's text.
        render_host(item, base->text(), "list-item", "", depth, Nest::kNever, false);
        return;
      default: break;
    }
    switch (base->label()) {
      case docv1::DOC_ITEM_LABEL_FOOTNOTE:
        render_host(item, base->text(), "footnote", "", depth, Nest::kWhenBare, false);
        return;
      case docv1::DOC_ITEM_LABEL_REFERENCE:
        render_host(item, base->text(), "reference", "", depth, Nest::kWhenBare, false);
        return;
      case docv1::DOC_ITEM_LABEL_CAPTION:
        render_host(item, base->text(), "caption", "", depth, Nest::kWhenBare, false);
        return;
      default:
        // A paragraph with no text adds nothing around its children, so
        // they render in its place.
        render_host(item, base->text(), "paragraph", "", depth, Nest::kNever, true);
        return;
    }
  }

  void render_group(const docv1::GroupItem& group, int depth) {
    if (excluded_layer(group.content_layer())) return;
    if (group.label() == docv1::GROUP_LABEL_LIST ||
        group.label() == docv1::GROUP_LABEL_ORDERED_LIST) {
      render_list(group, depth);
      return;
    }
    if (group.label() == docv1::GROUP_LABEL_INLINE) {
      // One flow of runs, so one paragraph, as the HTML export folds it.
      HostContent content;
      for (const auto& child : group.children()) append_inline(child.ref(), content);
      if (!content.text.empty()) line(depth, element("paragraph", "", content.text));
      for (const auto& block : content.blocks) render_ref(block, depth);
      return;
    }
    // Non-list groups are transparent containers, as in the other renderers.
    render_children(group, depth);
  }

  void render_list(const docv1::GroupItem& group, int depth) {
    const bool ordered = ordered_list(group);
    line(depth, std::string("<list ordered=\"") + (ordered ? "true" : "false") + "\">");
    const bool printed = printed_labels(group);
    int ordinal = 0;
    bool first = true;
    for (const auto& child : group.children()) {
      const ArenaRef ref = parse_ref(child.ref());
      if (ref.kind == ArenaRef::kGroup && ref.index < document_.groups_size()) {
        const auto& nested = document_.groups(ref.index);
        if (nested.label() == docv1::GROUP_LABEL_LIST ||
            nested.label() == docv1::GROUP_LABEL_ORDERED_LIST) {
          if (!claimed(child.ref()) && consume(child.ref())) render_list(nested, depth + 1);
          continue;
        }
      }
      if (ref.kind != ArenaRef::kText || ref.index >= document_.texts_size()) {
        // Anything else in a list renders in place, one level in.
        render_ref(child.ref(), depth + 1);
        continue;
      }
      if (claimed(child.ref()) || !consume(child.ref())) continue;
      const auto& item = document_.texts(ref.index);
      const auto* base = text_base(item);
      if (base == nullptr || excluded_layer(base->content_layer())) continue;
      const auto number = std::exchange(first, false) || printed ? printed_number(item) : std::nullopt;
      ordinal = number.value_or(ordinal + 1);
      const std::string attributes =
          ordered ? " ordinal=\"" + std::to_string(ordinal) + "\"" : std::string();
      render_host(item, base->text(), "list-item", attributes, depth + 1, Nest::kNever, false);
    }
    line(depth, "</list>");
  }

  bool ordered_list(const docv1::GroupItem& group) const {
    if (group.label() == docv1::GROUP_LABEL_ORDERED_LIST) return true;
    for (const auto& child : group.children()) {
      const ArenaRef ref = parse_ref(child.ref());
      if (ref.kind != ArenaRef::kText || ref.index >= document_.texts_size()) continue;
      const auto& item = document_.texts(ref.index);
      if (item.item_case() != docv1::BaseTextItem::kListItem) continue;
      return item.list_item().enumerated();
    }
    return false;
  }

  // A float's captions (before it) or footnotes (after it), each as the
  // element `tag` holding its own text, the runs of an inline group, and
  // whatever else is nested under it (a field region in an otherwise empty
  // footnote), the last one level in. A satellite with none of these is
  // omitted. A linked caption takes the block form: an <href/> head
  // naming the normalized target, then the caption text as a bare text line.
  void render_satellites(const google::protobuf::RepeatedPtrField<docv1::RefItem>& refs,
                         const std::string& tag, int depth) {
    for (const auto& ref : refs) {
      const ArenaRef parsed = parse_ref(ref.ref());
      if (parsed.kind != ArenaRef::kText || parsed.index >= document_.texts_size()) continue;
      if (!consume(ref.ref())) continue;
      const auto& item = document_.texts(parsed.index);
      const auto* base = text_base(item);
      if (base == nullptr || excluded_layer(base->content_layer())) continue;
      const std::string head =
          base->has_hyperlink()
              ? "<href uri=\"" + escape_xml_attribute(normalized_uri(base->hyperlink())) + "\"/>"
              : std::string();
      ++satellite_depth_;
      render_host(item, base->text(), tag, "", depth, Nest::kAlways, true, head);
      --satellite_depth_;
    }
  }

  // A rich cell (docling's RichTableCell.ref) opens its element and renders
  // the referenced group's blocks, or the one picture it holds, inside it, one
  // indent deeper; the reference is consumed so nothing renders twice. Returns
  // false when the cell carries no usable reference, leaving the plain
  // single-line form to the caller.
  bool render_cell_blocks(const docv1::TableCell* cell, const std::string& tag,
                          const std::string& attributes, int depth) {
    if (!cell->has_ref()) return false;
    const ArenaRef ref = parse_ref(cell->ref().ref());
    if (ref.kind == ArenaRef::kPicture && ref.index < document_.pictures_size()) {
      const auto& picture = document_.pictures(ref.index);
      if (excluded_layer(picture.content_layer()) || !consume(cell->ref().ref())) return false;
      line(depth, "<" + tag + attributes + ">");
      if (!cell->text().empty()) line(depth + 1, escape_xml_text(cell->text()));
      render_picture(picture, depth + 1);
      line(depth, "</" + tag + ">");
      return true;
    }
    if (ref.kind != ArenaRef::kGroup || ref.index >= document_.groups_size()) {
      return false;
    }
    if (!consume(cell->ref().ref())) return false;
    const auto& group = document_.groups(ref.index);
    if (excluded_layer(group.content_layer())) return false;
    line(depth, "<" + tag + attributes + ">");
    render_group(group, depth + 1);
    line(depth, "</" + tag + ">");
    return true;
  }

  void render_table(const docv1::TableItem& table, int depth) {
    if (excluded_layer(table.content_layer())) return;
    if (!table.prov().empty()) note_item_page(table.prov(0).page_no(), depth);
    render_satellites(table.captions(), "caption", depth);
    render_grid(table, depth);
    render_satellites(table.footnotes(), "footnote", depth);
  }

  void render_grid(const docv1::TableItem& table, int depth) {
    const auto grid = table_grid(table.data(), grid_budget_);
    if (grid.empty()) return;
    size_t columns = 0;
    for (const auto& row : grid) columns = std::max(columns, row.size());
    line(depth, "<table>");
    std::vector<std::vector<bool>> covered(grid.size(), std::vector<bool>(columns, false));
    for (size_t row = 0; row < grid.size(); ++row) {
      line(depth + 1, "<tr>");
      for (size_t col = 0; col < grid[row].size(); ++col) {
        if (covered[row][col]) continue;
        const docv1::TableCell* cell = grid[row][col];
        if (cell == nullptr) {
          line(depth + 2, "<td></td>");
          continue;
        }
        const int row_span = std::max(cell->row_span(), 1);
        const int col_span = std::max(cell->col_span(), 1);
        for (size_t r = row; r < std::min(grid.size(), row + static_cast<size_t>(row_span)); ++r) {
          for (size_t c = col; c < std::min(columns, col + static_cast<size_t>(col_span)); ++c) {
            covered[r][c] = true;
          }
        }
        const bool header =
            cell->column_header() || cell->row_header() || cell->row_section();
        std::string attributes;
        if (row_span > 1) attributes += " rowspan=\"" + std::to_string(row_span) + "\"";
        if (col_span > 1) attributes += " colspan=\"" + std::to_string(col_span) + "\"";
        const std::string tag = header ? "th" : "td";
        if (render_cell_blocks(cell, tag, attributes, depth + 2)) continue;
        line(depth + 2, element(tag, attributes, cell->text()));
      }
      line(depth + 1, "</tr>");
    }
    line(depth, "</table>");
  }

  void render_picture(const docv1::PictureItem& picture, int depth) {
    if (excluded_layer(picture.content_layer())) return;
    if (!picture.prov().empty()) note_item_page(picture.prov(0).page_no(), depth);
    render_satellites(picture.captions(), "caption", depth);
    const std::string uri = picture_uri_ ? picture_uri_(picture) : std::string();
    const std::string open =
        uri.empty() ? std::string("<picture")
                    : "<picture uri=\"" + escape_xml_attribute(uri) + "\"";
    // A picture description rides as a nested description element.
    const std::string description = trimmed(picture_description(picture));
    if (description.empty()) {
      line(depth, open + "/>");
    } else {
      line(depth, open + ">");
      line(depth + 1, element("description", "", description));
      line(depth, "</picture>");
    }
    render_satellites(picture.footnotes(), "footnote", depth);
  }

  void consume_subtree(const std::string& raw) {
    if (const auto* children = children_of(raw)) {
      for (const auto& sub : *children) {
        if (consume(sub.ref())) consume_subtree(sub.ref());
      }
    }
  }

  void append_inline_group_turns(const docv1::GroupItem& group, std::vector<TrackCue>& cues) const {
    if (excluded_layer(group.content_layer()) || group.children().empty()) return;
    struct RawRun {
      const docv1::TrackSource* source = nullptr;
      std::string text;
    };
    std::vector<RawRun> runs;
    for (const auto& child : group.children()) {
      const ArenaRef ref = parse_ref(child.ref());
      if (ref.kind != ArenaRef::kText || ref.index >= document_.texts_size()) return;
      const auto* base = text_base(document_.texts(ref.index));
      if (base == nullptr || excluded_layer(base->content_layer())) return;
      const docv1::TrackSource* ts = first_track_source(base->source());
      if (ts == nullptr) return;
      if (!runs.empty() && same_timing(*runs.back().source, *ts) &&
          runs.back().source->voice() == ts->voice()) {
        runs.back().text.append(base->text());
      } else {
        runs.push_back(RawRun{ts, base->text()});
      }
    }
    for (auto& run : runs) {
      cues.push_back(TrackCue{start_ms_of(*run.source), end_ms_of(*run.source), nullptr,
                              run.source, std::move(run.text)});
    }
  }

  std::string text_cue_payload(const docv1::BaseTextItem& item, const docv1::TextItemBase& base) const {
    if (!base.text().empty()) return base.text();
    std::string combined;
    for (const auto& child : text_children(item)) {
      const ArenaRef ref = parse_ref(child.ref());
      if (ref.kind != ArenaRef::kGroup || ref.index >= document_.groups_size()) continue;
      const auto& group = document_.groups(ref.index);
      if (group.label() != docv1::GROUP_LABEL_INLINE || excluded_layer(group.content_layer())) {
        continue;
      }
      for (const auto& run_ref : group.children()) {
        const ArenaRef run_parsed = parse_ref(run_ref.ref());
        if (run_parsed.kind != ArenaRef::kText || run_parsed.index >= document_.texts_size()) {
          continue;
        }
        const auto* run_base = text_base(document_.texts(run_parsed.index));
        if (run_base != nullptr && !excluded_layer(run_base->content_layer())) {
          combined.append(run_base->text());
        }
      }
    }
    return combined;
  }

  std::vector<TrackCue> collect_track_cues(const docv1::TrackItem& track) {
    std::set<std::string> satellite_refs;
    for (const auto& ref : track.captions()) satellite_refs.insert(ref.ref());
    for (const auto& ref : track.footnotes()) satellite_refs.insert(ref.ref());
    std::vector<TrackCue> cues;
    for (const auto& child : track.children()) {
      if (satellite_refs.contains(child.ref()) || claimed(child.ref()) || !consume(child.ref())) {
        continue;
      }
      consume_subtree(child.ref());
      const ArenaRef ref = parse_ref(child.ref());
      if (ref.kind == ArenaRef::kPicture && ref.index < document_.pictures_size()) {
        const auto& picture = document_.pictures(ref.index);
        if (excluded_layer(picture.content_layer())) continue;
        const docv1::TrackSource* ts = first_track_source(picture.source());
        if (ts != nullptr) {
          cues.push_back(
              TrackCue{start_ms_of(*ts), end_ms_of(*ts), &picture, nullptr, {}});
        }
      } else if (ref.kind == ArenaRef::kText && ref.index < document_.texts_size()) {
        const auto& item = document_.texts(ref.index);
        const auto* base = text_base(item);
        if (base == nullptr || excluded_layer(base->content_layer())) continue;
        const docv1::TrackSource* ts = first_track_source(base->source());
        if (ts != nullptr) {
          cues.push_back(TrackCue{start_ms_of(*ts), end_ms_of(*ts), nullptr, ts,
                                  text_cue_payload(item, *base)});
        }
      } else if (ref.kind == ArenaRef::kGroup && ref.index < document_.groups_size()) {
        const auto& group = document_.groups(ref.index);
        if (group.label() == docv1::GROUP_LABEL_INLINE) {
          append_inline_group_turns(group, cues);
        }
      }
    }
    return cues;
  }

  void emit_timestamp_tokens(long long total_ms, int depth) {
    if (total_ms < 0) total_ms = 0;
    const long long hours = total_ms / 3600000;
    const long long minutes = (total_ms / 60000) % 60;
    const long long seconds = (total_ms / 1000) % 60;
    const long long msecs = total_ms % 1000;
    if (hours > 0) line(depth, "<hours value=\"" + std::to_string(hours) + "\"/>");
    if (minutes > 0) line(depth, "<minutes value=\"" + std::to_string(minutes) + "\"/>");
    line(depth, "<seconds value=\"" + std::to_string(seconds) + "\"/>");
    if (msecs > 0) line(depth, "<msecs value=\"" + std::to_string(msecs) + "\"/>");
  }

  void render_track(const docv1::TrackItem& track, int depth) {
    if (excluded_layer(track.content_layer())) return;
    if (!track.prov().empty()) note_item_page(track.prov(0).page_no(), depth);
    render_satellites(track.captions(), "caption", depth);

    const std::string cover_uri =
        track.has_image() ? image_uri(track.image()) : std::string();
    const std::vector<TrackCueBlock> blocks = group_track_cue_blocks(collect_track_cues(track));
    if (cover_uri.empty() && blocks.empty()) {
      line(depth, "<track/>");
      render_satellites(track.footnotes(), "footnote", depth);
      return;
    }

    line(depth, "<track>");
    if (!cover_uri.empty()) {
      line(depth + 1, "<cover>");
      line(depth + 2, "<src uri=\"" + escape_xml_attribute(cover_uri) + "\"/>");
      line(depth + 1, "</cover>");
    }
    for (const auto& block : blocks) {
      line(depth + 1, "<bdiv/>");
      // An untimed cue block (DocLang 0.11) has no timestamp tokens.
      if (block.start_ms.has_value()) {
        emit_timestamp_tokens(*block.start_ms, depth + 1);
        if (block.end_ms.has_value() && *block.end_ms > *block.start_ms) {
          emit_timestamp_tokens(*block.end_ms, depth + 1);
        }
      }
      if (block.frame != nullptr) {
        const std::string furi =
            picture_uri_ ? picture_uri_(*block.frame)
                         : (block.frame->has_image() ? image_uri(block.frame->image())
                                                     : std::string());
        if (furi.empty()) {
          line(depth + 1, "<frame/>");
        } else {
          line(depth + 1, "<frame>");
          line(depth + 2, "<src uri=\"" + escape_xml_attribute(furi) + "\"/>");
          line(depth + 1, "</frame>");
        }
      }
      for (size_t idx = 0; idx < block.turns.size(); ++idx) {
        const TrackTurn& turn = block.turns[idx];
        if (turn.source != nullptr && turn.source->has_voice() &&
            !turn.source->voice().empty()) {
          line(depth + 1, element("voice", "", turn.source->voice()));
        } else if (idx > 0) {
          line(depth + 1, "<voice></voice>");
        }
        if (has_edge_ascii_whitespace(turn.text)) {
          line(depth + 1, element("content", "", turn.text));
        } else if (!turn.text.empty()) {
          line(depth + 1, escape_xml_text(turn.text));
        }
      }
    }
    line(depth, "</track>");
    render_satellites(track.footnotes(), "footnote", depth);
  }
};

}  // namespace

namespace render {

std::string render_doclang_markup(const docv1::Document& document, bool include_namespace,
                                  bool add_page_breaks, const PictureUri& picture_uri,
                                  parsev1::RenderOmissions* omissions) {
  DoclangRenderer renderer(document, include_namespace, add_page_breaks, picture_uri);
  std::string markup = renderer.render();
  renderer.report_omissions(omissions);
  return markup;
}

}  // namespace render

std::string render_doclang(const docv1::Document& document) {
  return render_doclang(document, DoclangOptions{});
}

std::string render_doclang(const docv1::Document& document, const DoclangOptions& options) {
  return render_doclang(document, options, nullptr);
}

std::string render_doclang(const docv1::Document& document, const DoclangOptions& options,
                           parsev1::RenderOmissions* omissions) {
  using Mode = DoclangOptions::ImageMode;
  // docling-core's export_to_doclang default.
  const Mode mode = options.image_mode.value_or(Mode::kPlaceholder);
  render::PictureUri picture_uri;
  switch (mode) {
    case Mode::kPlaceholder:
      // No source on the picture element.
      break;
    case Mode::kReferenced:
      // The picture's existing image uri, whatever it is; bytes it holds
      // in ImageRef.data are spelled as a data: URI.
      picture_uri = [](const docv1::PictureItem& picture) {
        return picture.has_image() ? image_uri(picture.image()) : std::string();
      };
      break;
    case Mode::kEmbedded:
      // The existing uri when there is one (docling writes it as is, data
      // URI or not), otherwise the picture cropped out of its page image.
      picture_uri = [&document](const docv1::PictureItem& picture) {
        if (picture.has_image()) {
          if (std::string uri = image_uri(picture.image()); !uri.empty()) return uri;
        }
        const auto png = render::crop_picture_png(document, picture);
        return png.has_value() ? render::png_data_uri(*png) : std::string();
      };
      break;
  }
  return render::render_doclang_markup(document, options.include_namespace,
                                       options.add_page_breaks.value_or(false), picture_uri,
                                       omissions);
}

}  // namespace grparse
