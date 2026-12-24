// The check that every reference in a document leads somewhere.

#include "cases.h"
#include "common.h"

#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/docling_map.h"
#include "support/check.h"

namespace docling_map_test {

namespace {

// True when some error mentions every fragment given.
bool reported(const std::vector<std::string>& errors,
              const std::vector<std::string>& fragments) {
  for (const std::string& error : errors) {
    bool all = true;
    for (const std::string& fragment : fragments) {
      if (!error.contains(fragment)) {
        all = false;
        break;
      }
    }
    if (all) return true;
  }
  return false;
}

}  // namespace

void verify_integrity_errors_flag_broken_references() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  // A dangling child under the body.
  document.mutable_body()->add_children()->set_ref("#/texts/9");
  // A text whose parent never lists it.
  auto* base = document.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->mutable_parent()->set_ref("#/body");
  const auto errors = grparse::docling_integrity_errors(document);
  bool dangling = false;
  bool unlisted = false;
  for (const std::string& error : errors) {
    if (error.find("#/texts/9") != std::string::npos &&
        error.find("does not resolve") != std::string::npos) {
      dangling = true;
    }
    if (error.find("does not list #/texts/0") != std::string::npos) {
      unlisted = true;
    }
  }
  require(dangling, "a dangling child reference is reported");
  require(unlisted, "a parent not listing its child is reported");

  docv1::Document empty_ref;
  empty_ref.add_texts()->mutable_text()->mutable_base();
  require(!grparse::docling_integrity_errors(empty_ref).empty(),
          "an item with an empty self_ref is reported");
}

// The four form arenas link like every other arena, so they are held to the
// same contract: self_ref shape, parent resolution, children resolution, and
// the item_refs their graph cells point at.
void verify_integrity_errors_cover_the_form_arenas() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");

  // A key-value item under a parent that does not exist, with a graph cell
  // pointing at an absent text item.
  auto* key_value = document.add_key_value_items();
  key_value->set_self_ref("#/key_value_items/0");
  key_value->mutable_parent()->set_ref("#/groups/7");
  auto* cell = key_value->mutable_graph()->add_cells();
  cell->set_cell_id(1);
  cell->mutable_item_ref()->set_ref("#/texts/4");

  // A form item whose child does not exist.
  auto* form = document.add_form_items();
  form->set_self_ref("#/form_items/0");
  form->mutable_parent()->set_ref("#/body");
  form->add_children()->set_ref("#/field_items/9");
  document.mutable_body()->add_children()->set_ref("#/form_items/0");

  // A field region with no self_ref at all.
  document.add_field_regions()->mutable_parent()->set_ref("#/body");

  // A field item duplicating a self_ref already taken.
  auto* field = document.add_field_items();
  field->set_self_ref("#/form_items/0");
  field->add_prov()->set_page_no(0);

  const auto errors = grparse::docling_integrity_errors(document);
  require(reported(errors, {"#/groups/7", "#/key_value_items/0", "does not resolve"}),
          "an unresolvable key-value parent is reported");
  require(reported(errors, {"graph cell item_ref", "#/texts/4", "does not resolve"}),
          "an unresolvable graph-cell item_ref is reported");
  require(reported(errors, {"#/field_items/9", "#/form_items/0", "does not resolve"}),
          "an unresolvable form child is reported");
  require(reported(errors, {"empty self_ref"}),
          "a field region with no self_ref is reported");
  require(reported(errors, {"duplicate self_ref", "#/form_items/0"}),
          "a field item reusing a taken self_ref is reported");
  require(reported(errors, {"page_no 0", "1-based"}),
          "provenance on the proto3 default page is reported");

  // The same shapes, wired correctly, are clean.
  docv1::Document sound;
  sound.mutable_body()->set_self_ref("#/body");
  sound.mutable_furniture()->set_self_ref("#/furniture");
  auto* text = sound.add_texts()->mutable_text()->mutable_base();
  text->set_self_ref("#/texts/0");
  text->mutable_parent()->set_ref("#/form_items/0");
  text->add_prov()->set_page_no(1);
  auto* sound_form = sound.add_form_items();
  sound_form->set_self_ref("#/form_items/0");
  sound_form->mutable_parent()->set_ref("#/body");
  sound_form->add_children()->set_ref("#/texts/0");
  sound_form->add_prov()->set_page_no(1);
  auto* sound_cell = sound_form->mutable_graph()->add_cells();
  sound_cell->set_cell_id(1);
  sound_cell->mutable_item_ref()->set_ref("#/texts/0");
  sound_cell->mutable_prov()->set_page_no(1);
  auto* region = sound.add_field_regions();
  region->set_self_ref("#/field_regions/0");
  region->mutable_parent()->set_ref("#/body");
  auto* sound_field = sound.add_field_items();
  sound_field->set_self_ref("#/field_items/0");
  sound_field->mutable_parent()->set_ref("#/body");
  auto* pair = sound.add_key_value_items();
  pair->set_self_ref("#/key_value_items/0");
  pair->mutable_parent()->set_ref("#/body");
  sound.mutable_body()->add_children()->set_ref("#/form_items/0");
  sound.mutable_body()->add_children()->set_ref("#/field_regions/0");
  sound.mutable_body()->add_children()->set_ref("#/field_items/0");
  sound.mutable_body()->add_children()->set_ref("#/key_value_items/0");
  const auto clean = grparse::docling_integrity_errors(sound);
  require(clean.empty(),
          "a sound form arena reports nothing: " +
              (clean.empty() ? std::string() : clean.front()));
}

}  // namespace docling_map_test
