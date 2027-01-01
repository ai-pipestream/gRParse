#include "grparse/office_fold/object_fold.h"

#include <cstdlib>
#include <utility>

#include "grparse/document_assembly.h"
#include "grparse/office_fold/latex_scripts.h"
#include "grparse/office_fold/latex_symbols.h"
#include "grparse/office_fold/shape_fold.h"
#include "grparse/office_fold/starmath_latex.h"
#include "grparse/office_fold/value_convert.h"

namespace grparse::office_fold {

namespace {

// The command as LaTeX. One that says nothing, such as a comment, is set as
// the characters it is written with. Empty only when it is an empty group.
std::string formula_text(const std::string& command) {
  if (starmath_is_unfilled(command)) return {};
  std::string latex = starmath_to_latex(command);
  if (!latex.empty()) return latex;
  const std::string clean = clean_utf8(command);
  // Braces alone hold nothing to show, and neither does a quoted blank.
  bool shows = false;
  for (size_t at = 0; at < clean.size() && !shows;) {
    const char32_t c = next_code_point(clean, &at);
    shows = !is_space(c) && !draws_nothing(c) && c != U'\r' && c != U'{' && c != U'}' && c != U'"';
  }
  if (!shows) return {};
  return closed_text(quoted_piece(clean));
}

}  // namespace

std::string ObjectFold::add_formula(const officev1::EmbeddedObject& object,
                                    const ObjectBox& box,
                                    const std::string& parent,
                                    docv1::ContentLayer layer) {
  // A formula item's text is LaTeX; the command it came from stays in orig.
  std::string latex = formula_text(object.formula());
  if (latex.empty() && !object.has_gap()) {
    // An equation nobody filled in draws nothing. An item without text is
    // exported as a formula that could not be read, which it is with a gap.
    attachments_.register_object(object, std::string());
    return std::string();
  }
  TextHandle handle = arena_.add_text(
      TextKind::kFormula, docv1::DOC_ITEM_LABEL_FORMULA, layer, parent);
  const auto length = static_cast<long long>(utf8_codepoint_count(latex));
  handle.base->set_text(std::move(latex));
  handle.base->set_orig(object.formula());
  attachments_.register_object(object, handle.ref);
  if (arena_.document_type() == "text") arena_.name_formula(object.name(), handle.ref);
  arena_.add_prov(handle.base->mutable_prov(), object.page_index(),
                  box.page_local, box.l, box.t, box.r, box.b, 0,
                  length);
  return handle.ref;
}

std::string ObjectFold::add_inner_table(const officev1::EmbeddedObject& object,
                                        const ObjectBox& box,
                                        const std::string& parent,
                                        docv1::ContentLayer layer) {
  std::string table_ref;
  docv1::TableItem* item = arena_.add_table(layer, parent, &table_ref);
  arena_.fold_table(object.inner_table(), item);
  attachments_.register_object(object, table_ref);
  arena_.add_prov(item->mutable_prov(), object.page_index(), box.page_local,
                  box.l, box.t, box.r, box.b, 0, 0);
  // The workbook's cell grids are messages of their own on the wire, each
  // able to carry a gap; every one is about this table.
  arena_.report_gap_of(object.inner_table(), "embedded workbook table",
                       object.page_index(), table_ref);
  for (const officev1::EmbeddedSheet& sheet : object.inner_sheets()) {
    arena_.report_gap_of(sheet.table(),
                         "embedded workbook sheet '" + sheet.name() + "'",
                         object.page_index(), table_ref);
  }
  return table_ref;
}

std::string ObjectFold::add_inner_workbook(
    const officev1::EmbeddedObject& object, const ObjectBox& box,
    const std::string& parent, docv1::ContentLayer layer) {
  // One group for the object, then one sheet group per sheet, named after
  // it, holding that sheet's table. The sheet groups carry no SheetMeta:
  // that is what tells them from the sheets of the document itself.
  const std::string book_ref =
      arena_.add_group(parent, docv1::GROUP_LABEL_UNSPECIFIED, object.name(), layer)
          ->self_ref();
  attachments_.register_object(object, book_ref);
  for (const officev1::EmbeddedSheet& sheet : object.inner_sheets()) {
    const std::string sheet_ref =
        arena_.add_group(book_ref, docv1::GROUP_LABEL_SHEET, sheet.name(), layer)
            ->self_ref();
    std::string table_ref;
    docv1::TableItem* item = arena_.add_table(layer, sheet_ref, &table_ref);
    arena_.fold_table(sheet.table(), item);
    arena_.add_prov(item->mutable_prov(), object.page_index(), box.page_local,
                    box.l, box.t, box.r, box.b, 0, 0);
    arena_.report_gap_of(sheet.table(),
                         "embedded workbook sheet '" + sheet.name() + "'",
                         object.page_index(), table_ref);
  }
  // inner_table repeats the first sheet and is not folded a second time;
  // it is still a message that can carry a gap of its own.
  arena_.report_gap_of(object.inner_table(), "embedded workbook table",
                       object.page_index(), book_ref);
  return book_ref;
}

std::string ObjectFold::add_object_picture(
    const officev1::EmbeddedObject& object, const ObjectBox& box,
    const std::string& parent, docv1::ContentLayer layer) {
  std::string picture_ref;
  docv1::PictureItem* picture = arena_.add_picture(
      docv1::DOC_ITEM_LABEL_PICTURE, layer, parent, &picture_ref);
  if (!object.name().empty()) picture->mutable_shape()->set_name(object.name());
  attachments_.register_object(object, picture_ref);
  if (!object.replacement_image().empty()) {
    docv1::ImageRef* ref = picture->mutable_image();
    ref->set_mimetype(object.replacement_mime_type());
    ref->mutable_size()->set_width(static_cast<double>(object.width_twips()));
    ref->mutable_size()->set_height(static_cast<double>(object.height_twips()));
    ref->set_data(object.replacement_image());
  }
  arena_.add_prov(picture->mutable_prov(), object.page_index(), box.page_local,
                  box.l, box.t, box.r, box.b, 0, 0);
  return picture_ref;
}

void ObjectFold::emit(const officev1::EmbeddedObject& object,
                      const std::string& parent, docv1::ContentLayer layer) {
  ObjectBox box;
  box.page_local = !object.has_anchor();
  if (object.has_anchor()) {
    box.l = static_cast<double>(object.anchor().x());
    box.t = static_cast<double>(object.anchor().y());
  } else {
    box.l = static_cast<double>(object.position().x());
    box.t = static_cast<double>(object.position().y());
  }
  box.r = box.l + static_cast<double>(object.width_twips());
  box.b = box.t + static_cast<double>(object.height_twips());

  std::string item_ref;
  switch (object.kind()) {
    case officev1::EMBEDDED_OBJECT_KIND_FORMULA:
      item_ref = add_formula(object, box, parent, layer);
      break;
    case officev1::EMBEDDED_OBJECT_KIND_SPREADSHEET:
      // A workbook with several sheets keeps every one; a single sheet
      // stays the one table it always was.
      item_ref = object.inner_sheets_size() > 1
                     ? add_inner_workbook(object, box, parent, layer)
                     : add_inner_table(object, box, parent, layer);
      break;
    default:
      item_ref = add_object_picture(object, box, parent, layer);
      break;
  }
  arena_.report_gap_of(object,
                       object.name().empty()
                           ? std::string("embedded object")
                           : "embedded object '" + object.name() + "'",
                       object.page_index(), item_ref);
}

void ObjectFold::on_embedded_object(const officev1::EmbeddedObject& object) {
  if (object.kind() == officev1::EMBEDDED_OBJECT_KIND_CHART) {
    // Sheet and slide charts wait for the event that places them in the
    // reading order (the sheet's SheetChart, the slide's OLE2 shape); a
    // Writer chart is placed by its caret anchor as it arrives.
    if (arena_.document_type() == "spreadsheet"
        || arena_.document_type() == "presentation") {
      return charts_.hold(object);
    }
    const bool page_local = !object.has_anchor();
    const officev1::TwipsPoint& at =
        page_local ? object.position() : object.anchor();
    const double l = static_cast<double>(at.x());
    const double t = static_cast<double>(at.y());
    const bool header_object = object.in_header_footer();
    return charts_.emit(&object, nullptr, header_object ? "#/furniture" : "#/body",
                        header_object ? docv1::CONTENT_LAYER_FURNITURE
                                      : docv1::CONTENT_LAYER_BODY,
                        page_local, object.page_index(), l, t,
                        l + static_cast<double>(object.width_twips()),
                        t + static_cast<double>(object.height_twips()));
  }
  // A deck streams its objects ahead of the slides; each waits for the
  // OLE2 shape that places it on its slide.
  if (arena_.document_type() == "presentation") {
    pending_[object.page_index()].push_back(object);
    return;
  }
  // An object anchored in a header or footer is page furniture.
  if (object.in_header_footer()) {
    emit(object, "#/furniture", docv1::CONTENT_LAYER_FURNITURE);
    return;
  }
  emit(object, "#/body", docv1::CONTENT_LAYER_BODY);
}

bool ObjectFold::take_pending(int page_index, const officev1::TwipsPoint& at,
                              const std::string& parent,
                              docv1::ContentLayer layer) {
  auto found = pending_.find(page_index);
  if (found == pending_.end()) return false;
  std::deque<officev1::EmbeddedObject>& waiting = found->second;
  for (auto it = waiting.begin(); it != waiting.end(); ++it) {
    // Positions come from the same model geometry on both events; a twip
    // of slack covers unit rounding.
    if (std::llabs(it->position().x() - at.x()) <= 1 &&
        std::llabs(it->position().y() - at.y()) <= 1) {
      const officev1::EmbeddedObject object = std::move(*it);
      waiting.erase(it);
      if (waiting.empty()) pending_.erase(found);
      emit(object, parent, layer);
      return true;
    }
  }
  return false;
}

void ObjectFold::flush(const ShapeFold& shapes) {
  std::map<int, std::deque<officev1::EmbeddedObject>> waiting;
  waiting.swap(pending_);
  for (auto& [page_index, objects] : waiting) {
    // No shape claimed them, but they still sit on their slide.
    const std::string parent = shapes.slide_group_ref(page_index);
    for (const officev1::EmbeddedObject& object : objects) {
      emit(object, parent, docv1::CONTENT_LAYER_BODY);
    }
  }
}

}  // namespace grparse::office_fold
