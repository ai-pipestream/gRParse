#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "grparse/collector_cancel.h"
#include "grparse/warning.h"

namespace grparse {

// PDF AcroForm widgets folded into the Document's form subtree.
//
// The upstream model keeps a PDF widget's raw state (rect, /V, /TU, the
// field name and type, the inherited /Ff mask and the widget's /AS) on the
// parsed page's PdfWidget list, outside the document. Here every widget a
// PdfBackendService reports becomes a FieldItem in Document.field_items,
// carrying that state in typed fields, under one FieldRegionItem per page
// in the body: the field-region shape upstream's own form model builds.
// The fold runs after the body is final, so it works the same whichever
// path produced the body (the inspector's fast path, the CV path, a
// collector merge): only the widgets come from the backend.

// The widgets of one page as the backend reported them, with the page's
// PageInfo so the fold can map the contract's page space (in whichever
// frame PageInfo.page_space names, before /Rotate) onto the document's own
// page space, the way the page source maps text cells.
struct PdfPageWidgets {
  // One-based, the numbering Document.pages uses.
  int page_number = 0;
  ai::protomolt::parse::pdf::v1::PageInfo page_info;
  std::vector<ai::protomolt::parse::pdf::v1::FormField> fields;

  // The rest is read only for PdfFormKeying::kGeometric, which chooses each
  // key from the text printed around the widgets: the page's text cells and
  // painted paths in the same frame as the widgets' rects, and whether the
  // backend sent each family for this page. `content_gap` says why not when
  // either is false.
  std::vector<ai::protomolt::parse::pdf::v1::TextCell> text_cells;
  std::vector<ai::protomolt::parse::pdf::v1::VectorShape> shapes;
  bool text_cells_read = false;
  bool shapes_read = false;
  std::string content_gap;
  // The gap is a time limit that ran out; `content_gap` names it.
  bool content_timed_out = false;
};

// How the folded fields get their keys.
enum class PdfFormKeying {
  // From the widget itself: its tooltip, else its field name
  // (fold_pdf_form_widgets).
  kWidget,
  // From the text printed on the page around the widgets
  // (pdf_form_geometric.h).
  kGeometric,
};

// Folds the widgets into `document`: a FieldRegionItem per page that has
// any, inserted into the body after the last body item on that page or an
// earlier one, holding one FieldItem per widget in reading order (top to
// bottom, then left to right; ties keep the backend's /Annots order). Each
// FieldItem carries a field_key text (the tooltip, else the field name)
// and a value child: a field_value text for text and choice fields (kind
// "fillable", or "read_only" when /Ff says so), a checkbox_selected or
// checkbox_unselected text for check boxes and radio buttons (selected
// when the widget's /AS names a state other than /Off), none for push
// buttons and signatures.
//
// Boxes land in the page's space, measured on the page as rendered (the
// CropBox with /Rotate applied, see PdfPageFrame): a page whose
// PageItem.unit is "pt", or that has no size, keeps points; otherwise boxes
// scale by the page's size over its rendered size in points (the CV path's
// raster pixels). The origin
// follows the boxes already on that page, top-left when there are none and
// the page is sized, bottom-left for points. Items are attributed to the
// collector "grparse" with `engine` as the model. Deterministic: the same
// widgets always yield the same items in the same order.
void fold_pdf_form_widgets(const std::vector<PdfPageWidgets>& pages, const std::string& engine,
                           ai::pipestream::document::v1::Document* document);

// What one backend answered for the form-field family.
struct PdfWidgetFetch {
  bool ok = false;
  // The transport or load failure when !ok.
  std::string error;
  // !ok because a time limit ran out; `error` names it.
  bool timed_out = false;
  // The backend answered but does not read form fields (or predates the
  // family); `pages` is empty. A document without widgets is not this: it
  // comes back ok with no pages.
  bool unsupported = false;
  // The engine name the backend reported in its Parse header.
  std::string engine;
  // Pages that carry at least one widget, in page order.
  std::vector<PdfPageWidgets> pages;
  // What the backend's trailer says about this answer when ok: one
  // WARNING_CODE_BACKEND_CONTENT_SKIPPED for each thing the engine said it
  // skipped or repaired (naming the page where the engine named one), and a
  // WARNING_CODE_BACKEND_COUNT_MISMATCH when the trailer counts a number of
  // form fields other than the number that arrived. `pages` then holds what
  // did arrive, not the whole form.
  std::vector<Warning> warnings;
};

// One Parse call for PDF_FAMILY_FORM_FIELDS over every page, with the
// same content-addressed handshake the page source uses (hash only, then
// the bytes once on LOAD_STATUS_BYTES_REQUIRED; GRPARSE_PDF_BACKEND_
// HANDSHAKE=off sends the bytes up front). Never throws.
PdfWidgetFetch fetch_pdf_form_widgets(const std::string& bytes, const std::string& target,
                                      std::chrono::system_clock::time_point deadline);

// The post-parse step source_parse runs on a PDF: when GRPARSE_PDF_BACKEND
// names backends, asks them in configured order for the widgets (the
// first that answers wins; consensus mode needs no vote, the widgets are
// stored state, not a reading) and folds them into `document`. Returns
// the warnings the step leaves for the caller:
// - none when a backend that reads form fields answered cleanly, whether it
//   sent widgets or said the document has none (FAMILY_SUPPORT_ABSENT_IN_
//   DOCUMENT), and none when no backend is configured;
// - the answering backend's own (PdfWidgetFetch::warnings) when it said the
//   widgets it sent are not the whole form;
// - one WARNING_CODE_FORM_FIELDS_UNSUPPORTED naming the backends when every
//   one answered and none reads the family (FAMILY_SUPPORT_UNSUPPORTED_BY_
//   BACKEND, or no verdict at all): the document may have a form that
//   nothing here could see, which is not the first case;
// - one WARNING_CODE_FORM_FIELDS_UNREADABLE naming the failures when no
//   backend answered for the family and at least one failed (unreachable,
//   could not load the document, broke off mid-answer, or the setting is
//   malformed), since the one that failed might have read the form.
// In the last two the document is left as it was. With GRPARSE_PDF_BACKEND
// unset no PDF is read at all, so there are no widgets to fold.
// False when GRPARSE_PDF_BACKEND names no backend, so no PDF is read here
// and fold_pdf_form_widgets_from_backend has nothing to ask. A malformed
// setting counts as configured: the fold then names the failure.
bool pdf_form_widget_backend_configured();

// What the configured backends answered for the form-field family, with
// nothing folded yet: the half of the step that calls another service. A
// caller that has the bytes before it has the finished body (the stream,
// whose legs make their calls off the reactor and fold once the pages are
// whole) asks here and folds later with fold_pdf_form_widgets.
struct PdfFormWidgetAnswer {
  // A backend that reads form fields answered: `pages` is the document's
  // form as that backend sent it, empty when it said the document has none.
  // False when no backend is configured, when none of them reads the family
  // and when none could be asked; `warnings` then says which, and there is
  // nothing to fold.
  bool answered = false;
  // The answering backend's engine name, the model the folded items name.
  std::string engine;
  std::vector<PdfPageWidgets> pages;
  // The warnings fold_pdf_form_widgets_from_backend documents above.
  std::vector<Warning> warnings;
};

// `precomputed_sha256`, when non-empty, is the hex SHA-256 of `bytes` a
// caller already has (the CV leg's), used in place of hashing them again.
// `cancelled` ends the backend call with the inbound call that asked for
// it; the answer is then an unread form, for a caller that is gone.
// For PdfFormKeying::kGeometric the backend that sent the widgets is asked
// once more, for the text cells and painted paths of the pages that have
// widgets (PdfPageWidgets::text_cells, shapes); a failure of that second
// call leaves the widgets in the answer and the reason on each page.
// Never throws.
PdfFormWidgetAnswer fetch_pdf_form_widgets_from_backend(
    const std::string& bytes, std::chrono::system_clock::time_point deadline,
    const std::string& precomputed_sha256 = {}, CollectorCancelled cancelled = {},
    PdfFormKeying keying = PdfFormKeying::kWidget);

// The fetch above, then the fold when a backend answered: fold_pdf_form_
// widgets, or for PdfFormKeying::kGeometric fold_pdf_form_widgets_geometric
// (pdf_form_geometric.h), whose warnings follow the fetch's.
std::vector<Warning> fold_pdf_form_widgets_from_backend(
    const std::string& bytes, std::chrono::system_clock::time_point deadline,
    ai::pipestream::document::v1::Document* document,
    const std::string& precomputed_sha256 = {},
    PdfFormKeying keying = PdfFormKeying::kWidget);

}  // namespace grparse
