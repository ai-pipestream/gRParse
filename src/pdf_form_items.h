#pragma once

// The pieces both folds of a PDF's AcroForm widgets build the form subtree
// from (pdf_form_widgets.h: one field per widget, keyed by the widget's own
// tooltip or name; pdf_form_geometric.h: one field per printed key): the
// page space a widget's box lands in, the typed widget state a FieldItem
// carries, and the value item a widget shows.

#include <array>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "grparse/pdf_page_frame.h"

namespace grparse::pdf_form {

// How one page's contract boxes map onto the page space the document
// already uses: the frame places them on the rendered page (top-left
// points), and the scale and origin take them from there.
struct PageSpace {
  explicit PageSpace(const ai::protomolt::parse::pdf::v1::PageInfo& info) : frame(info) {}
  PdfPageFrame frame;
  double scale_x = 1.0;
  double scale_y = 1.0;
  ai::pipestream::document::v1::CoordOrigin origin =
      ai::pipestream::document::v1::COORD_ORIGIN_BOTTOMLEFT;
};

// The space of page `page_number` (one-based) of `document`: a page whose
// PageItem.unit is "pt", or that has no size, keeps points; otherwise boxes
// scale by the page's size over its rendered size in points. The origin
// follows the boxes already on that page, top-left when there are none and
// the page is sized, bottom-left for points.
PageSpace page_space(const ai::pipestream::document::v1::Document& document, int page_number,
                     const ai::protomolt::parse::pdf::v1::PageInfo& info);

// The origin of the boxes already on each page, in one pass over the
// document: what page_space finds by searching the document for the page.
using PageOrigins = std::map<int, ai::pipestream::document::v1::CoordOrigin>;
PageOrigins page_origins(const ai::pipestream::document::v1::Document& document);

// page_space with the origins already found.
PageSpace page_space(const ai::pipestream::document::v1::Document& document, int page_number,
                     const ai::protomolt::parse::pdf::v1::PageInfo& info,
                     const PageOrigins& origins);

// A box on the rendered page ({left, top, right, bottom}, top-left points,
// what PdfPageFrame::place returns) in the document's page space.
ai::pipestream::document::v1::BoundingBox page_box(const std::array<double, 4>& placed,
                                                   const PageSpace& space);
// The same for a box in the backend's frame.
ai::pipestream::document::v1::BoundingBox page_box(
    const ai::protomolt::parse::pdf::v1::BoundingBox& rect, const PageSpace& space);

// Widens `into` to the union with `box` (same space and origin); the first
// box sets it.
void grow(ai::pipestream::document::v1::BoundingBox* into,
          const ai::pipestream::document::v1::BoundingBox& box, bool* any);

// Attributes an item to the collector "grparse" with `engine` as the model.
void add_source(
    const std::string& engine,
    google::protobuf::RepeatedPtrField<ai::pipestream::document::v1::SourceType>* sources);

void add_prov(
    int page, const ai::pipestream::document::v1::BoundingBox& box, int32_t chars,
    google::protobuf::RepeatedPtrField<ai::pipestream::document::v1::ProvenanceItem>* prov);

// Fills the parts every text item of the subtree shares.
ai::pipestream::document::v1::TextItemBase* start_text(
    ai::pipestream::document::v1::TextItemBase* base, const std::string& self_ref,
    const std::string& parent, ai::pipestream::document::v1::DocItemLabel label,
    const std::string& text, const std::string& engine);

// A new FieldItem at the end of the arena, under `parent`, located at `box`
// on `page`; returns its reference.
std::string add_field_item(int page, const ai::pipestream::document::v1::BoundingBox& box,
                           const std::string& parent, const std::string& engine,
                           ai::pipestream::document::v1::Document* document);

// A new FieldRegionItem at the end of the arena, under `parent`; returns
// its reference. The caller places it and lists it under the parent.
std::string add_field_region(const std::string& parent, const std::string& engine,
                             ai::pipestream::document::v1::Document* document);

// The widget's typed state on its FieldItem (name, kind, value, default,
// flags, appearance state, read-only, tooltip, options); extensions the
// canonical JSON leaves out.
void set_widget_state(const ai::protomolt::parse::pdf::v1::FormField& field,
                      ai::pipestream::document::v1::FieldItem* item);

// Appends the item a widget shows as a child of `field_ref`: a field_value
// text for text and choice fields (kind "fillable", or "read_only" when
// /Ff says so), a checkbox_selected or checkbox_unselected text for check
// boxes and radio buttons (selected when the widget's /AS names a state
// other than /Off), none for push buttons and signatures. Returns the
// child's reference, empty when the widget shows none. The caller lists it
// under the field.
std::string add_value_child(const ai::protomolt::parse::pdf::v1::FormField& field, int page,
                            const ai::pipestream::document::v1::BoundingBox& box,
                            const std::string& field_ref, const std::string& engine,
                            ai::pipestream::document::v1::Document* document);

// The running page of each body child: its own first page when it has a
// usable box, else the page of the child before it (an unplaced item rides
// with its predecessor, as in the body reading order).
std::vector<int> running_pages(const ai::pipestream::document::v1::Document& document);

}  // namespace grparse::pdf_form
