// The Markdown renderer behind render_markdown, the per-item emission half:
// what one text, table, picture or meta block reads as. The structural half
// (reference resolution, the exclusion sets, the pre-order walk, and the
// group, list and inline-group shapes) lives in markdown_walk.h, which
// reaches this class through the `serialize` seam. Semantics documented on
// the declaration in include/grparse/document_render.h.
//
// The walk is a port of the reference Markdown serializer: a pre-order pass
// over the body tree where each node is serialized once (a group consumes its
// subtree, everything else leaves its children to the pass), block results
// join with a blank line, and list groups join with a single newline plus a
// four-space indent per nesting level. The reference is driven with its own
// default parameters throughout:
//
//   body content layer only, the export label vocabulary, no page slicing,
//   formatting and hyperlinks on, caption delimiter " ", placeholder image
//   mode with "<!-- image -->", chart tables on, indent 4, no wrap width, no
//   page-break placeholder, HTML escaping on, underscore escaping on, meta
//   and annotation sections unmarked, automatic original-list-marker mode
//   with marker validation, fenced code blocks, padded (non-compact) tables,
//   picture classification included, pictures not traversed.
//
// Two upstream facts shape the port. First, the reference reaches a document
// through its model layer, which normalizes on load; render_markdown applies
// the shared load normalization (src/render/load_normalization.h) so it
// starts from the same tree. Only the list-item migration can change
// Markdown, so the box clamping is skipped. Second, the model layer treats
// a table's cell grid as derived from the flat cell list and rebuilds picture
// and table annotations from `meta`; the wire `grid` and `annotations`
// projections are therefore not read here.
#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <google/protobuf/struct.pb.h>

#include "grparse/document_render.h"
#include "grparse/image_ref.h"
#include "load_normalization.h"
#include "markdown_text.h"
#include "markdown_walk.h"
#include "meta_repr.h"
#include "renderer_base.h"
#include "table_markdown.h"
#include "text_class.h"
#include "value_repr.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace grparse {
namespace {

using namespace grparse::render;

constexpr std::string_view kImagePlaceholder = "<!-- image -->";
constexpr std::string_view kFormulaPlaceholder = "<!-- formula-not-decoded -->";
constexpr std::string_view kMissingKeyValue = "<!-- missing-key-value-item -->";
constexpr std::string_view kMissingForm = "<!-- missing-form-item -->";
constexpr std::string_view kCaptionDelim = " ";

class MarkdownRenderer : public MarkdownWalk {
 public:
  MarkdownRenderer(const docv1::Document& document, const MarkdownOptions& options)
      : MarkdownWalk(document),
        compact_tables_(options.compact_tables),
        image_export_mode_(options.image_export_mode),
        caption_placement_(options.caption_placement),
        html_formatting_fallback_(options.html_formatting_fallback) {
    if (options.page_break_placeholder.has_value()) {
      set_page_break_placeholder(*options.page_break_placeholder);
    }
  }

  using RendererBase::report_omissions;

  std::string render() {
    std::vector<std::string> parts;
    consumed_.insert("#/body");
    parts.push_back(join(part_texts(get_parts("#/body", 0, false)), "\n\n"));
    if (document_.body().has_meta()) {
      parts.push_back(serialize_meta(document_.body().meta()));
    }
    return join(parts, "\n\n");
  }

 private:
  const bool compact_tables_;
  const MarkdownOptions::ImageExportMode image_export_mode_;
  const MarkdownOptions::CaptionPlacement caption_placement_;
  const bool html_formatting_fallback_;

  // How the table formatter resolves a cell that points at another item.
  CellTextResolver cell_resolver() {
    return [this](const std::string& ref) { return rich_cell_text(ref); };
  }

  // The first document item a part covers wins; a later one never overwrites
  // it, and a caller that asked for no span is left alone.
  static void claim_span(std::string* first_span, const std::string& span) {
    if (first_span != nullptr && first_span->empty()) *first_span = span;
  }

  std::string serialize(const std::string& ref, int list_level,
                        bool inline_scope, std::string* first_span) override {
    consumed_.insert(ref);
    if (const auto* group = group_at(ref)) {
      return serialize_group(ref, *group, list_level, inline_scope, first_span);
    }
    if (const auto* text = text_at(ref)) {
      return serialize_text_node(ref, *text, inline_scope, first_span);
    }
    if (const auto* table = table_at(ref)) {
      return serialize_table_node(ref, *table, first_span);
    }
    if (const auto* picture = picture_at(ref)) {
      return serialize_picture_node(ref, *picture, first_span);
    }
    if (const auto* track = track_at(ref)) {
      return serialize_track_node(ref, *track, list_level, inline_scope, first_span);
    }
    return serialize_graph_node(ref, first_span);
  }

  std::string serialize_group(const std::string& ref, const docv1::GroupItem& group,
                              int list_level, bool inline_scope,
                              std::string* first_span) {
    std::vector<std::string> parts;
    // A group is not a document item, so it never covers a span itself; its
    // span is the first one its content covers.
    parts.push_back(
        serialize_group_content(ref, group, list_level, inline_scope, first_span));
    if (group.has_meta() && !excluded(ref)) {
      parts.push_back(serialize_meta(group.meta()));
    }
    return join(parts, "\n\n");
  }

  std::string serialize_text_node(const std::string& ref,
                                  const docv1::BaseTextItem& text,
                                  bool inline_scope, std::string* first_span) {
    // A caption or footnote renders through the item that claims it, meta
    // included.
    if (caption_refs_.contains(ref) || footnote_refs_.contains(ref)) {
      return std::string();
    }
    std::vector<std::string> parts;
    std::string body;
    if (!excluded(ref)) {
      std::string body_span;
      body = serialize_text(ref, text, inline_scope, &body_span);
      claim_span(first_span, body_span);
    }
    parts.push_back(std::move(body));
    const std::size_t before = parts.size();
    append_text_meta(text, ref, &parts);
    if (parts.size() > before && !parts.back().empty()) claim_span(first_span, ref);
    return join(parts, "\n\n");
  }

  std::string serialize_table_node(const std::string& ref,
                                   const docv1::TableItem& table,
                                   std::string* first_span) {
    std::vector<std::string> parts;
    std::string body_span;
    parts.push_back(serialize_table(ref, table, false, &body_span));
    claim_span(first_span, body_span);
    if (table.has_meta() && !excluded(ref)) {
      parts.push_back(serialize_meta_floating(table.meta()));
      if (!parts.back().empty()) claim_span(first_span, ref);
    }
    return join(parts, "\n\n");
  }

  std::string serialize_picture_node(const std::string& ref,
                                     const docv1::PictureItem& picture,
                                     std::string* first_span) {
    std::vector<std::string> parts;
    std::string body_span;
    parts.push_back(serialize_picture(ref, picture, &body_span));
    claim_span(first_span, body_span);
    if (picture.has_meta() && !excluded(ref)) {
      parts.push_back(serialize_picture_meta(picture.meta()));
      if (!parts.back().empty()) claim_span(first_span, ref);
    }
    return join(parts, "\n\n");
  }

  std::string serialize_track_node(const std::string& ref,
                                   const docv1::TrackItem& track, int list_level,
                                   bool inline_scope, std::string* first_span) {
    std::vector<std::string> parts;
    std::string caption_span;
    const std::string captions = serialize_captions(track.captions(), &caption_span);
    const bool after = caption_goes_after(track.prov(), track.captions(), false);
    if (!after && !captions.empty()) {
      parts.push_back(captions);
      claim_span(first_span, caption_span);
    }
    if (!excluded(ref)) {
      if (track.has_image()) {
        parts.push_back(item_image_markdown(track.image()));
        claim_span(first_span, ref);
      }
      const auto child_parts = get_parts(ref, list_level, inline_scope);
      for (const auto& part : child_parts) {
        if (!part.text.empty()) parts.push_back(part.text);
      }
      if (const std::string span = first_part_span(child_parts); !span.empty()) {
        claim_span(first_span, span);
      } else {
        claim_span(first_span, ref);
      }
    }
    parts.push_back(serialize_footnotes(track.footnotes()));
    if (after && !captions.empty()) parts.push_back(captions);
    if (track.has_meta() && !excluded(ref)) {
      parts.push_back(serialize_meta_floating(track.meta()));
      if (!parts.back().empty()) claim_span(first_span, ref);
    }
    return join(parts, "\n\n");
  }

  // The key-value and form arenas have no Markdown rendering of their own and
  // stand in with a placeholder; field regions and field items serialize to
  // nothing, their children being reached by the walk instead.
  std::string serialize_graph_node(const std::string& ref,
                                   std::string* first_span) {
    const ArenaRef parsed = parse_ref(ref);
    std::vector<std::string> parts;
    const docv1::FloatingMeta* meta = nullptr;
    if (parsed.kind == ArenaRef::kKeyValue &&
        parsed.index < document_.key_value_items_size()) {
      const auto& item = document_.key_value_items(parsed.index);
      if (excluded(ref)) return std::string();
      parts.emplace_back(kMissingKeyValue);
      if (item.has_meta()) meta = &item.meta();
    } else if (parsed.kind == ArenaRef::kForm &&
               parsed.index < document_.form_items_size()) {
      const auto& item = document_.form_items(parsed.index);
      if (excluded(ref)) return std::string();
      parts.emplace_back(kMissingForm);
      if (item.has_meta()) meta = &item.meta();
    } else {
      return std::string();
    }
    claim_span(first_span, ref);
    if (meta != nullptr) parts.push_back(serialize_meta_floating(*meta));
    return join(parts, "\n\n");
  }

  void append_text_meta(const docv1::BaseTextItem& text, const std::string& ref,
                        std::vector<std::string>* parts) {
    if (excluded(ref)) return;
    if (text.item_case() == docv1::BaseTextItem::kCode) {
      if (text.code().has_meta()) {
        parts->push_back(serialize_meta_floating(text.code().meta()));
      }
      return;
    }
    const auto* base = text_base(text);
    if (base != nullptr && base->has_meta()) {
      parts->push_back(serialize_meta(base->meta()));
    }
  }

  // -- text items -----------------------------------------------------------

  std::string post_process(const std::string& text, bool escape_html_chars,
                           bool escape_underscore_chars,
                           const docv1::Formatting* formatting,
                           const std::string* hyperlink) {
    std::string out = text;
    if (escape_underscore_chars) out = escape_underscores(out);
    if (escape_html_chars) out = escape_html_text(out);
    if (formatting != nullptr) {
      if (formatting->bold()) out = "**" + out + "**";
      if (formatting->italic()) out = "*" + out + "*";
      if (formatting->strikethrough()) out = "~~" + out + "~~";
      const auto fallback = [this](const std::string& body, std::string_view tag) {
        if (!html_formatting_fallback_) return body;
        return "<" + std::string(tag) + ">" + body + "</" + std::string(tag) + ">";
      };
      if (formatting->underline()) out = fallback(out, "u");
      if (formatting->script() == docv1::SCRIPT_SUB) out = fallback(out, "sub");
      if (formatting->script() == docv1::SCRIPT_SUPER) out = fallback(out, "sup");
    }
    // An unsafe scheme keeps only the text; a kept destination is encoded so
    // it cannot end the link early (docling-core #920).
    if (hyperlink != nullptr) {
      const std::string uri = normalized_uri(*hyperlink);
      if (is_safe_hyperlink(uri)) out = "[" + out + "](" + markdown_link_destination(uri) + ")";
    }
    return out;
  }

  // Returns the leading inline group that holds `base`'s text when `base`'s
  // own text is empty: any item whose sole child is an inline group, or a
  // title, section header, or list item whose first child is an inline group.
  std::string inline_content_group(const std::string& ref, const docv1::TextItemBase& base,
                                   TextClass kind) const {
    if (!base.text().empty()) return std::string();
    const auto children = children_of(ref);
    if (children.empty()) return std::string();
    if (children.size() > 1 && kind != TextClass::kTitle &&
        kind != TextClass::kSectionHeader && kind != TextClass::kListItem) {
      return std::string();
    }
    return is_inline_group(children.front()) ? children.front() : std::string();
  }

  static std::string collapse_hard_breaks(std::string text) {
    std::size_t pos = 0;
    while ((pos = text.find("  \n", pos)) != std::string::npos) {
      text.replace(pos, 3, "\n");
      ++pos;
    }
    return heading_line_breaks(std::move(text));
  }

  // The box a checkbox label is written with; empty for any other label.
  static std::string_view task_box(const docv1::TextItemBase& base) {
    if (base.label() == docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED) return "- [x] ";
    if (base.label() == docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED) return "- [ ] ";
    return {};
  }

  // The text without the mark at its start that says the same as the box.
  static std::string without_mark(const std::string& text, std::string_view box) {
    for (const std::string_view mark : {"☐", "☑", "☒"}) {
      if (!text.starts_with(mark) || (mark == "☐") != (box == "- [ ] ")) continue;
      std::string_view rest = std::string_view(text).substr(mark.size());
      // The no-break and the wide space are blanks here as well.
      for (bool blank = true; blank;) {
        blank = false;
        for (const std::string_view space : {" ", "\t", "\u00a0", "\u3000"}) {
          if (!rest.starts_with(space)) continue;
          rest.remove_prefix(space.size());
          blank = true;
        }
      }
      return std::string(rest);
    }
    return text;
  }

  // The item's own text, or the rendering of its leading inline group; the
  // text of a checkbox comes without its mark. `pending` reports whether
  // post-processing still has to run over the result.
  std::string text_content(const std::string& ref, const docv1::TextItemBase& base,
                           TextClass kind, bool* pending, bool* used_inline_group) {
    std::string text = base.text();
    *pending = true;
    *used_inline_group = false;
    const std::string child_group = inline_content_group(ref, base, kind);
    if (!child_group.empty()) {
      text = consume(child_group) ? serialize(child_group, 0, false, nullptr) : std::string();
      if (kind == TextClass::kTitle || kind == TextClass::kSectionHeader) {
        text = collapse_hard_breaks(std::move(text));
      }
      *pending = false;
      *used_inline_group = true;
    }
    const std::string_view box = task_box(base);
    return box.empty() ? text : without_mark(text, box);
  }

  // The title, section-header and list-item shapes: the line-break rule and
  // the post-processing run first, then the marker or the "#" run goes on.
  std::string headed_part(const std::string& ref, const docv1::BaseTextItem& item,
                          TextClass kind, std::string text, bool* pending,
                          const docv1::Formatting* formatting,
                          const std::string* hyperlink, std::string* content_indent) {
    if (*pending) {
      text = kind == TextClass::kListItem ? md_line_breaks(text)
                                          : heading_line_breaks(text);
      text = post_process(text, true, true, formatting, hyperlink);
      *pending = false;
    }
    if (kind == TextClass::kListItem) {
      const std::string prefix = list_item_prefix(ref, item);
      if (content_indent != nullptr && !prefix.empty()) {
        content_indent->assign(prefix.size() + 1, ' ');
      }
      return prefix.empty() ? text : prefix + " " + text;
    }
    if (kind == TextClass::kTitle) return "# " + text;
    const int level = std::max(item.section_header().level(), 1);
    return std::string(static_cast<std::size_t>(level) + 1, '#') + " " + text;
  }

  void append_list_continuations(const std::string& ref, const std::string& content_indent,
                                 std::vector<std::string>* res_parts) {
    const auto children = children_of(ref);
    const bool sublists_only = std::ranges::all_of(children, [this](const std::string& c) {
      return consumed_.contains(c) || is_list_group(c);
    });
    if (sublists_only) return;
    for (const auto& part : get_parts(ref, 0, false)) {
      res_parts->push_back(indent_lines(part.text, content_indent));
    }
  }

  std::string serialize_text(const std::string& ref,
                             const docv1::BaseTextItem& item, bool inline_scope,
                             std::string* first_span) {
    const TextClass kind = classify_text(item);
    if (kind == TextClass::kCode) {
      return serialize_code(ref, item, inline_scope, first_span);
    }

    const auto* base = text_base(item);
    if (base == nullptr) return std::string();
    const docv1::Formatting* formatting =
        base->has_formatting() ? &base->formatting() : nullptr;
    const std::string* hyperlink =
        base->has_hyperlink() ? &base->hyperlink() : nullptr;

    bool processing_pending = true;
    bool used_inline_group = false;
    std::string text =
        text_content(ref, *base, kind, &processing_pending, &used_inline_group);
    std::string_view box = task_box(*base);

    std::string text_part;
    std::string content_indent;
    bool escape_html_chars = true;
    bool escape_underscore_chars = true;
    if (kind == TextClass::kListItem || kind == TextClass::kTitle ||
        kind == TextClass::kSectionHeader) {
      text.insert(0, std::exchange(box, {}));
      text_part = headed_part(ref, item, kind, text, &processing_pending, formatting,
                              hyperlink, &content_indent);
    } else if (kind == TextClass::kFormula) {
      escape_html_chars = false;
      escape_underscore_chars = false;
      if (!text.empty()) {
        text_part = inline_scope ? "$" + text + "$" : "$$" + text + "$$";
      } else if (!base->orig().empty()) {
        text_part = std::string(kFormulaPlaceholder);
      }
    } else {
      text_part = md_line_breaks(text);
    }

    std::vector<std::string> res_parts;
    if (!text_part.empty()) {
      res_parts.push_back(text_part);
      *first_span = ref;
    }
    if (kind == TextClass::kListItem) {
      append_list_continuations(ref, content_indent, &res_parts);
    }
    const std::string_view sep = inline_scope ? " " : "\n\n";
    std::string out;
    if (kind == TextClass::kListItem && res_parts.size() > 1) {
      const std::string_view first_sep =
          (!text_part.empty() && !used_inline_group && base->text().empty()) ? "\n" : sep;
      std::vector<std::string> tail(res_parts.begin() + 1, res_parts.end());
      out = res_parts.front() + std::string(first_sep) + join(tail, sep) + "\n";
    } else {
      out = join(res_parts, sep);
    }
    if (processing_pending && (box.empty() || !out.empty())) {
      out = post_process(out, escape_html_chars, escape_underscore_chars, formatting,
                         hyperlink);
    }
    // The box stands before the marks of a bold or linked text, or it is none.
    if (!box.empty()) {
      out.insert(0, box);
      *first_span = ref;
    }
    return out;
  }

  // A fence longer than any backtick run inside, and at least three.
  static std::string code_fence(const std::string& text, std::string_view lang) {
    const int length = std::max(3, longest_backtick_run(text) + 1);
    const std::string fence(static_cast<std::size_t>(length), '`');
    return fence + std::string(lang) + "\n" + text + "\n" + fence;
  }

  // A code item reaches the renderer two ways: through its own variant, or
  // through the generic text arm carrying a code label, which the model
  // rebuilds into a code item with the base fields and no captions.
  std::string serialize_code(const std::string& ref, const docv1::BaseTextItem& item,
                             bool inline_scope, std::string* first_span) {
    const bool own_variant = item.item_case() == docv1::BaseTextItem::kCode;
    const auto* base = own_variant ? nullptr : text_base(item);
    if (!own_variant && base == nullptr) return std::string();
    const std::string& text = own_variant ? item.code().text() : base->text();
    const bool has_formatting =
        own_variant ? item.code().has_formatting() : base->has_formatting();
    const docv1::Formatting* formatting =
        !has_formatting            ? nullptr
        : own_variant              ? &item.code().formatting()
                                   : &base->formatting();
    const bool has_hyperlink =
        own_variant ? item.code().has_hyperlink() : base->has_hyperlink();
    const std::string* hyperlink =
        !has_hyperlink ? nullptr
        : own_variant  ? &item.code().hyperlink()
                       : &base->hyperlink();
    // Inline code, and any code carrying a hyperlink, uses a code span whose
    // delimiter no backtick run inside can close. A block uses a fence.
    const bool backticks = inline_scope || hyperlink != nullptr;
    const std::string lang =
        own_variant ? code_export_language(item.code()) : std::string();
    std::vector<std::string> res_parts;
    res_parts.push_back(backticks ? inline_code_span(text) : code_fence(text, lang));
    *first_span = ref;
    if (own_variant) {
      const std::string footnotes = serialize_footnotes(item.code().footnotes());
      if (!footnotes.empty()) res_parts.push_back(footnotes);
      const std::string captions = serialize_captions(item.code().captions());
      if (!captions.empty()) {
        if (caption_goes_after(item.code().prov(), item.code().captions(), true)) {
          res_parts.push_back(captions);
        } else {
          res_parts.insert(res_parts.begin(), captions);
        }
      }
    }
    return post_process(join(res_parts, inline_scope ? " " : "\n\n"), false, false,
                        formatting, hyperlink);
  }

  // -- captions -------------------------------------------------------------

  // Vertical center in top-left page space. Unset origin with no raw label
  // is top-left, matching the document model's default. An origin this
  // renderer cannot place returns nullopt so the caller keeps standard order.
  std::optional<double> center_y(const docv1::ProvenanceItem& prov) const {
    if (!prov.has_bbox()) return std::nullopt;
    const docv1::BoundingBox& bbox = prov.bbox();
    const std::string& raw = bbox.coord_origin_raw();
    const auto origin = bbox.coord_origin();
    bool top_left = false;
    bool bottom_left = false;
    if (origin == docv1::COORD_ORIGIN_TOPLEFT) {
      top_left = raw.empty() || raw == "TOPLEFT";
    } else if (origin == docv1::COORD_ORIGIN_BOTTOMLEFT) {
      bottom_left = raw.empty() || raw == "BOTTOMLEFT";
    } else if (origin == docv1::COORD_ORIGIN_UNSPECIFIED) {
      if (raw.empty() || raw == "TOPLEFT") top_left = true;
      else if (raw == "BOTTOMLEFT") bottom_left = true;
    }
    if (!top_left && !bottom_left) return std::nullopt;
    double t = bbox.t();
    double b = bbox.b();
    if (bottom_left) {
      const auto page = document_.pages().find(prov.page_no());
      if (page == document_.pages().end() || !page->second.has_size()) {
        return std::nullopt;
      }
      const double height = page->second.size().height();
      t = height - t;
      b = height - b;
    }
    return (t + b) / 2.0;
  }

  const google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>* text_prov(
      const docv1::BaseTextItem& item) const {
    if (item.item_case() == docv1::BaseTextItem::kCode) return &item.code().prov();
    const auto* base = text_base(item);
    if (base == nullptr) return nullptr;
    return &base->prov();
  }

  // True when every caption is centered strictly below the item. nullopt
  // when the position cannot be determined.
  std::optional<bool> captions_below(
      const google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>& item_prov,
      const google::protobuf::RepeatedPtrField<docv1::RefItem>& captions) const {
    if (item_prov.empty() || captions.empty()) return std::nullopt;
    const auto item_y = center_y(item_prov.Get(0));
    if (!item_y.has_value()) return std::nullopt;
    bool any = false;
    bool all_below = true;
    for (const auto& ref : captions) {
      const auto* text = text_at(ref.ref());
      if (text == nullptr) continue;
      const auto* provs = text_prov(*text);
      if (provs == nullptr) return std::nullopt;
      const docv1::ProvenanceItem* match = nullptr;
      for (const auto& prov : *provs) {
        if (prov.page_no() == item_prov.Get(0).page_no()) {
          match = &prov;
          break;
        }
      }
      if (match == nullptr) return std::nullopt;
      const auto caption_y = center_y(*match);
      if (!caption_y.has_value()) return std::nullopt;
      any = true;
      if (!(*caption_y > *item_y)) all_below = false;
    }
    if (!any) return std::nullopt;
    return all_below;
  }

  bool caption_goes_after(
      const google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>& item_prov,
      const google::protobuf::RepeatedPtrField<docv1::RefItem>& captions,
      bool standard_after) const {
    if (caption_placement_ == MarkdownOptions::CaptionPlacement::kLayout) {
      const auto below = captions_below(item_prov, captions);
      if (below.has_value()) return *below;
    }
    return standard_after;
  }

  std::string serialize_captions(
      const google::protobuf::RepeatedPtrField<docv1::RefItem>& captions,
      std::string* first_span = nullptr) {
    std::vector<std::string> texts;
    for (const auto& ref : captions) {
      const auto* text = text_at(ref.ref());
      if (text == nullptr || excluded(ref.ref())) continue;
      if (first_span != nullptr && first_span->empty()) *first_span = ref.ref();
      if (text->item_case() == docv1::BaseTextItem::kCode) {
        texts.push_back(text->code().text());
        continue;
      }
      const auto* base = text_base(*text);
      if (base != nullptr) texts.push_back(base->text());
    }
    std::string joined;
    for (std::size_t i = 0; i < texts.size(); ++i) {
      if (i != 0) joined.append(kCaptionDelim);
      joined.append(texts[i]);
    }
    return post_process(joined, true, true, nullptr, nullptr);
  }

  // docling-core's serialize_footnotes: each footnote's text (excluded ones
  // skipped), one paragraph each, post-processed like the captions. Placed
  // after the item's body and before a caption that goes after it.
  std::string serialize_footnotes(
      const google::protobuf::RepeatedPtrField<docv1::RefItem>& footnotes) {
    std::string joined;
    bool any = false;
    for (const auto& ref : footnotes) {
      const auto* text = text_at(ref.ref());
      if (text == nullptr || excluded(ref.ref())) continue;
      const auto* base = text_base(*text);
      const std::string& own = text->item_case() == docv1::BaseTextItem::kCode ? text->code().text()
                               : base != nullptr ? base->text()
                                                 : std::string();
      if (any) joined.append("\n\n");
      joined.append(own);
      any = true;
    }
    return post_process(joined, true, true, nullptr, nullptr);
  }

  // -- tables ---------------------------------------------------------------

  std::string serialize_table(const std::string& ref, const docv1::TableItem& table,
                              bool nested_in_table,
                              std::string* first_span = nullptr) {
    if (nested_in_table) {
      mark_subtree_visited(ref);
      return collect_subtree_text(ref);
    }
    std::vector<std::string> parts;
    std::string caption_span;
    const std::string captions = serialize_captions(table.captions(), &caption_span);
    const bool after = caption_goes_after(table.prov(), table.captions(), false);
    if (!after) {
      parts.push_back(captions);
      if (!parts.back().empty() && first_span != nullptr) *first_span = caption_span;
    }
    if (!excluded(ref)) {
      parts.push_back(render::table_markdown(table.data(), cell_resolver(), grid_budget_, compact_tables_));
      if (!parts.back().empty() && first_span != nullptr && first_span->empty()) {
        *first_span = ref;
      }
    }
    // Footnotes render even when the table itself is excluded, as the
    // captions do (docling-core #675).
    parts.push_back(serialize_footnotes(table.footnotes()));
    if (after && !captions.empty()) parts.push_back(captions);
    return join(parts, "\n\n");
  }

  // A cell that points at another item renders that item, with a nested
  // table flattened to its text so the row stays intact.
  std::string rich_cell_text(const std::string& ref) {
    if (const auto* table = table_at(ref)) return serialize_table(ref, *table, true);
    consume(ref);
    return serialize(ref, 0, false, nullptr);
  }

  void mark_subtree_visited(const std::string& ref) {
    if (!consume(ref)) return;
    for (const auto& child : children_of(ref)) mark_subtree_visited(child);
  }

  std::string collect_subtree_text(const std::string& ref) const {
    std::vector<std::string> parts;
    if (const auto* table = table_at(ref)) {
      for (const auto& cell : table->data().table_cells()) {
        if (cell.has_ref() && !cell.ref().ref().empty()) {
          const std::string cell_text = collect_subtree_text(cell.ref().ref());
          if (!cell_text.empty()) parts.push_back(cell_text);
        } else if (!cell.text().empty()) {
          parts.push_back(cell.text());
        }
      }
      return join(parts, " ");
    }
    if (const auto* text = text_at(ref)) {
      const auto* base = text_base(*text);
      const std::string& own =
          text->item_case() == docv1::BaseTextItem::kCode ? text->code().text()
          : base != nullptr                               ? base->text()
                                                          : std::string();
      if (!own.empty()) parts.push_back(own);
    }
    for (const auto& child : children_of(ref)) {
      const std::string child_text = collect_subtree_text(child);
      if (!child_text.empty()) parts.push_back(child_text);
    }
    // Inline runs carry their own boundary whitespace. Every other node
    // joins its pieces with a single space.
    return join(parts, is_inline_group(ref) ? "" : " ");
  }

  // -- pictures -------------------------------------------------------------

  std::string serialize_picture(const std::string& ref,
                                const docv1::PictureItem& picture,
                                std::string* first_span) {
    std::vector<std::string> parts;
    std::string caption_span;
    const std::string captions = serialize_captions(picture.captions(), &caption_span);
    const bool after = caption_goes_after(picture.prov(), picture.captions(), false);
    if (!after && !captions.empty()) {
      parts.push_back(captions);
      *first_span = caption_span;
    }
    if (!excluded(ref)) {
      parts.emplace_back(picture_image_markdown(picture));
      if (first_span->empty()) *first_span = ref;
    }
    parts.push_back(serialize_footnotes(picture.footnotes()));
    if (after && !captions.empty()) parts.push_back(captions);
    return join(parts, "\n\n");
  }

  std::string item_image_markdown(const docv1::ImageRef& image) const {
    if (image_export_mode_ == MarkdownOptions::ImageExportMode::kPlaceholder) {
      return std::string(kImagePlaceholder);
    }
    const std::string uri = image_uri(image);
    if (uri.empty()) return std::string(kImagePlaceholder);
    return "![](" + markdown_link_destination(uri) + ")";
  }

  std::string picture_image_markdown(const docv1::PictureItem& picture) const {
    if (!picture.has_image()) return std::string(kImagePlaceholder);
    return item_image_markdown(picture.image());
  }

  // -- meta -----------------------------------------------------------------

  std::string serialize_meta(const docv1::BaseMeta& meta) {
    std::vector<std::string> parts;
    append_base_meta(meta, &parts);
    append_custom_fields(meta.custom_fields(), &parts);
    return join(parts, "\n\n");
  }

  std::string serialize_meta_floating(const docv1::FloatingMeta& meta) {
    std::vector<std::string> parts;
    append_inherited_meta(meta, &parts);
    if (meta.has_description() && !meta.description().text().empty()) {
      parts.push_back(meta.description().text());
    }
    append_custom_fields(meta.custom_fields(), &parts);
    return join(parts, "\n\n");
  }

  std::string serialize_picture_meta(const docv1::PictureMeta& meta) {
    std::vector<std::string> parts;
    append_inherited_meta(meta, &parts);
    if (meta.has_description() && !meta.description().text().empty()) {
      parts.push_back(meta.description().text());
    }
    if (meta.has_classification()) {
      const std::string main = main_classification(meta.classification());
      if (!main.empty()) parts.push_back(humanized(main));
    }
    if (meta.has_molecule() && !meta.molecule().smi().empty()) {
      parts.push_back(meta.molecule().smi());
    }
    if (meta.has_tabular_chart()) {
      const std::string table = stripped(
          render::table_markdown(meta.tabular_chart().chart_data(), cell_resolver(),
                                 grid_budget_, compact_tables_));
      if (!table.empty()) parts.push_back(table);
    }
    if (meta.has_code()) parts.push_back(code_meta_repr(meta.code()));
    append_custom_fields(meta.custom_fields(), &parts);
    return join(parts, "\n\n");
  }

  // The declaration order the reference iterates: the inherited fields
  // first, then the shape's own, then the custom part.
  template <typename Meta>
  void append_inherited_meta(const Meta& meta, std::vector<std::string>* parts) {
    if (meta.has_summary() && !meta.summary().text().empty()) {
      parts->push_back(meta.summary().text());
    }
    if (meta.has_language()) parts->push_back(language_meta_repr(meta.language()));
    if (meta.has_entities()) parts->push_back(entities_meta_repr(meta.entities()));
    if (meta.has_keywords()) {
      parts->push_back(join_values(meta.keywords().values()));
    }
    if (meta.has_topics()) {
      parts->push_back(join_values(meta.topics().values()));
    }
  }

  void append_base_meta(const docv1::BaseMeta& meta, std::vector<std::string>* parts) {
    append_inherited_meta(meta, parts);
  }

  // The model's keyword and topic lists are unique lists: a repeat drops on
  // load, keeping the first occurrence.
  static std::string join_values(
      const google::protobuf::RepeatedPtrField<std::string>& values) {
    std::string out;
    std::set<std::string_view> seen;
    for (const auto& value : values) {
      if (!seen.insert(value).second) continue;
      if (!out.empty()) out.append(", ");
      out.append(value);
    }
    return out;
  }

  static std::string main_classification(
      const docv1::PictureClassificationMetaField& classification) {
    const docv1::PictureClassificationPrediction* best = nullptr;
    double best_confidence = 0.0;
    for (const auto& prediction : classification.predictions()) {
      if (!prediction.has_confidence()) continue;
      if (best == nullptr || prediction.confidence() > best_confidence) {
        best = &prediction;
        best_confidence = prediction.confidence();
      }
    }
    if (best == nullptr && !classification.predictions().empty()) {
      best = &classification.predictions(0);
    }
    return best != nullptr ? best->class_name() : std::string();
  }

  // The custom part of a meta block, in the shared export order. Only the
  // value renders; the name is what fixes the order.
  void append_custom_fields(
      const google::protobuf::Map<std::string, google::protobuf::Value>& fields,
      std::vector<std::string>* parts) {
    for (const auto& [key, value] : ordered_custom_fields(fields)) {
      if (!value_is_truthy(*value)) continue;
      parts->push_back(value_str(*value));
    }
  }
};

}  // namespace

std::string render_markdown(const docv1::Document& document) {
  return render_markdown(document, MarkdownOptions{});
}

std::string render_markdown(const docv1::Document& document, const MarkdownOptions& options) {
  return render_markdown(document, options, nullptr);
}

std::string render_markdown(const docv1::Document& document, const MarkdownOptions& options,
                            parsev1::RenderOmissions* omissions) {
  // Renders `walked`, the document or its normalized copy, and reports what
  // the render left out while that document is still alive: the report
  // names tables by where their data lives in it.
  const auto render_walked = [&options, omissions](const docv1::Document& walked) {
    MarkdownRenderer renderer(walked, options);
    std::string markdown = renderer.render();
    renderer.report_omissions(omissions);
    return markdown;
  };
  // Only the list-item migration can change the Markdown; the box clamping
  // the model also applies on load is invisible here, so the defensive copy
  // is taken only when a list item actually needs re-homing.
  if (!render::has_misplaced_list_items(document) &&
      !render::has_ordered_list_groups(document)) {
    return render_walked(document);
  }
  docv1::Document normalized = document;
  // Ordered-list groups relabel to plain list groups first, exactly like the
  // reference load; only then can the migration see them as list parents.
  render::relabel_ordered_list_groups(&normalized);
  render::migrate_misplaced_list_items(&normalized);
  return render_walked(normalized);
}

}  // namespace grparse
