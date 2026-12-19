#include "form_keying_fold.h"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <span>
#include <utility>

#include "document_tree_edit.h"
#include "form_keying/geometry.h"
#include "form_keying/reading_slots.h"
#include "form_keying/text.h"
#include "grparse/document_assembly.h"
#include "grparse/document_geometry.h"
#include "grparse/line_joiner.h"
#include "pdf_form_items.h"

namespace grparse::pdf_form {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace fk = form_keying;

constexpr std::string_view kTexts = "#/texts/";

docv1::BaseTextItem* text_item(docv1::Document* document, const std::string& ref) {
  if (!ref.starts_with(kTexts)) return nullptr;
  const int index = std::stoi(ref.substr(kTexts.size()));
  return index < document->texts_size() ? document->mutable_texts(index) : nullptr;
}

// Sets the item's box on the page to `box`; a second box on the same page
// goes, the one box now holds what the item keeps there.
void set_page_box(int page, const docv1::BoundingBox& box, int32_t chars,
                  docv1::TextItemBase* base) {
  google::protobuf::RepeatedPtrField<docv1::ProvenanceItem> prov;
  bool placed = false;
  for (docv1::ProvenanceItem& entry : *base->mutable_prov()) {
    if (entry.page_no() != page) {
      *prov.Add() = std::move(entry);
    } else if (!placed) {
      *entry.mutable_bbox() = box;
      entry.mutable_charspan()->set_start(0);
      entry.mutable_charspan()->set_end(chars);
      *prov.Add() = std::move(entry);
      placed = true;
    }
  }
  base->mutable_prov()->Swap(&prov);
}

// A paragraph that is a field's whole key becomes the field item in place.
void fold_inline(const PageFold& fold, int region, const fk::Unit& unit) {
  docv1::Document* document = fold.document;
  const std::string& host_ref = fold.read.refs[static_cast<size_t>(region)];
  docv1::BaseTextItem* host = text_item(document, host_ref);
  docv1::TextItemBase* base = host == nullptr ? nullptr : mutable_text_base_of(host);
  if (base == nullptr) return;
  if (host->item_case() == docv1::BaseTextItem::kListItem) {
    // The list stays a list of list items: the item keeps its place and its
    // marker and holds the field, and its text and box move to the key.
    const std::string key_ref = std::string(kTexts) + std::to_string(document->texts_size());
    docv1::TextItemBase key = *base;
    key.set_self_ref(key_ref);
    key.clear_children();
    key.set_label(docv1::DOC_ITEM_LABEL_FIELD_KEY);
    key.clear_label_raw();
    *document->add_texts()->mutable_text()->mutable_base() = std::move(key);
    const std::string field_ref = add_unit_field(fold, unit, host_ref, key_ref);
    parent_of(document, key_ref)->set_ref(field_ref);
    base = mutable_text_base_of(text_item(document, host_ref));
    base->clear_text();
    base->clear_orig();
    base->clear_prov();
    base->clear_spans();
    google::protobuf::RepeatedPtrField<docv1::RefItem> children;
    children.Add()->set_ref(field_ref);
    for (const docv1::RefItem& child : base->children()) *children.Add() = child;
    base->mutable_children()->Swap(&children);
    return;
  }
  const std::string parent = base->parent().ref();
  const std::string field_ref = add_unit_field(fold, unit, parent, host_ref);
  replace_child(children_of(document, parent), host_ref, field_ref);
  base = mutable_text_base_of(text_item(document, host_ref));
  const bool checkbox = base->label() == docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED ||
                        base->label() == docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED;
  base->mutable_parent()->set_ref(field_ref);
  base->set_label(docv1::DOC_ITEM_LABEL_FIELD_KEY);
  base->clear_label_raw();
  if (checkbox && unit.key >= 0) {
    // A check box block also boxes the drawn box, which is where the value
    // is: its key is located by its text alone.
    const fk::Box& key_box = fold.assignment.key_texts[static_cast<size_t>(unit.key)].box;
    set_page_box(fold.page.page_number, document_box(key_box, fold.read.space),
                 static_cast<int32_t>(utf8_codepoint_count(base->text())), base);
  }
}

// A block that gave some of its cells to keys keeps the others: its text
// is theirs, joined as lines, and its box closes around them.
void trim(const PageFold& fold, int region, const std::set<int>& used) {
  docv1::BaseTextItem* item =
      text_item(fold.document, fold.read.refs[static_cast<size_t>(region)]);
  docv1::TextItemBase* base = item == nullptr ? nullptr : mutable_text_base_of(item);
  if (base == nullptr) return;
  LineJoiner joiner;
  std::vector<fk::Box> boxes;
  for (const fk::TextCell& cell : fold.read.regions[static_cast<size_t>(region)].cells) {
    if (used.contains(cell.index)) continue;
    joiner.add(cell.text);
    boxes.push_back(cell.box);
  }
  if (boxes.empty()) return;
  base->set_text(joiner.take());
  base->set_orig(base->text());
  // Formatting runs counted positions in the text that was.
  base->clear_spans();
  set_page_box(fold.page.page_number, document_box(fk::enclosing(boxes), fold.read.space),
               static_cast<int32_t>(utf8_codepoint_count(base->text())), base);
}

// A checkbox block whose box is a widget: the widget's field shows the box,
// so the words of the block that stay in the body (none named the field)
// are text, or the one box would read as two.
void plain_checkbox_words(const PageFold& fold, const std::set<std::string>& leaving) {
  for (const int region : fold.read.checkbox_blocks) {
    const std::string& ref = fold.read.refs[static_cast<size_t>(region)];
    if (leaving.contains(ref) || fold.read.kept_whole.contains(region) ||
        fold.plan.hosts.contains(region)) {
      continue;
    }
    docv1::BaseTextItem* item = text_item(fold.document, ref);
    docv1::TextItemBase* base = item == nullptr ? nullptr : mutable_text_base_of(item);
    if (base == nullptr || item->item_case() != docv1::BaseTextItem::kText) continue;
    if (base->label() == docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED ||
        base->label() == docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED) {
      base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    }
  }
}

// Where the page's blocks sit among the body's children, for the fields to
// be placed among them.
struct Siblings {
  // Positions in the body's child list, and each block's box on the page.
  std::vector<int> positions;
  std::vector<fk::Box> boxes;
};

class BlockBoxes {
 public:
  explicit BlockBoxes(const PageFold& fold) : fold_(fold) {
    for (size_t id = 0; id < fold.read.refs.size(); ++id) {
      boxes_.emplace(fold.read.refs[id], fold.read.regions[id].box);
    }
  }

  // The box of an item on this page, a group's being the box around its
  // members'; nullopt for an item with nothing on this page.
  std::optional<fk::Box> of(const std::string& ref, int depth = 0) const {
    if (const auto found = boxes_.find(ref); found != boxes_.end()) return found->second;
    if (!ref.starts_with("#/groups/") || depth > 32) return std::nullopt;
    const auto* children = children_of(fold_.document, ref);
    if (children == nullptr) return std::nullopt;
    std::vector<fk::Box> boxes;
    for (const docv1::RefItem& child : *children) {
      if (const auto box = of(child.ref(), depth + 1)) boxes.push_back(*box);
    }
    if (boxes.empty()) return std::nullopt;
    return fk::enclosing(boxes);
  }

 private:
  const PageFold& fold_;
  std::map<std::string, fk::Box> boxes_;
};

Siblings page_siblings(const PageFold& fold, const std::set<std::string>& leaving) {
  Siblings siblings;
  const BlockBoxes boxes(fold);
  const auto& children = fold.document->body().children();
  for (int index = 0; index < children.size(); ++index) {
    if (leaving.contains(children.Get(index).ref())) continue;
    if (const auto box = boxes.of(children.Get(index).ref())) {
      siblings.positions.push_back(index);
      siblings.boxes.push_back(*box);
    }
  }
  return siblings;
}

// One field waiting for its place in the body: a unit of the plan, or a
// widget the keying left out.
struct Waiting {
  std::optional<int> unit;
  size_t widget = 0;
  fk::Box box;
  // The boxes of its values, which place the region that holds it.
  std::vector<fk::Box> values;
};

// Puts a run of fields into a field region of its own; returns the region.
std::string add_run(const PageFold& fold, std::span<const Waiting> run) {
  docv1::Document* document = fold.document;
  const std::string region_ref = add_field_region("#/body", fold.engine, document);
  const int region_index = document->field_regions_size() - 1;
  std::vector<fk::Box> boxes;
  for (const Waiting& field : run) {
    boxes.insert(boxes.end(), field.values.begin(), field.values.end());
  }
  add_prov(fold.page.page_number, document_box(fk::enclosing(boxes), fold.read.space), 0,
           document->mutable_field_regions(region_index)->mutable_prov());
  for (const Waiting& field : run) {
    const std::string field_ref =
        field.unit.has_value()
            ? add_unit_field(fold, fold.plan.units[static_cast<size_t>(*field.unit)], region_ref)
            : add_bare_field(fold, field.widget, region_ref);
    document->mutable_field_regions(region_index)->add_children()->set_ref(field_ref);
  }
  return region_ref;
}

// The fields of the plan's `loose` units, then the widgets the keying left
// out, in that order.
std::vector<Waiting> waiting_fields(const PageFold& fold, const std::vector<int>& loose) {
  const fk::Plan& plan = fold.plan;
  std::vector<Waiting> waiting;
  for (const int unit : loose) {
    Waiting field;
    field.unit = unit;
    field.box = unit_box(fold, plan.units[static_cast<size_t>(unit)]);
    for (const int value : plan.units[static_cast<size_t>(unit)].values) {
      field.values.push_back(fold.assignment.values[static_cast<size_t>(value)].box);
    }
    waiting.push_back(std::move(field));
  }
  std::set<int> keyed;
  for (const fk::Value& value : fold.assignment.values) keyed.insert(value.widget);
  for (size_t widget = 0; widget < fold.page.fields.size(); ++widget) {
    if (keyed.contains(static_cast<int>(widget))) continue;
    Waiting field;
    field.widget = widget;
    field.box = fold.read.widgets[widget].box;
    field.values.push_back(field.box);
    waiting.push_back(std::move(field));
  }
  return waiting;
}

// The fields no block carries, each run in a region of its own, placed
// among the page's blocks by geometry: the blocks keep the body's order and
// the fields the order of their widgets.
void fold_loose(const PageFold& fold, const std::vector<Waiting>& waiting,
                const Siblings& siblings) {
  if (waiting.empty()) return;
  docv1::Document* document = fold.document;
  std::vector<fk::Box> boxes;
  for (const Waiting& field : waiting) boxes.push_back(field.box);
  const std::vector<int> slots = fk::text_slots(siblings.boxes, boxes);
  // (position in the body's child list, first field, one past the last).
  std::vector<std::array<size_t, 3>> runs;
  size_t placed = 0;
  for (size_t at = 0; at < slots.size(); ++at) {
    const auto slot = static_cast<size_t>(slots[at]);
    if (slot > placed) {
      runs.push_back({static_cast<size_t>(siblings.positions[at]), placed, slot});
      placed = slot;
    }
  }
  if (placed < waiting.size()) {
    // After the page's last block; on a page without one, after the last
    // child of this page or an earlier one.
    size_t position = 0;
    if (!siblings.positions.empty()) {
      position = static_cast<size_t>(siblings.positions.back()) + 1;
    } else {
      const std::vector<int> running = running_pages(*document);
      for (size_t index = 0; index < running.size(); ++index) {
        if (running[index] <= fold.page.page_number) position = index + 1;
      }
    }
    runs.push_back({position, placed, waiting.size()});
  }
  std::vector<std::pair<size_t, std::string>> inserts;
  for (const auto& [position, first, last] : runs) {
    inserts.emplace_back(position,
                         add_run(fold, std::span(waiting).subspan(first, last - first)));
  }
  google::protobuf::RepeatedPtrField<docv1::RefItem> children;
  const auto& existing = document->body().children();
  size_t next = 0;
  for (int index = 0; index <= existing.size(); ++index) {
    while (next < inserts.size() && inserts[next].first == static_cast<size_t>(index)) {
      children.Add()->set_ref(inserts[next].second);
      ++next;
    }
    if (index < existing.size()) *children.Add() = existing.Get(index);
  }
  *document->mutable_body()->mutable_children() = std::move(children);
}

}  // namespace

std::string add_unread_region(const PageFold& fold) {
  std::vector<int> loose(fold.plan.loose_items.begin(), fold.plan.loose_items.end());
  std::ranges::sort(loose);
  return add_run(fold, waiting_fields(fold, loose));
}

void fold_keyed_page(const PageFold& fold, std::set<std::string>* removed) {
  const fk::Plan& plan = fold.plan;
  // The blocks that leave: all their text became keys, or they only show a
  // widget's value again.
  std::set<std::string> leaving;
  for (const std::set<int>* regions : {&plan.dropped, &plan.duplicates}) {
    for (const int region : *regions) {
      const std::string& ref = fold.read.refs[static_cast<size_t>(region)];
      if (ref.starts_with(kTexts) && !fold.read.kept_whole.contains(region) &&
          !plan.hosts.contains(region)) {
        leaving.insert(ref);
      }
    }
  }
  const Siblings siblings = page_siblings(fold, leaving);

  // A paragraph the fold must leave whole cannot become a field in place:
  // its field goes with the fields no block carries.
  std::vector<int> loose;
  for (const auto& [form, units] : plan.form_items) {
    (void)form;
    loose.insert(loose.end(), units.begin(), units.end());
  }
  loose.insert(loose.end(), plan.loose_items.begin(), plan.loose_items.end());
  for (const auto& [region, unit] : plan.inline_items) {
    if (fold.read.kept_whole.contains(region) ||
        !fold.read.refs[static_cast<size_t>(region)].starts_with(kTexts)) {
      loose.push_back(unit);
      continue;
    }
    fold_inline(fold, region, plan.units[static_cast<size_t>(unit)]);
  }
  std::ranges::sort(loose);

  fold_table_cells(fold);

  fold_loose(fold, waiting_fields(fold, loose), siblings);

  for (const auto& [region, used] : plan.trimmed) {
    if (!fold.read.kept_whole.contains(region) && !plan.hosts.contains(region)) {
      trim(fold, region, used);
    }
  }
  plain_checkbox_words(fold, leaving);
  removed->insert(leaving.begin(), leaving.end());
}

}  // namespace grparse::pdf_form
