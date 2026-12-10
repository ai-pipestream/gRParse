#include "form_keying_page.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include "form_keying/geometry.h"
#include "form_keying/rules.h"
#include "form_keying/text.h"
#include "grparse/document_geometry.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;
namespace fk = form_keying;

// A cell belongs to the item that holds at least this much of it.
constexpr double kCellInItem = 0.5;
// A path segment this close to an axis is horizontal or vertical.
constexpr double kAxisTolerance = 1e-3;

fk::Label label_of(docv1::DocItemLabel label) {
  switch (label) {
    case docv1::DOC_ITEM_LABEL_TEXT:
    case docv1::DOC_ITEM_LABEL_PARAGRAPH:
    // A line inside a form region that no finer region claimed.
    case docv1::DOC_ITEM_LABEL_FORM:
    case docv1::DOC_ITEM_LABEL_KEY_VALUE_REGION:
      return fk::Label::kText;
    case docv1::DOC_ITEM_LABEL_LIST_ITEM: return fk::Label::kListItem;
    case docv1::DOC_ITEM_LABEL_CAPTION: return fk::Label::kCaption;
    case docv1::DOC_ITEM_LABEL_CODE: return fk::Label::kCode;
    case docv1::DOC_ITEM_LABEL_FORMULA: return fk::Label::kFormula;
    case docv1::DOC_ITEM_LABEL_FOOTNOTE: return fk::Label::kFootnote;
    case docv1::DOC_ITEM_LABEL_TITLE: return fk::Label::kTitle;
    case docv1::DOC_ITEM_LABEL_SECTION_HEADER: return fk::Label::kSectionHeader;
    case docv1::DOC_ITEM_LABEL_PAGE_HEADER: return fk::Label::kPageHeader;
    case docv1::DOC_ITEM_LABEL_PAGE_FOOTER: return fk::Label::kPageFooter;
    case docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED: return fk::Label::kCheckboxSelected;
    case docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED: return fk::Label::kCheckboxUnselected;
    default: return fk::Label::kOther;
  }
}

// Items of a form subtree are fields already, not text to key from.
bool form_part(docv1::DocItemLabel label) {
  return label == docv1::DOC_ITEM_LABEL_FIELD_KEY || label == docv1::DOC_ITEM_LABEL_FIELD_VALUE ||
         label == docv1::DOC_ITEM_LABEL_FIELD_HINT || label == docv1::DOC_ITEM_LABEL_FIELD_HEADING;
}

// The union of an item's boxes on the page, on the rendered page.
std::optional<fk::Box> box_on_page(
    const google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>& prov, int page,
    const PageSpace& space) {
  std::vector<fk::Box> boxes;
  for (const auto& entry : prov) {
    if (entry.page_no() != page || !entry.has_bbox()) continue;
    const fk::Box box = keying_box(entry.bbox(), space);
    if (std::isfinite(box.l + box.t + box.r + box.b) && box.area() > 0) boxes.push_back(box);
  }
  if (boxes.empty()) return std::nullopt;
  return fk::enclosing(boxes);
}

fk::Box placed_box(const pdfv1::BoundingBox& box, const PageSpace& space) {
  const auto [left, top, right, bottom] = space.frame.place(box);
  return {left, top, right, bottom};
}

fk::Widget widget_of(const pdfv1::FormField& field, const PageSpace& space) {
  fk::Widget widget;
  widget.box = placed_box(field.rect(), space);
  widget.text = field.value();
  widget.field_name = field.name();
  const bool push = field.kind() == pdfv1::FORM_FIELD_KIND_PUSH_BUTTON;
  widget.button = push || field.kind() == pdfv1::FORM_FIELD_KIND_CHECK_BOX ||
                  field.kind() == pdfv1::FORM_FIELD_KIND_RADIO_BUTTON;
  widget.flags = (field.has_flags() ? field.flags() : 0U) | (push ? fk::kPushButtonFlag : 0U);
  return widget;
}

// The text items, tables and pictures of the page as regions.
void read_regions(const docv1::Document& document, int page, KeyingPage* read,
                  std::vector<std::string>* texts) {
  std::map<std::string, int> region_of;
  std::vector<std::string> parents;
  auto add = [&](const std::string& ref, fk::Label label, const fk::Box& box,
                 const std::string& parent, std::string text) {
    fk::Region region;
    region.id = static_cast<int>(read->regions.size());
    region.label = label;
    region.box = box;
    region_of.emplace(ref, region.id);
    read->regions.push_back(std::move(region));
    read->refs.push_back(ref);
    parents.push_back(parent);
    texts->push_back(std::move(text));
  };
  for (int index = 0; index < document.texts_size(); ++index) {
    const docv1::BaseTextItem& item = document.texts(index);
    const std::string ref = "#/texts/" + std::to_string(index);
    if (item.item_case() == docv1::BaseTextItem::kCode) {
      const auto& code = item.code();
      if (const auto box = box_on_page(code.prov(), page, read->space)) {
        read->kept_whole.insert(static_cast<int>(read->regions.size()));
        add(ref, fk::Label::kCode, *box, code.parent().ref(), code.text());
      }
      continue;
    }
    const docv1::TextItemBase* base = text_base_of(item);
    if (base == nullptr || form_part(base->label()) ||
        base->parent().ref().starts_with("#/field_items/")) {
      continue;
    }
    if (const auto box = box_on_page(base->prov(), page, read->space)) {
      const bool continued = std::ranges::any_of(
          base->prov(), [page](const auto& entry) { return entry.page_no() != page; });
      if (continued) read->kept_whole.insert(static_cast<int>(read->regions.size()));
      add(ref, continued ? fk::Label::kOther : label_of(base->label()), *box,
          base->parent().ref(), base->text());
    }
  }
  for (int index = 0; index < document.tables_size(); ++index) {
    const docv1::TableItem& table = document.tables(index);
    const auto box = box_on_page(table.prov(), page, read->space);
    if (!box.has_value()) continue;
    const int id = static_cast<int>(read->regions.size());
    add("#/tables/" + std::to_string(index),
        table.label() == docv1::DOC_ITEM_LABEL_DOCUMENT_INDEX ? fk::Label::kDocumentIndex
                                                              : fk::Label::kTable,
        *box, table.parent().ref(), {});
    std::vector<fk::TableCell> cells;
    std::vector<int> positions;
    for (int at = 0; at < table.data().table_cells_size(); ++at) {
      const docv1::TableCell& cell = table.data().table_cells(at);
      fk::TableCell detected;
      if (cell.has_bbox()) {
        const fk::Box cell_box = keying_box(cell.bbox(), read->space);
        if (std::isfinite(cell_box.l + cell_box.t + cell_box.r + cell_box.b) &&
            cell_box.area() > 0) {
          detected.box = cell_box;
        }
      }
      detected.start_row = cell.start_row_offset_idx();
      detected.end_row = cell.end_row_offset_idx();
      detected.start_col = cell.start_col_offset_idx();
      detected.end_col = cell.end_col_offset_idx();
      detected.text = cell.text();
      cells.push_back(std::move(detected));
      positions.push_back(at);
    }
    if (!cells.empty()) {
      read->table_cells.emplace(id, std::move(cells));
      read->table_cell_positions.emplace(id, std::move(positions));
    }
  }
  for (int index = 0; index < document.pictures_size(); ++index) {
    const docv1::PictureItem& picture = document.pictures(index);
    if (const auto box = box_on_page(picture.prov(), page, read->space)) {
      add("#/pictures/" + std::to_string(index), fk::Label::kPicture, *box,
          picture.parent().ref(), {});
    }
  }
  for (size_t id = 0; id < parents.size(); ++id) {
    const auto found = region_of.find(parents[id]);
    if (found != region_of.end() && found->second != static_cast<int>(id)) {
      read->regions[id].parent = found->second;
    }
  }
}

bool holds_text(fk::Label label) {
  return label != fk::Label::kTable && label != fk::Label::kDocumentIndex &&
         label != fk::Label::kPicture;
}

// The backend's text cells into the text regions that hold them, then each
// region no cell fell in as one cell of its own.
void read_cells(const PdfPageWidgets& page, const std::vector<std::string>& texts,
                KeyingPage* read) {
  const double width = read->space.frame.display_width();
  const double height = read->space.frame.display_height();
  int index = 0;
  for (const pdfv1::TextCell& cell : page.text_cells) {
    const int cell_index = index++;
    if (fk::strip(cell.text()).empty()) continue;
    fk::Box box = placed_box(cell.bbox(), read->space);
    // A cell wholly off the page is seen by no reader; one across the edge
    // is cut at the edge, as the page's own text is.
    if (box.r <= 0.0 || box.l >= width || box.b <= 0.0 || box.t >= height) continue;
    box = {std::clamp(box.l, 0.0, width), std::clamp(box.t, 0.0, height),
           std::clamp(box.r, 0.0, width), std::clamp(box.b, 0.0, height)};
    fk::Region* best = nullptr;
    double best_share = 0.0;
    for (fk::Region& region : read->regions) {
      if (!holds_text(region.label)) continue;
      const double share = fk::intersection_over_self(box, region.box);
      if (share < kCellInItem) continue;
      if (best == nullptr || share > best_share ||
          (share == best_share && region.box.area() < best->box.area())) {
        best = &region;
        best_share = share;
      }
    }
    if (best != nullptr) best->cells.push_back({cell_index, cell.text(), box});
  }
  for (fk::Region& region : read->regions) {
    const std::string& text = texts[static_cast<size_t>(region.id)];
    if (!holds_text(region.label) || !region.cells.empty() || fk::strip(text).empty()) continue;
    region.cells.push_back({index + region.id, text, region.box});
  }
}

bool stroked(const pdfv1::VectorShape& shape) {
  const bool strokes = shape.paint_mode() == pdfv1::PATH_PAINT_MODE_STROKE ||
                       shape.paint_mode() == pdfv1::PATH_PAINT_MODE_FILL_STROKE;
  return strokes && (!shape.has_stroke_color() || shape.stroke_color().alpha() > 0.0);
}

// The stroked segments of a path that run along an axis.
void add_lines(const pdfv1::VectorShape& shape, const PageSpace& space,
               std::vector<fk::Box>* rules) {
  double start_x = 0.0;
  double start_y = 0.0;
  double x = 0.0;
  double y = 0.0;
  auto line = [&](double to_x, double to_y) {
    const bool horizontal = std::fabs(to_y - y) <= kAxisTolerance;
    const bool vertical = std::fabs(to_x - x) <= kAxisTolerance;
    if (horizontal == vertical) return;
    pdfv1::BoundingBox box;
    box.set_x0(std::min(x, to_x));
    box.set_y0(std::min(y, to_y));
    box.set_x1(std::max(x, to_x));
    box.set_y1(std::max(y, to_y));
    rules->push_back(placed_box(box, space));
  };
  for (const pdfv1::PathSegment& segment : shape.segments()) {
    switch (segment.op_case()) {
      case pdfv1::PathSegment::kMoveTo:
        start_x = x = segment.move_to().x();
        start_y = y = segment.move_to().y();
        break;
      case pdfv1::PathSegment::kLineTo:
        line(segment.line_to().x(), segment.line_to().y());
        x = segment.line_to().x();
        y = segment.line_to().y();
        break;
      case pdfv1::PathSegment::kCubicTo:
        x = segment.cubic_to().end().x();
        y = segment.cubic_to().end().y();
        break;
      case pdfv1::PathSegment::kClose:
        line(start_x, start_y);
        x = start_x;
        y = start_y;
        break;
      default:
        break;
    }
  }
}

// A painted path at most kThin thick, as the box of its points.
void add_thin_box(const pdfv1::VectorShape& shape, const PageSpace& space,
                  std::vector<fk::Box>* rules) {
  if (shape.paint_mode() == pdfv1::PATH_PAINT_MODE_CLIP) return;
  bool any = false;
  pdfv1::BoundingBox box;
  auto include = [&](const pdfv1::PathPoint& point) {
    box.set_x0(any ? std::min(box.x0(), point.x()) : point.x());
    box.set_y0(any ? std::min(box.y0(), point.y()) : point.y());
    box.set_x1(any ? std::max(box.x1(), point.x()) : point.x());
    box.set_y1(any ? std::max(box.y1(), point.y()) : point.y());
    any = true;
  };
  for (const pdfv1::PathSegment& segment : shape.segments()) {
    if (segment.has_move_to()) include(segment.move_to());
    if (segment.has_line_to()) include(segment.line_to());
    if (segment.has_cubic_to()) {
      include(segment.cubic_to().control1());
      include(segment.cubic_to().control2());
      include(segment.cubic_to().end());
    }
  }
  if (!any) return;
  const fk::Box placed = placed_box(box, space);
  if (std::min(placed.width(), placed.height()) <= fk::kThin) rules->push_back(placed);
}

}  // namespace

fk::Box keying_box(const docv1::BoundingBox& box, const PageSpace& space) {
  const double page_height = space.frame.display_height() * space.scale_y;
  const TopDownBox top_down = top_down_box(box, page_height);
  return {std::min(top_down.left, top_down.right) / space.scale_x,
          std::min(top_down.top, top_down.bottom) / space.scale_y,
          std::max(top_down.left, top_down.right) / space.scale_x,
          std::max(top_down.top, top_down.bottom) / space.scale_y};
}

docv1::BoundingBox document_box(const fk::Box& box, const PageSpace& space) {
  return page_box(std::array<double, 4>{box.l, box.t, box.r, box.b}, space);
}

KeyingPage read_keying_page(const docv1::Document& document, const PdfPageWidgets& page) {
  KeyingPage read(page_space(document, page.page_number, page.page_info));
  read.widgets.reserve(page.fields.size());
  for (const pdfv1::FormField& field : page.fields) {
    read.widgets.push_back(widget_of(field, read.space));
  }
  std::vector<std::string> texts;
  read_regions(document, page.page_number, &read, &texts);
  read_cells(page, texts, &read);
  if (!read.table_cells.empty()) {
    for (const pdfv1::VectorShape& shape : page.shapes) {
      if (stroked(shape)) add_lines(shape, read.space, &read.rules);
    }
    for (const pdfv1::VectorShape& shape : page.shapes) {
      add_thin_box(shape, read.space, &read.rules);
    }
  }
  return read;
}

}  // namespace grparse::pdf_form
