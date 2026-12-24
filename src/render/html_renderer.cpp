// The HTML renderer behind render_html and render_html_split_page; semantics
// documented on the declarations in include/grparse/document_render.h.
#include <algorithm>
#include <cstddef>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "grparse/document_render.h"
#include "grparse/image_ref.h"
#include "renderer_base.h"
#include "text_class.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace grparse {
namespace {

using namespace grparse::render;

class HtmlRenderer : RendererBase {
 public:
  explicit HtmlRenderer(const docv1::Document& document) : RendererBase(document) {}

  using RendererBase::report_omissions;

  std::string render() {
    render_children(document_.body());
    std::string out = skeleton_open();
    for (const auto& element : elements_) {
      out.append(element);
      out.push_back('\n');
    }
    out.append("</body>\n</html>");
    return out;
  }

  // The split-page layout docling's SPLIT_PAGE output style produces: one
  // two-column table row per page, page image beside a page div of that
  // page's elements. Elements recorded before any provenance was seen join
  // the first provenanced page; a document with no provenance at all is one
  // page.
  std::string render_split_page() {
    render_children(document_.body());
    int first_page = 0;
    for (const int page : element_pages_) {
      if (page > 0) {
        first_page = page;
        break;
      }
    }
    if (first_page == 0) {
      // No provenance anywhere: the lone page keys off the page map when one
      // exists, page 1 otherwise.
      for (const auto& entry : document_.pages()) {
        if (first_page == 0 || entry.first < first_page) first_page = entry.first;
      }
      if (first_page <= 0) first_page = 1;
    }
    for (int& page : element_pages_) {
      if (page == 0) page = first_page;
    }

    std::vector<int> page_order;
    for (const int page : element_pages_) {
      if (std::ranges::find(page_order, page) == page_order.end()) {
        page_order.push_back(page);
      }
    }

    std::string out = skeleton_open();
    out.append("<table>\n<tbody>\n");
    for (const int page : page_order) {
      out.append("<tr>\n<td>\n");
      const auto page_item = document_.pages().find(page);
      const std::string uri =
          page_item != document_.pages().end() && page_item->second.has_image()
              ? image_uri(page_item->second.image())
              : std::string();
      if (uri.empty()) {
        // docling's exact placeholder when the page carries no image.
        out.append("<figure>no page-image found</figure>\n");
      } else {
        out.append("<figure><img src=\"" + escape_html_attribute(uri) + "\"></figure>\n");
      }
      out.append("</td>\n<td>\n<div class='page'>\n");
      bool first_element = true;
      for (size_t index = 0; index < elements_.size(); ++index) {
        if (element_pages_[index] != page) continue;
        if (!first_element) out.push_back('\n');
        out.append(elements_[index]);
        first_element = false;
      }
      out.append("\n</div>\n</td>\n</tr>\n");
    }
    out.append("</tbody>\n</table>\n</body>\n</html>");
    return out;
  }

 private:
  std::vector<std::string> elements_;
  std::vector<int> element_pages_;
  // The page the walk is currently on: the page of the last provenance seen,
  // 0 until any provenance appears. Un-provenanced items inherit it.
  int current_page_ = 0;

  std::string skeleton_open() const {
    return "<!DOCTYPE html>\n<html>\n<head><meta charset=\"UTF-8\"/><title>" +
           escape_html_text(document_.name()) + "</title></head>\n<body>\n";
  }

  void note_page(const google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>& prov) {
    if (!prov.empty() && prov.Get(0).page_no() > 0) current_page_ = prov.Get(0).page_no();
  }

  // Moves the current page to the first provenanced text inside a group, so
  // the group's single element lands on the page where the group starts.
  void note_group_page(const docv1::GroupItem& group) {
    for (const auto& child : group.children()) {
      const ArenaRef ref = parse_ref(child.ref());
      if (ref.kind == ArenaRef::kText && ref.index < document_.texts_size()) {
        const auto& item = document_.texts(ref.index);
        const auto* prov = item.item_case() == docv1::BaseTextItem::kCode
                               ? &item.code().prov()
                               : (text_base(item) != nullptr ? &text_base(item)->prov()
                                                             : nullptr);
        if (prov != nullptr && !prov->empty() && prov->Get(0).page_no() > 0) {
          current_page_ = prov->Get(0).page_no();
          return;
        }
      } else if (ref.kind == ArenaRef::kGroup && ref.index < document_.groups_size()) {
        const int before = current_page_;
        note_group_page(document_.groups(ref.index));
        if (current_page_ != before) return;
      }
    }
  }

  void add_element(std::string element) {
    if (element.empty()) return;
    elements_.push_back(std::move(element));
    element_pages_.push_back(current_page_);
  }

  // Paragraph-flavoured escaping: entities for markup characters, <br> for
  // the newlines a <p> would otherwise collapse.
  static std::string paragraph_text(const std::string& text) {
    std::string escaped = escape_html_text(text);
    std::string out;
    out.reserve(escaped.size());
    for (const char c : escaped) {
      if (c == '\n') {
        out.append("<br>");
      } else if (c != '\r') {
        out.push_back(c);
      }
    }
    return out;
  }

  // docling-core's HTML serialize_footnotes: one <div class="footnote"> per
  // footnote, its text escaped as Python's html.escape does (quotes
  // included), joined with nothing. Each footnote is consumed so the tree
  // walk skips it, as the captions are. docling-core also adds dir="rtl"
  // to a right-to-left footnote; this renderer marks no direction on any
  // element, so it does not on these either.
  std::string footnote_divs(
      const google::protobuf::RepeatedPtrField<docv1::RefItem>& footnotes) {
    std::string out;
    for (const auto* base : caption_bases(footnotes)) {
      std::string escaped;
      for (const char c : base->text()) {
        switch (c) {
          case '&': escaped.append("&amp;"); break;
          case '<': escaped.append("&lt;"); break;
          case '>': escaped.append("&gt;"); break;
          case '"': escaped.append("&quot;"); break;
          case '\'': escaped.append("&#x27;"); break;
          default: escaped.push_back(c);
        }
      }
      out.append("<div class=\"footnote\">" + escaped + "</div>");
    }
    return out;
  }

  void render_children(const docv1::GroupItem& group) {
    for (const auto& child : group.children()) render_ref(child.ref());
  }

  void render_ref(const std::string& raw) {
    if (!consume(raw)) return;
    const ArenaRef ref = parse_ref(raw);
    switch (ref.kind) {
      case ArenaRef::kText:
        if (ref.index < document_.texts_size()) render_text(document_.texts(ref.index));
        break;
      case ArenaRef::kTable:
        if (ref.index < document_.tables_size()) render_table(document_.tables(ref.index));
        break;
      case ArenaRef::kPicture:
        if (ref.index < document_.pictures_size()) {
          render_picture(document_.pictures(ref.index));
        }
        break;
      case ArenaRef::kGroup:
        if (ref.index < document_.groups_size()) render_group(document_.groups(ref.index));
        break;
      case ArenaRef::kKeyValue:
        add_element("<!-- missing-key-value-item -->");
        break;
      case ArenaRef::kForm:
        add_element("<!-- missing-form-item -->");
        break;
      case ArenaRef::kFieldRegion:
        if (ref.index < document_.field_regions_size()) {
          for (const auto& child : document_.field_regions(ref.index).children()) {
            render_ref(child.ref());
          }
        }
        break;
      case ArenaRef::kFieldItem:
        if (ref.index < document_.field_items_size()) {
          for (const auto& child : document_.field_items(ref.index).children()) {
            render_ref(child.ref());
          }
        }
        break;
      case ArenaRef::kTrack:
        if (ref.index < document_.tracks_size()) render_track(document_.tracks(ref.index));
        break;
      case ArenaRef::kUnknown: break;
    }
  }

  const docv1::GroupItem* inline_content_group(const docv1::BaseTextItem& item,
                                               const docv1::TextItemBase& base,
                                               std::string* ref_out) const {
    if (!base.text().empty() || base.children().empty()) return nullptr;
    const bool allow_body_children =
        item.item_case() == docv1::BaseTextItem::kTitle ||
        item.item_case() == docv1::BaseTextItem::kSectionHeader ||
        item.item_case() == docv1::BaseTextItem::kFieldHeading;
    if (base.children_size() > 1 && !allow_body_children) return nullptr;
    const std::string& ref = base.children(0).ref();
    const ArenaRef parsed = parse_ref(ref);
    if (parsed.kind != ArenaRef::kGroup || parsed.index >= document_.groups_size()) {
      return nullptr;
    }
    const auto& group = document_.groups(parsed.index);
    if (group.label() != docv1::GROUP_LABEL_INLINE || excluded_layer(group.content_layer())) {
      return nullptr;
    }
    *ref_out = ref;
    return &group;
  }

  std::string render_inline_runs(const docv1::GroupItem& group) {
    std::string out;
    for (const auto& child : group.children()) {
      const ArenaRef ref = parse_ref(child.ref());
      if (ref.kind == ArenaRef::kGroup && ref.index < document_.groups_size()) {
        const auto& nested = document_.groups(ref.index);
        if (nested.label() == docv1::GROUP_LABEL_INLINE &&
            !excluded_layer(nested.content_layer()) && consume(child.ref())) {
          out.append(render_inline_runs(nested));
        }
        continue;
      }
      if (ref.kind != ArenaRef::kText || ref.index >= document_.texts_size()) continue;
      if (!consume(child.ref())) continue;
      const auto& item = document_.texts(ref.index);
      const TextClass kind = classify_text(item);
      if (kind == TextClass::kCode) {
        const auto& code = item.code();
        const docv1::TextItemBase* code_base =
            item.item_case() == docv1::BaseTextItem::kCode ? nullptr : text_base(item);
        const docv1::ContentLayer layer =
            item.item_case() == docv1::BaseTextItem::kCode
                ? code.content_layer()
                : (code_base != nullptr ? code_base->content_layer()
                                        : docv1::CONTENT_LAYER_UNSPECIFIED);
        if (excluded_layer(layer)) continue;
        const std::string& raw = item.item_case() == docv1::BaseTextItem::kCode
                                     ? code.text()
                                     : (code_base != nullptr ? code_base->text() : std::string());
        out.append("<code>" + escape_html_text(raw) + "</code>");
        continue;
      }
      const auto* base = text_base(item);
      if (base == nullptr || excluded_layer(base->content_layer())) continue;
      if (kind == TextClass::kFormula) {
        out.append(base->text().empty()
                       ? std::string("<span class=\"formula-not-decoded\">Formula not decoded</span>")
                       : "<code>" + escape_html_text(base->text()) + "</code>");
        continue;
      }
      if (base->text().empty()) continue;
      out.append(paragraph_text(base->text()));
    }
    return out;
  }

  std::string item_inline_or_escaped_text(const docv1::BaseTextItem& item,
                                          const docv1::TextItemBase& base,
                                          bool* text_is_html = nullptr) {
    std::string inline_ref;
    if (const auto* group = inline_content_group(item, base, &inline_ref)) {
      if (text_is_html != nullptr) *text_is_html = true;
      return consume(inline_ref) ? render_inline_runs(*group) : std::string();
    }
    if (text_is_html != nullptr) *text_is_html = false;
    return paragraph_text(base.text());
  }

  void render_code_item(const docv1::CodeItem& code) {
    if (excluded_layer(code.content_layer())) return;
    note_page(code.prov());
    const std::string lang = code_export_language(code);
    const std::string code_class =
        lang.empty() ? std::string() : " class=\"language-" + escape_html_attribute(lang) + "\"";
    std::string out = "<pre><code" + code_class + ">" + escape_html_text(code.text()) + "</code></pre>";
    // A code block with captions or footnotes is a <figure>, where
    // <figcaption> is valid (docling-core #675).
    const std::vector<std::string> captions = caption_texts(code.captions());
    const std::string footnotes = footnote_divs(code.footnotes());
    if (!captions.empty() || !footnotes.empty()) {
      std::string caption;
      for (const auto& text : captions) {
        if (!caption.empty()) caption.push_back(' ');
        caption.append(paragraph_text(text));
      }
      out = "<figure>" + out +
            (captions.empty() ? std::string() : "<figcaption>" + caption + "</figcaption>") +
            footnotes + "</figure>";
    }
    add_element(std::move(out));
  }

  void render_text(const docv1::BaseTextItem& item) {
    if (item.item_case() == docv1::BaseTextItem::kCode) {
      render_code_item(item.code());
      return;
    }
    const auto* base = text_base(item);
    if (base == nullptr || excluded_layer(base->content_layer())) return;
    note_page(base->prov());
    bool text_is_html = false;
    const std::string content = item_inline_or_escaped_text(item, *base, &text_is_html);
    switch (item.item_case()) {
      case docv1::BaseTextItem::kTitle:
        add_element("<h1>" + content + "</h1>");
        break;
      case docv1::BaseTextItem::kSectionHeader:
      case docv1::BaseTextItem::kFieldHeading: {
        const int level = item.item_case() == docv1::BaseTextItem::kSectionHeader
                              ? item.section_header().level()
                              : item.field_heading().level();
        const std::string tag = "h" + std::to_string(heading_rank(level));
        add_element("<" + tag + ">" + content + "</" + tag + ">");
        break;
      }
      case docv1::BaseTextItem::kFormula:
        // No MathML conversion here: the formula source rides an escaped
        // block, with docling's placeholder when nothing was decoded.
        add_element(content.empty()
                        ? std::string("<div class=\"formula-not-decoded\">Formula "
                                      "not decoded</div>")
                        : "<div class=\"formula\">" +
                              (text_is_html ? content : escape_html_text(base->text())) +
                              "</div>");
        break;
      case docv1::BaseTextItem::kListItem:
        // A list item outside a list group still reads as a one-item list.
        add_element("<ul><li>" + content + render_sublists(*base) + "</li></ul>");
        return;
      default:
        if (!content.empty()) add_element("<p>" + content + "</p>");
        break;
    }
    for (const auto& child : base->children()) render_ref(child.ref());
  }

  void render_group(const docv1::GroupItem& group) {
    if (excluded_layer(group.content_layer())) return;
    if (group.label() == docv1::GROUP_LABEL_LIST ||
        group.label() == docv1::GROUP_LABEL_ORDERED_LIST) {
      note_group_page(group);
      add_element(render_list(group));
      return;
    }
    if (group.label() == docv1::GROUP_LABEL_INLINE) {
      note_group_page(group);
      const std::string paragraph = render_inline_runs(group);
      if (!paragraph.empty()) add_element("<p>" + paragraph + "</p>");
      return;
    }
    render_children(group);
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

  std::string render_list(const docv1::GroupItem& group) {
    const std::string tag = ordered_list(group) ? "ol" : "ul";
    std::string out = "<" + tag + ">";
    // The number the browser shows for the next item.
    int next = 1;
    for (const auto& child : group.children()) {
      const ArenaRef ref = parse_ref(child.ref());
      if (ref.kind == ArenaRef::kGroup && ref.index < document_.groups_size()) {
        const auto& nested = document_.groups(ref.index);
        if (nested.label() == docv1::GROUP_LABEL_LIST ||
            nested.label() == docv1::GROUP_LABEL_ORDERED_LIST) {
          if (consume(child.ref())) {
            out.append("<li>" + render_list(nested) + "</li>");
            ++next;
          }
          continue;
        }
      }
      if (ref.kind != ArenaRef::kText || ref.index >= document_.texts_size()) continue;
      if (!consume(child.ref())) continue;
      const auto& item = document_.texts(ref.index);
      const auto* base = text_base(item);
      if (base == nullptr || excluded_layer(base->content_layer())) continue;
      out.append("<li" + (tag == "ol" ? shown_label(item, &next) : std::string()) + ">" +
                 item_inline_or_escaped_text(item, *base) + render_sublists(*base) + "</li>");
    }
    out.append("</" + tag + ">");
    return out;
  }

  // The lists under one list item, which go inside its element.
  std::string render_sublists(const docv1::TextItemBase& base) {
    std::string out;
    for (const auto& child : base.children()) {
      const docv1::GroupItem* list = list_at(child.ref());
      if (list != nullptr && consume(child.ref())) out.append(render_list(*list));
    }
    return out;
  }

  // The attribute that makes an item of a numbered list show its own label
  // where counting on would show another one. Moves the count on.
  static std::string shown_label(const docv1::BaseTextItem& item, int* next) {
    const std::string marker =
        item.item_case() == docv1::BaseTextItem::kListItem ? item.list_item().marker() : std::string();
    const int counted = *next;
    const auto number = printed_number(item);
    // Only so far as the count cannot overflow.
    if (number && *number < std::numeric_limits<int>::max()) *next = *number;
    ++*next;
    if (number) return *number == counted ? std::string() : " value=\"" + std::to_string(*number) + "\"";
    if (marker.empty()) return std::string();
    std::string quoted;
    for (const char c : marker) {
      if (static_cast<unsigned char>(c) < 0x20) continue;
      if (c == '\'' || c == '\\') quoted.push_back('\\');
      quoted.push_back(c);
    }
    return " style=\"list-style-type: '" + escape_html_attribute(quoted) + " '\"";
  }

  void render_table(const docv1::TableItem& table) {
    if (excluded_layer(table.content_layer())) return;
    note_page(table.prov());
    const std::vector<std::string> captions = caption_texts(table.captions());
    const std::string footnotes = footnote_divs(table.footnotes());
    const auto grid = table_grid(table.data(), grid_budget_);
    if (grid.empty() && captions.empty()) {
      if (!footnotes.empty()) add_element(footnotes);
      return;
    }
    std::string out = "<table>";
    if (!captions.empty()) {
      std::string caption;
      for (const auto& text : captions) {
        if (!caption.empty()) caption.push_back(' ');
        caption.append(paragraph_text(text));
      }
      out.append("<caption>" + caption + "</caption>");
    }
    out.append("<tbody>");
    // A spanned cell is emitted once, at the first grid position it covers;
    // the coverage map suppresses its mirrored continuations regardless of
    // whether the producer stamped span offsets on every mirror.
    size_t columns = 0;
    for (const auto& row : grid) columns = std::max(columns, row.size());
    std::vector<std::vector<bool>> covered(
        grid.size(), std::vector<bool>(columns, false));
    for (size_t row = 0; row < grid.size(); ++row) {
      out.append("<tr>");
      for (size_t col = 0; col < grid[row].size(); ++col) {
        if (covered[row][col]) continue;
        const docv1::TableCell* cell = grid[row][col];
        if (cell == nullptr) {
          out.append("<td></td>");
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
        std::string tag = header ? "th" : "td";
        std::string attributes;
        if (row_span > 1) attributes += " rowspan=\"" + std::to_string(row_span) + "\"";
        if (col_span > 1) attributes += " colspan=\"" + std::to_string(col_span) + "\"";
        out.append("<" + tag + attributes + ">" + paragraph_text(trimmed(cell->text())) +
                   cell_picture(*cell) + "</" + tag + ">");
      }
      out.append("</tr>");
    }
    out.append("</tbody></table>");
    // Footnotes follow the closing tag (docling-core #675).
    out.append(footnotes);
    add_element(std::move(out));
  }

  // The picture a table cell holds, as a figure inside the cell; empty for a
  // cell that holds none.
  std::string cell_picture(const docv1::TableCell& cell) {
    if (!cell.has_ref()) return std::string();
    const ArenaRef ref = parse_ref(cell.ref().ref());
    if (ref.kind != ArenaRef::kPicture || ref.index >= document_.pictures_size()) {
      return std::string();
    }
    const auto& picture = document_.pictures(ref.index);
    if (excluded_layer(picture.content_layer()) || !consume(cell.ref().ref())) {
      return std::string();
    }
    return figure(picture);
  }

  void render_picture(const docv1::PictureItem& picture) {
    if (excluded_layer(picture.content_layer())) return;
    note_page(picture.prov());
    add_element(figure(picture));
  }

  std::string figure(const docv1::PictureItem& picture) {
    const std::vector<std::string> captions = caption_texts(picture.captions());
    const std::string uri = picture.has_image() ? image_uri(picture.image()) : std::string();
    std::string out = "<figure>";
    if (uri.empty()) {
      out.append("<!-- image -->");
    } else {
      const std::string alt = captions.empty() ? std::string("Image") : captions.front();
      out.append("<img src=\"" + escape_html_attribute(uri) + "\" alt=\"" +
                 escape_html_attribute(alt) + "\"/>");
    }
    // A picture description rides as a paragraph inside the figure's
    // caption; a figure without a caption carries it after the image.
    const std::string description = trimmed(picture_description(picture));
    for (size_t index = 0; index < captions.size(); ++index) {
      out.append("<figcaption>" + paragraph_text(captions[index]));
      if (index + 1 == captions.size() && !description.empty()) {
        out.append("<p>" + paragraph_text(description) + "</p>");
      }
      out.append("</figcaption>");
    }
    if (captions.empty() && !description.empty()) {
      out.append("<p>" + paragraph_text(description) + "</p>");
    }
    // Footnotes close the figure (docling-core #675).
    out.append(footnote_divs(picture.footnotes()));
    out.append("</figure>");
    return out;
  }

  void render_track(const docv1::TrackItem& track) {
    if (excluded_layer(track.content_layer())) return;
    note_page(track.prov());
    const std::vector<std::string> captions = caption_texts(track.captions());
    const std::string footnotes = footnote_divs(track.footnotes());
    if (track.has_image() || !captions.empty() || !footnotes.empty()) {
      const std::string uri = track.has_image() ? image_uri(track.image()) : std::string();
      std::string out = "<figure>";
      if (!uri.empty()) {
        const std::string alt = captions.empty() ? std::string("Image") : captions.front();
        out.append("<img src=\"" + escape_html_attribute(uri) + "\" alt=\"" +
                   escape_html_attribute(alt) + "\"/>");
      } else if (track.has_image()) {
        out.append("<!-- image -->");
      }
      for (const std::string& caption : captions) {
        out.append("<figcaption>" + paragraph_text(caption) + "</figcaption>");
      }
      out.append(footnotes);
      out.append("</figure>");
      add_element(std::move(out));
    }
    for (const auto& child : track.children()) render_ref(child.ref());
  }
};

}  // namespace

std::string render_html(const docv1::Document& document) {
  return render_html(document, nullptr);
}

std::string render_html(const docv1::Document& document, parsev1::RenderOmissions* omissions) {
  HtmlRenderer renderer(document);
  std::string html = renderer.render();
  renderer.report_omissions(omissions);
  return html;
}

std::string render_html_split_page(const docv1::Document& document) {
  return render_html_split_page(document, nullptr);
}

std::string render_html_split_page(const docv1::Document& document,
                                   parsev1::RenderOmissions* omissions) {
  HtmlRenderer renderer(document);
  std::string html = renderer.render_split_page();
  renderer.report_omissions(omissions);
  return html;
}

}  // namespace grparse
