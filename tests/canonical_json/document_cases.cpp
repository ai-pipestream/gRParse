// The document around them: identity, arenas, pages, and the lists put right.

#include "cases.h"
#include "common.h"

#include <cstddef>
#include <string>
#include <thread>
#include <vector>

#include "grparse/document_render.h"
#include "support/check.h"

namespace canonical_json_test {

// -- whole-document layout --------------------------------------------------

void verify_empty_document_layout_and_identity() {
  const docv1::Document document = base_document("empty");
  const std::string expected =
      "{\n"
      "  \"schema_name\": \"DoclingDocument\",\n"
      "  \"version\": \"1.10.0\",\n"
      "  \"name\": \"empty\",\n"
      "  \"furniture\": {\n"
      "    \"self_ref\": \"#/furniture\",\n"
      "    \"children\": [],\n"
      "    \"content_layer\": \"furniture\",\n"
      "    \"name\": \"_root_\",\n"
      "    \"label\": \"unspecified\"\n"
      "  },\n"
      "  \"body\": {\n"
      "    \"self_ref\": \"#/body\",\n"
      "    \"children\": [],\n"
      "    \"content_layer\": \"body\",\n"
      "    \"name\": \"_root_\",\n"
      "    \"label\": \"unspecified\"\n"
      "  },\n"
      "  \"groups\": [],\n"
      "  \"texts\": [],\n"
      "  \"pictures\": [],\n"
      "  \"tables\": [],\n"
      "  \"key_value_items\": [],\n"
      "  \"form_items\": [],\n"
      "  \"pages\": {}\n"
      "}";
  require_eq(grparse::render_canonical_json(document), expected,
             "empty document must match the canonical layout byte for byte");
}

void verify_identity_header_is_constant() {
  docv1::Document document = base_document("ident");
  document.clear_schema_name();
  document.clear_version();
  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"schema_name\": \"DoclingDocument\"",
                   "schema name is the dialect constant");
  require_contains(rendered, "\"version\": \"1.10.0\"",
                   "version is the dialect constant");
  require_absent(rendered, "docling_document_v2", "wire schema name never leaks");
}

// -- field arenas, empty-list suppression -----------------------------------

void verify_field_arenas_suppressed_when_empty() {
  docv1::Document document = base_document("fields");
  const std::string rendered = grparse::render_canonical_json(document);
  require_absent(rendered, "field_regions", "empty field_regions suppressed");
  require_absent(rendered, "field_items", "empty field_items suppressed");

  auto* region = document.add_field_regions();
  region->set_self_ref("#/field_regions/0");
  region->mutable_parent()->set_ref("#/body");
  region->set_label(docv1::DOC_ITEM_LABEL_FIELD_REGION);
  auto* item = document.add_field_items();
  item->set_self_ref("#/field_items/0");
  item->mutable_parent()->set_ref("#/field_regions/0");
  item->set_label(docv1::DOC_ITEM_LABEL_FIELD_ITEM);
  document.mutable_body()->add_children()->set_ref("#/field_regions/0");

  const std::string populated = grparse::render_canonical_json(document);
  require_contains(populated, "\"field_regions\": [", "populated arena dumps");
  require_contains(populated, "\"label\": \"field_region\"", "region label");
  require_contains(populated, "\"label\": \"field_item\"", "item label");
}

// -- pages ------------------------------------------------------------------

void verify_pages_dump_in_numeric_order() {
  docv1::Document document = base_document("pages");
  for (const int number : {3, 1, 10, 2}) {
    auto& page = (*document.mutable_pages())[number];
    page.set_page_no(number);
    page.mutable_size()->set_width(612);
    page.mutable_size()->set_height(792);
  }
  (*document.mutable_pages())[1].mutable_image()->set_mimetype("image/png");
  (*document.mutable_pages())[1].mutable_image()->set_dpi(144);
  (*document.mutable_pages())[1].mutable_image()->mutable_size()->set_width(1224);
  (*document.mutable_pages())[1].mutable_image()->mutable_size()->set_height(1584);
  (*document.mutable_pages())[1].mutable_image()->set_uri("data:image/png;base64,AA==");

  const std::string rendered = grparse::render_canonical_json(document);
  const std::size_t p1 = rendered.find("\"1\": {");
  const std::size_t p2 = rendered.find("\"2\": {");
  const std::size_t p3 = rendered.find("\"3\": {");
  const std::size_t p10 = rendered.find("\"10\": {");
  require(p1 != std::string::npos && p1 < p2 && p2 < p3 && p3 < p10,
          "pages keyed by decimal strings in numeric order");
  require_contains(rendered, "\"width\": 612.0", "page sizes keep repr floats");
  require_contains(rendered, "\"dpi\": 144", "page images dump");
}

// -- origin and raw label states --------------------------------------------

void verify_origin_and_raw_label_states() {
  docv1::Document document = base_document("origin");
  auto* origin = document.mutable_origin();
  origin->set_mimetype("application/pdf");
  origin->set_binary_hash(18446744073709551613ull);
  origin->set_filename("f.pdf");
  origin->set_uri("s3://bucket/key");

  auto* picture = document.add_pictures();
  picture->set_self_ref("#/pictures/0");
  picture->mutable_parent()->set_ref("#/body");
  // Tag 0 with a raw label: the strict class cannot carry the raw string,
  // so the class default applies.
  picture->set_label(docv1::DOC_ITEM_LABEL_UNSPECIFIED);
  picture->set_label_raw("hologram");
  document.mutable_body()->add_children()->set_ref("#/pictures/0");

  // Picture code meta: a raw-only language collapses to the catch-all, an
  // unrecognized tag with no raw omits the optional member entirely.
  auto* raw_only = document.add_pictures();
  raw_only->set_self_ref("#/pictures/1");
  raw_only->mutable_parent()->set_ref("#/body");
  raw_only->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  raw_only->mutable_meta()->mutable_code()->set_text("a");
  raw_only->mutable_meta()->mutable_code()->set_language_raw("Zig");
  document.mutable_body()->add_children()->set_ref("#/pictures/1");
  auto* unknown_tag = document.add_pictures();
  unknown_tag->set_self_ref("#/pictures/2");
  unknown_tag->mutable_parent()->set_ref("#/body");
  unknown_tag->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  unknown_tag->mutable_meta()->mutable_code()->set_text("b");
  unknown_tag->mutable_meta()->mutable_code()->set_language(
      static_cast<docv1::CodeLanguageLabel>(999));
  document.mutable_body()->add_children()->set_ref("#/pictures/2");

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"language\": \"unknown\"",
                   "raw-only code meta language collapses to the catch-all");
  require_contains(rendered, "\"text\": \"b\"\n        }",
                   "an unrecognized tag with no raw omits the language");
  require_contains(rendered, "\"binary_hash\": 18446744073709551613",
                   "binary hash keeps full unsigned range");
  require_contains(rendered, "\"uri\": \"s3://bucket/key\"",
                   "non-special schemes pass through");
  require_contains(rendered, "\"label\": \"picture\"",
                   "raw-only labels fall back to the class default");
  require_absent(rendered, "hologram", "raw label strings never leak");
}

// An ordered-list group relabels to a plain list group at load, exactly like
// the reference model, and its items stay put: no migration, no synthesized
// group, and the ordered label never reaches the canonical output.
void verify_ordered_list_groups_relabel_to_list() {
  docv1::Document document = base_document("ordered");
  auto* item_base = text_base(&document, docv1::BaseTextItem::kListItem,
                              docv1::DOC_ITEM_LABEL_LIST_ITEM, "one");
  const std::string item_ref = item_base->self_ref();
  auto* body_children = document.mutable_body()->mutable_children();
  body_children->RemoveLast();  // the helper linked the item under the body
  const std::string group_ref = "#/groups/" + std::to_string(document.groups_size());
  auto* group = document.add_groups();
  group->set_self_ref(group_ref);
  group->mutable_parent()->set_ref("#/body");
  group->set_content_layer(docv1::CONTENT_LAYER_BODY);
  group->set_name("group");
  group->set_label(docv1::GROUP_LABEL_ORDERED_LIST);
  group->add_children()->set_ref(item_ref);
  body_children->Add()->set_ref(group_ref);
  item_base->mutable_parent()->set_ref(group_ref);

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"label\": \"list\"", "the group relabels to list");
  require_absent(rendered, "ordered_list", "the ordered label never dumps");
  require_contains(rendered, "\"$ref\": \"#/texts/0\"", "the item keeps its home");
  require(rendered.find("\"#/groups/1\"") == std::string::npos,
          "no group is synthesized for an ordered-list member");
}

void verify_misplaced_list_items_migrate_into_a_group() {
  docv1::Document document = base_document("migrate");
  text_base(&document, docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT,
            "before");
  auto* first = text_base(&document, docv1::BaseTextItem::kListItem,
                          docv1::DOC_ITEM_LABEL_LIST_ITEM, "item one");
  auto* list = document.mutable_texts(1)->mutable_list_item();
  list->set_enumerated(true);
  list->set_marker("*");
  first->mutable_meta()->mutable_summary()->set_text("left behind");
  auto* prov = first->add_prov();
  prov->set_page_no(1);
  prov->mutable_bbox()->set_l(1);
  prov->mutable_bbox()->set_t(2);
  prov->mutable_bbox()->set_r(3);
  prov->mutable_bbox()->set_b(4);
  auto* second_prov = first->add_prov();
  second_prov->set_page_no(1);
  second_prov->mutable_bbox()->set_l(5);
  second_prov->mutable_bbox()->set_t(6);
  second_prov->mutable_bbox()->set_r(7);
  second_prov->mutable_bbox()->set_b(8);
  text_base(&document, docv1::BaseTextItem::kListItem,
            docv1::DOC_ITEM_LABEL_LIST_ITEM, "item two");
  text_base(&document, docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT,
            "after");

  const std::string rendered = grparse::render_canonical_json(document);
  // The synthesized group takes the run's place; the survivors renumber and
  // the migrated items re-append at the arena's end.
  require_contains(rendered,
                   "\"children\": [\n      {\n        \"$ref\": \"#/texts/0\"\n"
                   "      },\n      {\n        \"$ref\": \"#/groups/0\"\n      },\n"
                   "      {\n        \"$ref\": \"#/texts/1\"\n      }\n    ],",
                   "the group replaces the run in the body's children");
  require_contains(rendered, "\"label\": \"list\"", "the group is a list group");
  require_contains(rendered, "\"name\": \"group\"", "the group takes the default name");
  require_contains(rendered,
                   "\"children\": [\n        {\n          \"$ref\": \"#/texts/2\"\n"
                   "        },\n        {\n          \"$ref\": \"#/texts/3\"\n        }\n      ],",
                   "migrated items hang under the group");
  require_absent(rendered, "left behind", "migration drops item metadata");
  require_contains(rendered, "\"marker\": \"*\"", "markers carry over");
  const std::size_t first_prov = rendered.find("\"l\": 1.0");
  require(first_prov != std::string::npos, "the first provenance survives");
  require_absent(rendered, "\"l\": 5.0", "later provenances are dropped");
}

// A document that needs neither normalization takes the zero-copy path;
// its output must be byte-stable across renders and show no synthesized
// group and no altered coordinates.
void verify_clean_documents_render_unnormalized() {
  docv1::Document document = base_document("clean");
  auto& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(200);
  page.mutable_size()->set_height(200);
  auto* base = text_base(&document, docv1::BaseTextItem::kText,
                         docv1::DOC_ITEM_LABEL_TEXT, "in bounds");
  auto* prov = base->add_prov();
  prov->set_page_no(1);
  prov->mutable_bbox()->set_l(10);
  prov->mutable_bbox()->set_t(20);
  prov->mutable_bbox()->set_r(30);
  prov->mutable_bbox()->set_b(40);

  // A list item already parented under a list group must not migrate.
  auto* item_base = text_base(&document, docv1::BaseTextItem::kListItem,
                              docv1::DOC_ITEM_LABEL_LIST_ITEM, "grouped");
  const std::string item_ref = item_base->self_ref();
  auto* body_children = document.mutable_body()->mutable_children();
  body_children->RemoveLast();  // the helper linked the item under the body
  const std::string group_ref = "#/groups/" + std::to_string(document.groups_size());
  auto* group = document.add_groups();
  group->set_self_ref(group_ref);
  group->mutable_parent()->set_ref("#/body");
  group->set_content_layer(docv1::CONTENT_LAYER_BODY);
  group->set_name("list");
  group->set_label(docv1::GROUP_LABEL_LIST);
  group->add_children()->set_ref(item_ref);
  body_children->Add()->set_ref(group_ref);
  item_base->mutable_parent()->set_ref(group_ref);

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"l\": 10.0", "in-bounds coordinates pass through");
  require_contains(rendered, "\"name\": \"list\"", "the caller's group survives");
  require_absent(rendered, "\"name\": \"group\"",
                 "no group is synthesized for a well-homed list item");
  require(rendered == grparse::render_canonical_json(document),
          "repeated renders are byte-stable");
}

// The emitter never mutates its input, so many threads may render one
// shared document concurrently on both the zero-copy and the normalizing
// path; every thread must produce the reference bytes.
void verify_concurrent_renders_share_one_document() {
  docv1::Document clean = base_document("shared-clean");
  text_base(&clean, docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT,
            "alpha");
  docv1::Document migrating = base_document("shared-migrate");
  text_base(&migrating, docv1::BaseTextItem::kListItem,
            docv1::DOC_ITEM_LABEL_LIST_ITEM, "beta");

  for (const docv1::Document* document : {&clean, &migrating}) {
    const std::string reference = grparse::render_canonical_json(*document);
    std::vector<std::string> results(8);
    {
      std::vector<std::jthread> pool;
      for (auto& slot : results) {
        pool.emplace_back(
            [&slot, document] { slot = grparse::render_canonical_json(*document); });
      }
    }
    for (const auto& result : results) {
      require(result == reference, "concurrent renders agree with the reference");
    }
  }
}

}  // namespace canonical_json_test
