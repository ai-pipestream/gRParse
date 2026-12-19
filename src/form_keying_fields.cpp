#include "form_keying_fold.h"

#include "form_keying/geometry.h"
#include "grparse/document_assembly.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;
namespace fk = form_keying;

const pdfv1::FormField& widget_of(const PageFold& fold, int value) {
  return fold.page.fields[static_cast<size_t>(
      fold.assignment.values[static_cast<size_t>(value)].widget)];
}

// Clears every typed property of `shared` that `other` states differently.
void keep_common(const docv1::FieldItem& other, docv1::FieldItem* shared) {
  if (shared->has_field_name() != other.has_field_name() ||
      shared->field_name() != other.field_name()) {
    shared->clear_field_name();
  }
  if (shared->has_field_kind() != other.has_field_kind() ||
      shared->field_kind() != other.field_kind()) {
    shared->clear_field_kind();
  }
  if (shared->has_value() != other.has_value() || shared->value() != other.value()) {
    shared->clear_value();
  }
  if (shared->has_default_value() != other.has_default_value() ||
      shared->default_value() != other.default_value()) {
    shared->clear_default_value();
  }
  if (shared->has_field_flags() != other.has_field_flags() ||
      shared->field_flags() != other.field_flags()) {
    shared->clear_field_flags();
  }
  if (shared->has_appearance_state() != other.has_appearance_state() ||
      shared->appearance_state() != other.appearance_state()) {
    shared->clear_appearance_state();
  }
  if (shared->has_read_only() != other.has_read_only() ||
      shared->read_only() != other.read_only()) {
    shared->clear_read_only();
  }
  if (shared->has_description() != other.has_description() ||
      shared->description() != other.description()) {
    shared->clear_description();
  }
  const bool same_options =
      std::ranges::equal(shared->options(), other.options()) &&
      shared->has_selected_index() == other.has_selected_index() &&
      shared->selected_index() == other.selected_index();
  if (!same_options) {
    shared->clear_options();
    shared->clear_selected_index();
  }
}

docv1::FieldItem* field_at(docv1::Document* document, const std::string& field_ref) {
  // add_field_item always appends, and nothing removes fields during a fold.
  const int index = std::stoi(field_ref.substr(std::string_view("#/field_items/").size()));
  return document->mutable_field_items(index);
}

// A printed text of the page as a child of a field: its key or its hint.
std::string add_printed_text(const PageFold& fold, const fk::KeyText& printed,
                             docv1::DocItemLabel label, const std::string& field_ref) {
  docv1::Document* document = fold.document;
  std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* base = start_text(document->add_texts()->mutable_text()->mutable_base(), ref, field_ref,
                          label, printed.text, fold.engine);
  add_prov(fold.page.page_number, document_box(printed.box, fold.read.space),
           static_cast<int32_t>(utf8_codepoint_count(printed.text)), base->mutable_prov());
  return ref;
}

}  // namespace

fk::Box unit_box(const PageFold& fold, const fk::Unit& unit) {
  std::vector<fk::Box> boxes;
  for (const int value : unit.values) {
    boxes.push_back(fold.assignment.values[static_cast<size_t>(value)].box);
  }
  if (unit.key >= 0) boxes.push_back(fold.assignment.key_texts[static_cast<size_t>(unit.key)].box);
  return fk::enclosing(boxes);
}

std::string add_unit_field(const PageFold& fold, const fk::Unit& unit, const std::string& parent,
                           const std::string& key_ref) {
  docv1::Document* document = fold.document;
  const int page = fold.page.page_number;
  const std::string field_ref = add_field_item(
      page, document_box(unit_box(fold, unit), fold.read.space), parent, fold.engine, document);

  docv1::FieldItem shared;
  bool first = true;
  for (const int value : unit.values) {
    docv1::FieldItem state;
    set_widget_state(widget_of(fold, value), &state);
    if (first) {
      shared = std::move(state);
      first = false;
    } else {
      keep_common(state, &shared);
    }
  }
  field_at(document, field_ref)->MergeFrom(shared);

  std::vector<std::string> children;
  if (!key_ref.empty()) {
    children.push_back(key_ref);
  } else if (unit.key >= 0) {
    children.push_back(
        add_printed_text(fold, fold.assignment.key_texts[static_cast<size_t>(unit.key)],
                         docv1::DOC_ITEM_LABEL_FIELD_KEY, field_ref));
  }
  for (const int value : unit.values) {
    const fk::Box& box = fold.assignment.values[static_cast<size_t>(value)].box;
    std::string value_ref =
        add_value_child(widget_of(fold, value), page, document_box(box, fold.read.space),
                        field_ref, fold.engine, document);
    if (!value_ref.empty()) children.push_back(std::move(value_ref));
  }
  if (unit.hint >= 0) {
    children.push_back(
        add_printed_text(fold, fold.assignment.key_texts[static_cast<size_t>(unit.hint)],
                         docv1::DOC_ITEM_LABEL_FIELD_HINT, field_ref));
  }
  docv1::FieldItem* field = field_at(document, field_ref);
  for (const std::string& child : children) field->add_children()->set_ref(child);
  return field_ref;
}

std::string add_bare_field(const PageFold& fold, size_t widget, const std::string& parent) {
  docv1::Document* document = fold.document;
  const pdfv1::FormField& field = fold.page.fields[widget];
  const docv1::BoundingBox box = document_box(fold.read.widgets[widget].box, fold.read.space);
  const std::string field_ref =
      add_field_item(fold.page.page_number, box, parent, fold.engine, document);
  set_widget_state(field, field_at(document, field_ref));
  const std::string value_ref =
      add_value_child(field, fold.page.page_number, box, field_ref, fold.engine, document);
  if (!value_ref.empty()) field_at(document, field_ref)->add_children()->set_ref(value_ref);
  return field_ref;
}

}  // namespace grparse::pdf_form
