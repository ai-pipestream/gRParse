#pragma once

// What the canonical JSON cases share: small documents, and what a rendered one
// must or must not contain.

#include <stdexcept>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "support/check.h"

namespace canonical_json_test {

namespace docv1 = ai::pipestream::document::v1;

using grparse_test::require;

inline void require_eq(const std::string& actual, const std::string& expected,
                const std::string& message) {
  if (actual != expected) {
    throw std::runtime_error(message + "\nexpected: " + expected +
                             "\nactual:   " + actual);
  }
}

inline void require_contains(const std::string& haystack, const std::string& needle,
                      const std::string& message) {
  if (!haystack.contains(needle)) {
    throw std::runtime_error(message + " (missing: " + needle + ")\nrendered:\n" +
                             haystack);
  }
}

inline void require_absent(const std::string& haystack, const std::string& needle,
                    const std::string& message) {
  if (haystack.contains(needle)) {
    throw std::runtime_error(message + " (unexpected: " + needle + ")\nrendered:\n" +
                             haystack);
  }
}

// -- document fixtures ------------------------------------------------------

inline docv1::Document base_document(const std::string& name) {
  docv1::Document document;
  document.set_schema_name("docling_document_v2");  // wire-internal, replaced
  document.set_version("0.0.0");                    // wire-internal, replaced
  document.set_name(name);
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  document.mutable_body()->set_name("_root_");
  document.mutable_furniture()->set_self_ref("#/furniture");
  document.mutable_furniture()->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
  document.mutable_furniture()->set_name("_root_");
  return document;
}

inline docv1::TextItemBase* text_base(docv1::Document* document,
                               docv1::BaseTextItem::ItemCase variant,
                               docv1::DocItemLabel label, const std::string& text) {
  const std::string ref = "#/texts/" + std::to_string(document->texts_size());
  auto* item = document->add_texts();
  docv1::TextItemBase* base = nullptr;
  switch (variant) {
    case docv1::BaseTextItem::kTitle: base = item->mutable_title()->mutable_base(); break;
    case docv1::BaseTextItem::kSectionHeader:
      base = item->mutable_section_header()->mutable_base();
      break;
    case docv1::BaseTextItem::kListItem:
      base = item->mutable_list_item()->mutable_base();
      break;
    case docv1::BaseTextItem::kFormula: base = item->mutable_formula()->mutable_base(); break;
    case docv1::BaseTextItem::kFieldHeading:
      base = item->mutable_field_heading()->mutable_base();
      break;
    case docv1::BaseTextItem::kFieldValue:
      base = item->mutable_field_value()->mutable_base();
      break;
    default: base = item->mutable_text()->mutable_base(); break;
  }
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/body");
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_label(label);
  base->set_orig(text);
  base->set_text(text);
  document->mutable_body()->add_children()->set_ref(ref);
  return base;
}

}  // namespace canonical_json_test
