#pragma once

// Writes one page's keying (form_keying::assign and plan) into a finished
// Document: a field item per key with the values it names, placed where the
// plan says, and the printed text that became a key taken out of the body.

#include <optional>
#include <set>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "form_keying/plan.h"
#include "form_keying/types.h"
#include "form_keying_page.h"
#include "grparse/pdf_form_widgets.h"

namespace grparse::pdf_form {

// Everything the steps of one page's fold read.
struct PageFold {
  const PdfPageWidgets& page;
  const KeyingPage& read;
  const form_keying::Assignment& assignment;
  const form_keying::Plan& plan;
  const std::string& engine;
  ai::pipestream::document::v1::Document* document;
};

// Folds the page:
// - a paragraph that is one field's whole key and holds its widgets becomes
//   that field item where it stands, its text the key (a list item keeps
//   its place in the list and holds the field item);
// - the fields of a table cell go into a field region the cell points to,
//   after the cell's own text when that is neither their key nor a value;
// - every other field goes into the body among the page's blocks, where it
//   reads by geometry, each run of fields in a field region of its own;
// - a widget the keying leaves out (a push button, a widget without area)
//   keeps a field item of its own, with its state and no key;
// - a block that gave some of its text cells to keys keeps the rest.
// Blocks that gave all their text to keys, and blocks that only show a
// widget's value again, leave the document: their references append to
// `removed` for one remove_text_items call after the last page, so the
// references this fold writes stay valid until then.
// Returns the region of the fields after the page's last block, when there
// are any. On a page without a block left it is not in the body yet: it
// belongs after the page (PageBody::add_last_region).
[[nodiscard]] std::optional<std::string> fold_keyed_page(const PageFold& fold,
                                                         std::set<std::string>* removed);

// The steps, shared between the sources of the fold.

// The box around a unit's values and its key, on the rendered page.
form_keying::Box unit_box(const PageFold& fold, const form_keying::Unit& unit);

// A field item for `unit` under `parent`: the key (a new field_key text at
// the key's box, or the existing item `key_ref` when given), one value per
// widget, then the hint. The typed widget state is the widget's when the
// unit has one widget; with several, each property all of them share.
// Returns the field's reference; the caller lists it under the parent.
std::string add_unit_field(const PageFold& fold, const form_keying::Unit& unit,
                           const std::string& parent, const std::string& key_ref = {});

// A field item for a widget the keying left out, under `parent`.
std::string add_bare_field(const PageFold& fold, size_t widget, const std::string& parent);

// The table cell fields of the plan.
void fold_table_cells(const PageFold& fold);

}  // namespace grparse::pdf_form
