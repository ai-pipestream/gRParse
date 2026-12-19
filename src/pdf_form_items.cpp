#include "pdf_form_items.h"

#include <algorithm>
#include <map>
#include <string_view>

#include "grparse/document_assembly.h"
#include "grparse/document_geometry.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr std::string_view kPointsUnit = "pt";
// ISO 32000-1 field flag bit 1 (table 221).
constexpr uint32_t kFieldFlagReadOnly = 1U;

docv1::FormFieldKind document_kind(pdfv1::FormFieldKind kind) {
  switch (kind) {
    case pdfv1::FORM_FIELD_KIND_TEXT:
      return docv1::FORM_FIELD_KIND_TEXT;
    case pdfv1::FORM_FIELD_KIND_CHECK_BOX:
      return docv1::FORM_FIELD_KIND_CHECK_BOX;
    case pdfv1::FORM_FIELD_KIND_RADIO_BUTTON:
      return docv1::FORM_FIELD_KIND_RADIO_BUTTON;
    case pdfv1::FORM_FIELD_KIND_PUSH_BUTTON:
      return docv1::FORM_FIELD_KIND_PUSH_BUTTON;
    case pdfv1::FORM_FIELD_KIND_COMBO_BOX:
      return docv1::FORM_FIELD_KIND_COMBO_BOX;
    case pdfv1::FORM_FIELD_KIND_LIST_BOX:
      return docv1::FORM_FIELD_KIND_LIST_BOX;
    case pdfv1::FORM_FIELD_KIND_SIGNATURE:
      return docv1::FORM_FIELD_KIND_SIGNATURE;
    default:
      return docv1::FORM_FIELD_KIND_UNSPECIFIED;
  }
}

bool is_button(pdfv1::FormFieldKind kind) {
  return kind == pdfv1::FORM_FIELD_KIND_CHECK_BOX ||
         kind == pdfv1::FORM_FIELD_KIND_RADIO_BUTTON;
}

// A button's value is a PDF name; the document keeps the bare state name
// whichever way a backend spelled it.
std::string field_value(const pdfv1::FormField& field) {
  std::string value = field.value();
  if (is_button(field.kind()) && value.starts_with('/')) value.erase(0, 1);
  return value;
}

// A check box or radio button shows its on state when the widget's
// appearance state names anything but /Off; a widget without /AS falls back
// to the field value.
bool button_selected(const pdfv1::FormField& field) {
  if (field.has_appearance_state()) {
    return !field.appearance_state().empty() && field.appearance_state() != "/Off";
  }
  const std::string value = field_value(field);
  return !value.empty() && value != "Off";
}

// The origin the boxes already on `page` state, when any does.
std::optional<docv1::CoordOrigin> page_origin(const docv1::Document& document, int page) {
  auto first = [page](const auto& prov) -> std::optional<docv1::CoordOrigin> {
    for (const auto& entry : prov) {
      if (entry.page_no() == page && entry.has_bbox() && entry.bbox().has_coord_origin() &&
          entry.bbox().coord_origin() != docv1::COORD_ORIGIN_UNSPECIFIED) {
        return entry.bbox().coord_origin();
      }
    }
    return std::nullopt;
  };
  for (const auto& item : document.texts()) {
    std::optional<docv1::CoordOrigin> found;
    if (item.item_case() == docv1::BaseTextItem::kCode) {
      found = first(item.code().prov());
    } else if (const auto* base = text_base_of(item); base != nullptr) {
      found = first(base->prov());
    }
    if (found.has_value()) return found;
  }
  for (const auto& table : document.tables()) {
    if (auto found = first(table.prov())) return found;
  }
  for (const auto& picture : document.pictures()) {
    if (auto found = first(picture.prov())) return found;
  }
  return std::nullopt;
}

// The page's space by its size, before the origin of the boxes on it.
PageSpace sized_space(const docv1::Document& document, int page_number,
                      const pdfv1::PageInfo& info);

// The origin the boxes on the page state, top-left or bottom-left as
// page_space settles it.
PageSpace with_origin(PageSpace space, std::optional<docv1::CoordOrigin> origin) {
  if (origin.has_value()) space.origin = *origin;
  // A top-left box needs the page height to flip; without one the points
  // stay bottom-left, which needs none.
  if (space.frame.display_height() <= 0) space.origin = docv1::COORD_ORIGIN_BOTTOMLEFT;
  return space;
}

}  // namespace

PageOrigins page_origins(const docv1::Document& document) {
  // page_origin's order: every text before any table, every table before
  // any picture, the first box in that order on the page.
  PageOrigins texts;
  PageOrigins tables;
  PageOrigins pictures;
  auto note = [](const auto& prov, PageOrigins* into) {
    for (const auto& entry : prov) {
      if (entry.has_bbox() && entry.bbox().has_coord_origin() &&
          entry.bbox().coord_origin() != docv1::COORD_ORIGIN_UNSPECIFIED) {
        into->try_emplace(entry.page_no(), entry.bbox().coord_origin());
      }
    }
  };
  for (const auto& item : document.texts()) {
    if (item.item_case() == docv1::BaseTextItem::kCode) {
      note(item.code().prov(), &texts);
    } else if (const auto* base = text_base_of(item); base != nullptr) {
      note(base->prov(), &texts);
    }
  }
  for (const auto& table : document.tables()) note(table.prov(), &tables);
  for (const auto& picture : document.pictures()) note(picture.prov(), &pictures);
  texts.merge(tables);
  texts.merge(pictures);
  return texts;
}

PageSpace page_space(const docv1::Document& document, int page_number,
                     const pdfv1::PageInfo& info, const PageOrigins& origins) {
  const auto found = origins.find(page_number);
  return with_origin(sized_space(document, page_number, info),
                     found == origins.end() ? std::nullopt
                                            : std::optional<docv1::CoordOrigin>(found->second));
}

PageSpace page_space(const docv1::Document& document, int page_number,
                     const pdfv1::PageInfo& info) {
  return with_origin(sized_space(document, page_number, info),
                     page_origin(document, page_number));
}

namespace {

PageSpace sized_space(const docv1::Document& document, int page_number,
                      const pdfv1::PageInfo& info) {
  PageSpace space(info);
  const double width_pts = space.frame.display_width();
  const double height_pts = space.frame.display_height();
  const auto found = document.pages().find(page_number);
  const bool sized = found != document.pages().end() &&
                     found->second.size().width() > 0 && found->second.size().height() > 0;
  const bool points = found != document.pages().end() && found->second.has_unit() &&
                      found->second.unit() == kPointsUnit;
  if (sized && !points && width_pts > 0 && height_pts > 0) {
    space.scale_x = found->second.size().width() / width_pts;
    space.scale_y = found->second.size().height() / height_pts;
    space.origin = docv1::COORD_ORIGIN_TOPLEFT;
  }
  return space;
}

}  // namespace

docv1::BoundingBox page_box(const std::array<double, 4>& placed, const PageSpace& space) {
  docv1::BoundingBox box;
  const auto [left, top, right, bottom] = placed;
  box.set_l(left * space.scale_x);
  box.set_r(right * space.scale_x);
  if (space.origin == docv1::COORD_ORIGIN_TOPLEFT) {
    box.set_t(top * space.scale_y);
    box.set_b(bottom * space.scale_y);
  } else {
    const double height = space.frame.display_height();
    box.set_t((height - top) * space.scale_y);
    box.set_b((height - bottom) * space.scale_y);
  }
  box.set_coord_origin(space.origin);
  return box;
}

docv1::BoundingBox page_box(const pdfv1::BoundingBox& rect, const PageSpace& space) {
  return page_box(space.frame.place(rect), space);
}

// The union of two boxes in the same space and origin.
void grow(docv1::BoundingBox* into, const docv1::BoundingBox& box, bool* any) {
  if (!*any) {
    *into = box;
    *any = true;
    return;
  }
  const bool top_left = box.coord_origin() == docv1::COORD_ORIGIN_TOPLEFT;
  into->set_l(std::min(into->l(), box.l()));
  into->set_r(std::max(into->r(), box.r()));
  into->set_t(top_left ? std::min(into->t(), box.t()) : std::max(into->t(), box.t()));
  into->set_b(top_left ? std::max(into->b(), box.b()) : std::min(into->b(), box.b()));
}

void add_source(const std::string& engine,
                google::protobuf::RepeatedPtrField<docv1::SourceType>* sources) {
  auto* collector = sources->Add()->mutable_collector();
  collector->set_collector("grparse");
  if (!engine.empty()) collector->set_model(engine);
}

void add_prov(int page, const docv1::BoundingBox& box, int32_t chars,
              google::protobuf::RepeatedPtrField<docv1::ProvenanceItem>* prov) {
  auto* entry = prov->Add();
  entry->set_page_no(page);
  *entry->mutable_bbox() = box;
  entry->mutable_charspan()->set_start(0);
  entry->mutable_charspan()->set_end(chars);
}

// Fills the parts every text item of the subtree shares.
docv1::TextItemBase* start_text(docv1::TextItemBase* base, const std::string& self_ref,
                                const std::string& parent, docv1::DocItemLabel label,
                                const std::string& text, const std::string& engine) {
  base->set_self_ref(self_ref);
  base->mutable_parent()->set_ref(parent);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_label(label);
  base->set_text(text);
  base->set_orig(text);
  add_source(engine, base->mutable_source());
  return base;
}

std::string add_field_item(int page, const docv1::BoundingBox& box, const std::string& parent,
                           const std::string& engine, docv1::Document* document) {
  std::string field_ref = "#/field_items/" + std::to_string(document->field_items_size());
  docv1::FieldItem* item = document->add_field_items();
  item->set_self_ref(field_ref);
  item->mutable_parent()->set_ref(parent);
  item->set_content_layer(docv1::CONTENT_LAYER_BODY);
  item->set_label(docv1::DOC_ITEM_LABEL_FIELD_ITEM);
  add_prov(page, box, 0, item->mutable_prov());
  add_source(engine, item->mutable_source());
  return field_ref;
}

std::string add_field_region(const std::string& parent, const std::string& engine,
                             docv1::Document* document) {
  std::string region_ref = "#/field_regions/" + std::to_string(document->field_regions_size());
  docv1::FieldRegionItem* region = document->add_field_regions();
  region->set_self_ref(region_ref);
  region->mutable_parent()->set_ref(parent);
  region->set_content_layer(docv1::CONTENT_LAYER_BODY);
  region->set_label(docv1::DOC_ITEM_LABEL_FIELD_REGION);
  add_source(engine, region->mutable_source());
  return region_ref;
}

void set_widget_state(const pdfv1::FormField& field, docv1::FieldItem* item) {
  if (!field.name().empty()) item->set_field_name(field.name());
  item->set_field_kind(document_kind(field.kind()));
  const std::string value = field_value(field);
  if (!value.empty()) item->set_value(value);
  if (field.has_default_value()) item->set_default_value(field.default_value());
  if (field.has_flags()) item->set_field_flags(field.flags());
  if (field.has_appearance_state()) item->set_appearance_state(field.appearance_state());
  const bool read_only =
      field.read_only() || (field.has_flags() && (field.flags() & kFieldFlagReadOnly) != 0);
  item->set_read_only(read_only);
  if (field.has_alternate_name()) item->set_description(field.alternate_name());
  for (int index = 0; index < field.options_size(); ++index) {
    item->add_options(field.options(index));
    if (!value.empty() && field.options(index) == value && !item->has_selected_index()) {
      item->set_selected_index(index);
    }
  }
}

std::string add_value_child(const pdfv1::FormField& field, int page,
                            const docv1::BoundingBox& box, const std::string& field_ref,
                            const std::string& engine, docv1::Document* document) {
  const std::string value = field_value(field);
  std::string value_ref = "#/texts/" + std::to_string(document->texts_size());
  switch (field.kind()) {
    case pdfv1::FORM_FIELD_KIND_CHECK_BOX:
    case pdfv1::FORM_FIELD_KIND_RADIO_BUTTON: {
      // The state name shown (Yes, Off, a radio export value), labelled the
      // way the upstream model labels a check box.
      std::string state = field.has_appearance_state() ? field.appearance_state() : value;
      if (state.starts_with('/')) state.erase(0, 1);
      auto* base = start_text(document->add_texts()->mutable_text()->mutable_base(), value_ref,
                              field_ref,
                              button_selected(field) ? docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED
                                                     : docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED,
                              state, engine);
      add_prov(page, box, static_cast<int32_t>(utf8_codepoint_count(state)),
               base->mutable_prov());
      return value_ref;
    }
    case pdfv1::FORM_FIELD_KIND_PUSH_BUTTON:
    case pdfv1::FORM_FIELD_KIND_SIGNATURE:
      // A push button holds no value; a signature's value is a signature
      // dictionary, reported through the backend's signature family.
      return {};
    default: {
      // Text and choice fields. Upstream's two value kinds: a slot the
      // reader may fill, or a value the form fixes.
      const bool read_only =
          field.read_only() || (field.has_flags() && (field.flags() & kFieldFlagReadOnly) != 0);
      auto* value_item = document->add_texts()->mutable_field_value();
      auto* base = start_text(value_item->mutable_base(), value_ref, field_ref,
                              docv1::DOC_ITEM_LABEL_FIELD_VALUE, value, engine);
      value_item->set_kind(read_only ? "read_only" : "fillable");
      add_prov(page, box, static_cast<int32_t>(utf8_codepoint_count(value)),
               base->mutable_prov());
      return value_ref;
    }
  }
}

std::vector<int> running_pages(const docv1::Document& document) {
  const std::map<int, double> heights = document_page_heights(document);
  std::vector<int> pages;
  pages.reserve(static_cast<size_t>(document.body().children_size()));
  int current = 0;
  for (const auto& child : document.body().children()) {
    if (const auto placement = item_placement(document, child.ref(), heights)) {
      current = placement->page;
    }
    pages.push_back(current);
  }
  return pages;
}

}  // namespace grparse::pdf_form
