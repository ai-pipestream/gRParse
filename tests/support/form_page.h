// A hand-built form page for the geometric keying tests: the Document a
// parse would have produced and the widgets, text cells and painted paths a
// PDF backend would have sent for the same page, written once in the frame a
// reader sees (points from the page's top-left corner). Header only, and
// test-only: nothing under src/ or include/ may include it.
#ifndef GRPARSE_TESTS_SUPPORT_FORM_PAGE_H
#define GRPARSE_TESTS_SUPPORT_FORM_PAGE_H

#include <string>
#include <utility>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "grparse/document_geometry.h"
#include "grparse/pdf_form_widgets.h"
#include "support/document_builder.h"

namespace grparse_test {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

// {left, top, right, bottom} in points from the top-left corner.
struct TopLeft {
  double l = 0.0;
  double t = 0.0;
  double r = 0.0;
  double b = 0.0;
};

class FormPage {
 public:
  static constexpr double kWidth = 612.0;
  static constexpr double kHeight = 792.0;

  // `scale` is the document's units per point: 1 for a page in points, 2
  // for a page rastered at 144 DPI. `page_number` is one-based.
  explicit FormPage(double scale = 1.0, int page_number = 1)
      : document(base_document("form.pdf")), scale_(scale) {
    widgets.page_number = page_number;
    widgets.page_info.set_width_pts(kWidth);
    widgets.page_info.set_height_pts(kHeight);
    widgets.text_cells_read = true;
    widgets.shapes_read = true;
    add_page(&document, page_number, kWidth * scale, kHeight * scale);
  }

  // A body text item at `box`, printed as one text cell unless `cell` is
  // false (text only the document has: recognized from a raster).
  std::string text(const std::string& words, const TopLeft& box,
                   docv1::DocItemLabel label = docv1::DOC_ITEM_LABEL_TEXT, bool cell = true,
                   const std::string& parent = "#/body") {
    const bool list = label == docv1::DOC_ITEM_LABEL_LIST_ITEM;
    const std::string ref =
        add_text(&document, parent,
                 list ? docv1::BaseTextItem::kListItem : docv1::BaseTextItem::kText, label, words);
    place(grparse_test::add_prov(base(ref)->mutable_prov(), widgets.page_number, 0, 0, 0, 0)
              ->mutable_bbox(),
          box);
    if (cell) this->cell(words, box);
    return ref;
  }

  // A body text item printed as several pieces (words of the text layer,
  // recognized lines): its text is the pieces joined by single spaces, each
  // piece a provenance entry that spans its part of the text, and one text
  // cell per piece unless `cells` is false.
  struct Piece {
    std::string words;
    TopLeft box;
  };
  std::string block(const std::vector<Piece>& pieces,
                    docv1::DocItemLabel label = docv1::DOC_ITEM_LABEL_TEXT, bool cells = true,
                    const std::string& parent = "#/body") {
    std::string joined;
    for (const Piece& piece : pieces) joined += (joined.empty() ? "" : " ") + piece.words;
    const bool list = label == docv1::DOC_ITEM_LABEL_LIST_ITEM;
    const std::string ref =
        add_text(&document, parent,
                 list ? docv1::BaseTextItem::kListItem : docv1::BaseTextItem::kText, label, joined);
    base(ref)->set_orig(joined);
    int start = 0;
    for (const Piece& piece : pieces) {
      docv1::ProvenanceItem* entry =
          grparse_test::add_prov(base(ref)->mutable_prov(), widgets.page_number, 0, 0, 0, 0);
      place(entry->mutable_bbox(), piece.box);
      const int count = code_points(piece.words);
      entry->mutable_charspan()->set_start(start);
      entry->mutable_charspan()->set_end(start + count);
      start += count + 1;
      if (cells) cell(piece.words, piece.box);
    }
    return ref;
  }

  // One text cell of the page's text layer.
  void cell(const std::string& words, const TopLeft& box) {
    pdfv1::TextCell* added = &widgets.text_cells.emplace_back();
    added->set_text(words);
    contract(box, added->mutable_bbox());
  }

  // A widget; returns it for the caller to set what the case is about.
  pdfv1::FormField& field(pdfv1::FormFieldKind kind, const std::string& name,
                          const TopLeft& box, const std::string& value = {}) {
    pdfv1::FormField& added = widgets.fields.emplace_back();
    added.set_kind(kind);
    added.set_name(name);
    if (!value.empty()) added.set_value(value);
    added.set_flags(0);
    contract(box, added.mutable_rect());
    return added;
  }

  // A stroked rectangle, as a form draws the border of a cell.
  void stroked_rectangle(const TopLeft& box) {
    pdfv1::VectorShape& shape = widgets.shapes.emplace_back();
    shape.set_paint_mode(pdfv1::PATH_PAINT_MODE_STROKE);
    point(box.l, box.t, shape.add_segments()->mutable_move_to());
    point(box.r, box.t, shape.add_segments()->mutable_line_to());
    point(box.r, box.b, shape.add_segments()->mutable_line_to());
    point(box.l, box.b, shape.add_segments()->mutable_line_to());
    shape.add_segments()->set_close(true);
    contract(box, shape.mutable_bbox());
  }

  // A table at `box` with `rows` grid rows and no cells yet; returns its
  // position in the table arena.
  int table(const TopLeft& box, int rows, int columns) {
    docv1::TableItem* added = add_table(&document, "#/body");
    place(grparse_test::add_prov(added->mutable_prov(), widgets.page_number, 0, 0, 0, 0)
              ->mutable_bbox(),
          box);
    added->mutable_data()->set_num_rows(rows);
    added->mutable_data()->set_num_cols(columns);
    for (int row = 0; row < rows; ++row) added->mutable_data()->add_grid();
    return document.tables_size() - 1;
  }

  // One detected cell of table `table`, in the flat list and the grid.
  void table_cell(int table, const std::string& words, int row, int column,
                  const TopLeft& box) {
    docv1::TableData* data = document.mutable_tables(table)->mutable_data();
    docv1::TableCell* added = add_cell(data, nullptr, words, row == 0, row, column);
    place(added->mutable_bbox(), box);
    *data->mutable_grid(row)->add_cells() = *added;
  }

  // A document box for `box`, in the document's units and top-left origin.
  void place(docv1::BoundingBox* out, const TopLeft& box) const {
    out->set_l(box.l * scale_);
    out->set_t(box.t * scale_);
    out->set_r(box.r * scale_);
    out->set_b(box.b * scale_);
    out->set_coord_origin(docv1::COORD_ORIGIN_TOPLEFT);
  }

  docv1::TextItemBase* base(const std::string& ref) {
    return grparse::mutable_text_base_of(document.mutable_texts(std::stoi(ref.substr(8))));
  }

  docv1::Document document;
  grparse::PdfPageWidgets widgets;

 private:
  // The backend's frame: points from the bottom-left corner.
  static void contract(const TopLeft& box, pdfv1::BoundingBox* out) {
    out->set_x0(box.l);
    out->set_y0(kHeight - box.b);
    out->set_x1(box.r);
    out->set_y1(kHeight - box.t);
  }
  static int code_points(const std::string& text) {
    int count = 0;
    for (const char byte : text) count += (static_cast<unsigned char>(byte) & 0xC0U) != 0x80U;
    return count;
  }
  static void point(double x, double y, pdfv1::PathPoint* out) {
    out->set_x(x);
    out->set_y(kHeight - y);
  }

  double scale_;
};

}  // namespace grparse_test

#endif
