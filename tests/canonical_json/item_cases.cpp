// The items: text, tables, pictures, graphs and what they are attached to.

#include "cases.h"
#include "common.h"

#include <cstddef>
#include <string>

#include "grparse/document_render.h"
#include "support/check.h"

namespace canonical_json_test {

// -- text variants ----------------------------------------------------------

void verify_text_variants_flatten_with_subclass_members() {
  docv1::Document document = base_document("texts");
  text_base(&document, docv1::BaseTextItem::kTitle, docv1::DOC_ITEM_LABEL_TITLE,
            "Title");
  auto* header = text_base(&document, docv1::BaseTextItem::kSectionHeader,
                           docv1::DOC_ITEM_LABEL_SECTION_HEADER, "Header");
  document.mutable_texts(1)->mutable_section_header()->set_level(3);
  header->mutable_formatting()->set_bold(true);
  text_base(&document, docv1::BaseTextItem::kListItem,
            docv1::DOC_ITEM_LABEL_LIST_ITEM, "Item");
  auto* list = document.mutable_texts(2)->mutable_list_item();
  list->set_enumerated(true);
  list->set_marker("1.");
  text_base(&document, docv1::BaseTextItem::kFormula,
            docv1::DOC_ITEM_LABEL_FORMULA, "x^2");
  text_base(&document, docv1::BaseTextItem::kFieldHeading,
            docv1::DOC_ITEM_LABEL_FIELD_HEADING, "FH");
  text_base(&document, docv1::BaseTextItem::kFieldValue,
            docv1::DOC_ITEM_LABEL_FIELD_VALUE, "FV");
  document.mutable_texts(5)->mutable_field_value()->set_kind("fillable");
  auto* plain = text_base(&document, docv1::BaseTextItem::kText,
                          docv1::DOC_ITEM_LABEL_PARAGRAPH, "Para");
  plain->set_hyperlink("HTTP://Example.COM");

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"label\": \"title\"", "title arm label");
  require_contains(rendered, "\"label\": \"section_header\"", "header label");
  require_contains(rendered, "\"level\": 3", "explicit header level");
  require_contains(rendered,
                   "\"enumerated\": true,\n      \"marker\": \"1.\"",
                   "list item members in order");
  require_contains(rendered, "\"label\": \"formula\"", "formula label");
  require_contains(rendered, "\"label\": \"field_heading\"", "field heading label");
  require_contains(rendered, "\"level\": 1", "field heading default level");
  require_contains(rendered, "\"kind\": \"fillable\"", "field value kind");
  require_contains(rendered, "\"label\": \"paragraph\"", "generic text label");
  require_contains(rendered, "\"hyperlink\": \"http://example.com/\"",
                   "hyperlink normalizes scheme, host, and empty path");
  require_contains(
      rendered,
      "\"formatting\": {\n        \"bold\": true,\n        \"italic\": false,\n"
      "        \"underline\": false,\n        \"strikethrough\": false,\n"
      "        \"script\": \"baseline\"\n      }",
      "formatting dumps all five members");
}

void verify_generic_arm_dispatches_on_label() {
  docv1::Document document = base_document("dispatch");
  // A generic text arm whose label names a subclass reconstructs that
  // subclass with default subclass members.
  text_base(&document, docv1::BaseTextItem::kText,
            docv1::DOC_ITEM_LABEL_SECTION_HEADER, "H");
  text_base(&document, docv1::BaseTextItem::kText,
            docv1::DOC_ITEM_LABEL_LIST_ITEM, "L");
  auto* code = text_base(&document, docv1::BaseTextItem::kText,
                         docv1::DOC_ITEM_LABEL_CODE, "x = 1");
  code->mutable_meta()->mutable_summary()->set_text("code summary");
  text_base(&document, docv1::BaseTextItem::kText,
            docv1::DOC_ITEM_LABEL_UNSPECIFIED, "plain");

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"label\": \"section_header\"",
                   "label dispatch to section header");
  require_contains(rendered, "\"level\": 1", "dispatched header gets default level");
  require_contains(rendered,
                   "\"enumerated\": false,\n      \"marker\": \"-\"",
                   "dispatched list item gets default members");
  require_contains(rendered, "\"label\": \"code\"", "label dispatch to code");
  require_contains(rendered, "\"code_language\": \"unknown\"",
                   "dispatched code gets the default language");
  require_contains(rendered,
                   "\"captions\": [],\n      \"references\": [],\n"
                   "      \"footnotes\": [],\n      \"code_language\": \"unknown\"",
                   "dispatched code gains the floating members with defaults");
  require_contains(rendered, "\"summary\": {\n          \"text\": \"code summary\"",
                   "base meta carries over into the code shape");
  require_contains(rendered, "\"label\": \"text\"",
                   "unset label defaults to text");
}

void verify_code_item_inlined_base_flattens() {
  docv1::Document document = base_document("code");
  auto* item = document.add_texts();
  auto* code = item->mutable_code();
  code->set_self_ref("#/texts/0");
  code->mutable_parent()->set_ref("#/body");
  code->set_content_layer(docv1::CONTENT_LAYER_BODY);
  code->set_label(docv1::DOC_ITEM_LABEL_CODE);
  code->set_orig("print(1)");
  code->set_text("print(1)");
  code->set_code_language(docv1::CODE_LANGUAGE_LABEL_C_PLUS_PLUS);
  code->mutable_meta()->mutable_description()->set_text("a snippet");
  document.mutable_body()->add_children()->set_ref("#/texts/0");

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"code_language\": \"C++\"",
                   "recognized languages use the canonical spelling");
  require_contains(rendered, "\"description\": {\n          \"text\": \"a snippet\"",
                   "code meta is the floating shape");
  require_contains(rendered,
                   "\"captions\": [],\n      \"references\": [],\n"
                   "      \"footnotes\": [],\n      \"code_language\": \"C++\"",
                   "floating members precede the language");

  // Raw-only fallback: tag 0 with a raw string collapses to the catch-all.
  code->set_code_language(docv1::CODE_LANGUAGE_LABEL_UNSPECIFIED);
  code->set_code_language_raw("Zig");
  require_contains(grparse::render_canonical_json(document),
                   "\"code_language\": \"unknown\"",
                   "raw-only language falls back to unknown");
}

// -- provenance, charspans, coordinate origins ------------------------------

void verify_prov_charspan_and_coord_origins() {
  docv1::Document document = base_document("prov");
  auto* base = text_base(&document, docv1::BaseTextItem::kText,
                         docv1::DOC_ITEM_LABEL_TEXT, "T");
  auto* prov = base->add_prov();
  prov->set_page_no(2);
  prov->mutable_bbox()->set_l(1.5);
  prov->mutable_bbox()->set_t(2);
  prov->mutable_bbox()->set_r(3);
  prov->mutable_bbox()->set_b(4);
  prov->mutable_bbox()->set_coord_origin(docv1::COORD_ORIGIN_BOTTOMLEFT);
  prov->mutable_charspan()->set_start(5);
  prov->mutable_charspan()->set_end(9);
  auto* second = base->add_prov();
  second->set_page_no(3);
  second->mutable_bbox()->set_l(0);
  second->mutable_bbox()->set_t(0);
  second->mutable_bbox()->set_r(1);
  second->mutable_bbox()->set_b(1);

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered,
                   "\"charspan\": [\n            5,\n            9\n          ]",
                   "charspans dump as two-element arrays");
  require_contains(rendered, "\"coord_origin\": \"BOTTOMLEFT\"",
                   "explicit origin maps");
  require_absent(rendered, "\"coord_origin\": \"TOPLEFT\"",
                 "an unset origin writes no member: the exporter must not "
                 "re-assert TOPLEFT over a box whose producer claimed no "
                 "origin (docling's loader defaults it back on read)");
  require_contains(rendered, "\"l\": 1.5", "coordinates keep repr formatting");
  require_contains(rendered, "\"t\": 2.0", "integral coordinates keep .0");
}

// -- tables -----------------------------------------------------------------

void verify_table_grid_spans_headers_and_rich_cells() {
  docv1::Document document = base_document("table");
  auto* table = document.add_tables();
  table->set_self_ref("#/tables/0");
  table->mutable_parent()->set_ref("#/body");
  table->set_content_layer(docv1::CONTENT_LAYER_BODY);
  table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
  document.mutable_body()->add_children()->set_ref("#/tables/0");
  auto* data = table->mutable_data();
  data->set_num_rows(2);
  data->set_num_cols(2);
  data->set_orientation(docv1::ORIENTATION_ROT_90);
  auto* span = data->add_table_cells();
  span->set_text("span");
  span->set_row_span(2);
  span->set_col_span(1);
  span->set_start_row_offset_idx(0);
  span->set_end_row_offset_idx(2);
  span->set_start_col_offset_idx(0);
  span->set_end_col_offset_idx(1);
  span->set_column_header(true);
  auto* rich = data->add_table_cells();
  rich->set_text("rich");
  rich->set_row_span(1);
  rich->set_col_span(1);
  rich->set_start_row_offset_idx(0);
  rich->set_end_row_offset_idx(1);
  rich->set_start_col_offset_idx(1);
  rich->set_end_col_offset_idx(2);
  rich->set_row_header(true);
  rich->mutable_ref()->set_ref("#/texts/0");
  text_base(&document, docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT,
            "cell body");

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"orientation\": \"rot_90\"", "orientation maps");
  require_contains(rendered, "\"column_header\": true", "headers survive");
  require_contains(rendered, "\"row_header\": true", "row headers survive");
  require_contains(rendered,
                   "\"ref\": {\n              \"$ref\": \"#/texts/0\"\n            }",
                   "rich cells keep their ref in table_cells");
  // The spanned cell repeats at both covered grid rows; the uncovered
  // bottom-right position is a default filler cell; grid entries carry no
  // ref (the computed grid narrows rich cells to plain ones).
  const std::size_t spans = [&rendered] {
    std::size_t count = 0;
    for (std::size_t at = rendered.find("\"text\": \"span\"");
         at != std::string::npos; at = rendered.find("\"text\": \"span\"", at + 1)) {
      ++count;
    }
    return count;
  }();
  require(spans == 3, "spanned cell appears once flat and twice in the grid");
  require_contains(rendered, "\"start_row_offset_idx\": 1", "filler cell offsets");
  const std::size_t ref_count = [&rendered] {
    std::size_t count = 0;
    for (std::size_t at = rendered.find("\"ref\": {");
         at != std::string::npos; at = rendered.find("\"ref\": {", at + 1)) {
      ++count;
    }
    return count;
  }();
  require(ref_count == 1, "the grid copy of a rich cell drops the ref");
  require_contains(rendered, "\"annotations\": []",
                   "tables always dump the empty annotation list");
}

// -- pictures ---------------------------------------------------------------

void verify_picture_meta_and_annotations() {
  docv1::Document document = base_document("pics");
  auto* picture = document.add_pictures();
  picture->set_self_ref("#/pictures/0");
  picture->mutable_parent()->set_ref("#/body");
  picture->set_content_layer(docv1::CONTENT_LAYER_BODY);
  picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  document.mutable_body()->add_children()->set_ref("#/pictures/0");
  auto* meta = picture->mutable_meta();
  meta->mutable_description()->set_text("a chart");
  meta->mutable_description()->set_created_by("m");
  auto* prediction = meta->mutable_classification()->add_predictions();
  prediction->set_class_name("bar_chart");
  prediction->set_confidence(0.75);
  meta->mutable_molecule()->set_smi("C1=CC=CC=C1");
  meta->mutable_tabular_chart()->set_title("T");
  meta->mutable_tabular_chart()->mutable_chart_data()->set_num_rows(0);
  meta->mutable_code()->set_text("x");
  meta->mutable_code()->set_language(docv1::CODE_LANGUAGE_LABEL_PYTHON);
  auto* image = picture->mutable_image();
  image->set_mimetype("image/png");
  image->set_dpi(72);
  image->mutable_size()->set_width(10);
  image->mutable_size()->set_height(20);
  image->set_uri("data:image/png;base64,iVBORw0KGgo=");
  // A wire annotation is a projection of meta; the canonical dump never
  // echoes it.
  picture->add_annotations()->mutable_description()->set_text("legacy");

  // A second picture with no meta at all.
  auto* bare = document.add_pictures();
  bare->set_self_ref("#/pictures/1");
  bare->mutable_parent()->set_ref("#/body");
  bare->set_label(docv1::DOC_ITEM_LABEL_CHART);
  document.mutable_body()->add_children()->set_ref("#/pictures/1");

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"created_by\": \"m\",\n          \"text\": \"a chart\"",
                   "description members keep prediction order");
  require_contains(rendered,
                   "\"confidence\": 0.75,\n              \"class_name\": \"bar_chart\"",
                   "classification predictions keep prediction order");
  require_contains(rendered, "\"smi\": \"C1=CC=CC=C1\"", "molecule meta");
  require_contains(rendered, "\"title\": \"T\"", "tabular chart title");
  require_contains(rendered, "\"language\": \"Python\"", "code meta language");
  require_contains(rendered, "\"uri\": \"data:image/png;base64,iVBORw0KGgo=\"",
                   "data URIs pass through unchanged");
  require_absent(rendered, "legacy", "wire annotations are never echoed");

  // The dialect has only `uri` to hold an image, so bytes kept in
  // ImageRef.data are spelled as a data: URI there.
  image->clear_uri();
  image->set_data(std::string("\x89PNG\r\n\x1a\n", 8));
  require_contains(grparse::render_canonical_json(document),
                   "\"uri\": \"data:image/png;base64,iVBORw0KGgo=\"",
                   "bytes in the data field render as the data URI they are");
  require_contains(rendered, "\"label\": \"chart\"", "chart labels are accepted");
  const std::size_t annotation_lists = [&rendered] {
    std::size_t count = 0;
    for (std::size_t at = rendered.find("\"annotations\": []");
         at != std::string::npos;
         at = rendered.find("\"annotations\": []", at + 1)) {
      ++count;
    }
    return count;
  }();
  require(annotation_lists == 2,
          "every picture dumps the empty annotation list");
}

// -- key-value graphs -------------------------------------------------------

void verify_key_value_graphs() {
  docv1::Document document = base_document("kv");
  auto* item = document.add_key_value_items();
  item->set_self_ref("#/key_value_items/0");
  item->mutable_parent()->set_ref("#/body");
  item->set_label(docv1::DOC_ITEM_LABEL_KEY_VALUE_REGION);
  document.mutable_body()->add_children()->set_ref("#/key_value_items/0");
  auto* key_cell = item->mutable_graph()->add_cells();
  key_cell->set_label(docv1::GRAPH_CELL_LABEL_KEY);
  key_cell->set_cell_id(0);
  key_cell->set_text("k");
  key_cell->set_orig("k");
  auto* value_cell = item->mutable_graph()->add_cells();
  value_cell->set_label(docv1::GRAPH_CELL_LABEL_VALUE);
  value_cell->set_cell_id(1);
  value_cell->set_text("v");
  value_cell->set_orig("v");
  value_cell->mutable_item_ref()->set_ref("#/texts/0");
  auto* link = item->mutable_graph()->add_links();
  link->set_label(docv1::GRAPH_LINK_LABEL_TO_VALUE);
  link->set_source_cell_id(0);
  link->set_target_cell_id(1);
  text_base(&document, docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TEXT, "v");

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"label\": \"key\"", "graph cell labels map");
  require_contains(rendered, "\"label\": \"to_value\"", "graph link labels map");
  require_contains(rendered,
                   "\"item_ref\": {\n              \"$ref\": \"#/texts/0\"\n            }",
                   "cell item refs dump as references");
  require_contains(rendered,
                   "\"source_cell_id\": 0,\n            \"target_cell_id\": 1",
                   "link endpoints in declaration order");
}

// -- sources ----------------------------------------------------------------

void verify_track_sources_and_collector_dropping() {
  docv1::Document document = base_document("sources");
  auto* timed = text_base(&document, docv1::BaseTextItem::kText,
                          docv1::DOC_ITEM_LABEL_TEXT, "cue");
  auto* track = timed->add_source()->mutable_track();
  track->set_start_time(1.0);
  track->set_end_time(2.5);
  track->set_voice("Speaker 1");
  auto* collector = timed->add_source()->mutable_collector();
  collector->set_collector("grparse");
  collector->set_model("rapidocr");

  auto* attributed = text_base(&document, docv1::BaseTextItem::kText,
                               docv1::DOC_ITEM_LABEL_TEXT, "ocr line");
  attributed->add_source()->mutable_collector()->set_collector("grparse");

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(
      rendered,
      "\"source\": [\n        {\n          \"kind\": \"track\",\n"
      "          \"start_time\": 1.0,\n          \"end_time\": 2.5,\n"
      "          \"voice\": \"Speaker 1\"\n        }\n      ],",
      "track sources gain the kind discriminator; collector entries drop");
  // The second item's list held only collector entries; the emptied list is
  // suppressed. `source` precedes `orig`/`text` in the layout, so nothing
  // after the second item's text may mention it.
  const std::size_t second_item = rendered.find("ocr line");
  require(second_item != std::string::npos &&
              rendered.find("\"source\"", second_item) == std::string::npos,
          "a source list left empty after dropping is suppressed");
  require_absent(rendered, "grparse", "collector attribution never leaks");
}

// -- meta suppression and custom fields -------------------------------------

void verify_meta_suppression_and_defaults() {
  docv1::Document document = base_document("meta");
  auto* base = text_base(&document, docv1::BaseTextItem::kText,
                         docv1::DOC_ITEM_LABEL_TEXT, "T");
  auto* meta = base->mutable_meta();
  // language with an unrepresentable code drops entirely; entities with no
  // mentions drop entirely; keywords/topics with no values drop entirely.
  meta->mutable_language()->set_code(docv1::HUMAN_LANGUAGE_LABEL_UNSPECIFIED);
  meta->mutable_language()->set_code_raw("xx");
  meta->mutable_entities();
  meta->mutable_keywords();
  meta->mutable_topics();

  auto* with_language = text_base(&document, docv1::BaseTextItem::kText,
                                  docv1::DOC_ITEM_LABEL_TEXT, "U");
  with_language->mutable_meta()->mutable_language()->set_code(
      docv1::HUMAN_LANGUAGE_LABEL_EN);
  with_language->mutable_meta()->mutable_keywords()->add_values("kw");

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"meta\": {},", "emptied meta dumps as {}");
  require_absent(rendered, "\"entities\"", "empty entities suppressed");
  require_contains(rendered, "\"code\": \"en\"", "language codes map");
  require_contains(rendered,
                   "\"keywords\": {\n          \"values\": [\n            \"kw\"",
                   "keyword values dump");
  require_absent(rendered, "\"topics\"", "empty topics suppressed");
}

void verify_custom_field_rekeying_and_values() {
  docv1::Document document = base_document("custom");
  auto* base = text_base(&document, docv1::BaseTextItem::kText,
                         docv1::DOC_ITEM_LABEL_TEXT, "T");
  auto& fields = *base->mutable_meta()->mutable_custom_fields();
  fields["collector_warnings:pdf"].mutable_list_value()->add_values()->set_string_value(
      "w1");
  fields["epub.version"].set_string_value("3.0");
  // Two keys that sanitize to the same name: the collision gets a suffix.
  fields["a.b"].set_number_value(1.0);
  fields["a:b"].set_number_value(2.5);
  // Already conforming keys stay; null payloads drop; integral numbers
  // narrow to integers.
  fields["acme__kept"].set_number_value(3.0);
  fields["acme__gone"].set_null_value(google::protobuf::NULL_VALUE);
  auto* nested =
      fields["acme__nested"].mutable_struct_value();
  (*nested->mutable_fields())["inner"].set_null_value(google::protobuf::NULL_VALUE);

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"pipestream__collector_warnings_pdf\": [",
                   "non-conforming names move under the pipestream namespace");
  require_contains(rendered, "\"pipestream__epub_version\": \"3.0\"",
                   "dots fold to underscores");
  require_contains(rendered, "\"pipestream__a_b\": 1,",
                   "first collision keeps the base name and narrows to int");
  require_contains(rendered, "\"pipestream__a_b_2\": 2.5",
                   "second collision takes the _2 suffix");
  require_contains(rendered, "\"acme__kept\": 3", "conforming keys stay");
  require_absent(rendered, "acme__gone", "null custom fields drop");
  require_contains(rendered,
                   "\"acme__nested\": {\n          \"inner\": null\n        }",
                   "nested nulls survive");
}

// -- honest absence: raw labels, geometry-less and origin-less provenance ---

// A text item carrying label_raw exports the raw spelling as its label:
// docling writes labels as strings, so parity keeps the word a newer
// vocabulary coined instead of collapsing it to the "text" catch-all.
void verify_text_label_raw_exports_verbatim() {
  docv1::Document document = base_document("raw-label");
  auto* base = text_base(&document, docv1::BaseTextItem::kText,
                         docv1::DOC_ITEM_LABEL_TEXT, "aside body");
  base->set_label_raw("aside");
  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"label\": \"aside\"",
                   "the raw label rides the export verbatim");
  require_absent(rendered, "\"label\": \"text\"\n",
                 "the catch-all no longer hides the raw label");
}

void verify_bboxes_clamp_to_their_page() {
  docv1::Document document = base_document("clamp");
  auto& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_size()->set_width(100);
  page.mutable_size()->set_height(100);
  auto* base = text_base(&document, docv1::BaseTextItem::kText,
                         docv1::DOC_ITEM_LABEL_TEXT, "T");
  auto* prov = base->add_prov();
  prov->set_page_no(1);
  prov->mutable_bbox()->set_l(-5);
  prov->mutable_bbox()->set_t(-1);
  prov->mutable_bbox()->set_r(105.5);
  prov->mutable_bbox()->set_b(99);
  // A provenance on an unknown page stays untouched.
  auto* off_page = base->add_prov();
  off_page->set_page_no(9);
  off_page->mutable_bbox()->set_l(-7);
  off_page->mutable_bbox()->set_t(0);
  off_page->mutable_bbox()->set_r(1);
  off_page->mutable_bbox()->set_b(1);

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"l\": 0.0,\n            \"t\": 0.0,\n"
                             "            \"r\": 100.0,\n            \"b\": 99.0",
                   "out-of-page coordinates clamp to the page box");
  require_contains(rendered, "\"l\": -7.0", "unknown pages never clamp");
}

// Typed barcode annotations never echo as annotations, but they project
// into the dialect as one namespaced meta custom field, derived at export
// so the wire itself stays typed.
void verify_typed_barcodes_project_into_meta() {
  docv1::Document document = base_document("codes");
  auto* picture = document.add_pictures();
  picture->set_self_ref("#/pictures/0");
  picture->mutable_parent()->set_ref("#/body");
  picture->set_content_layer(docv1::CONTENT_LAYER_BODY);
  picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  document.mutable_body()->add_children()->set_ref("#/pictures/0");
  auto* barcode = picture->add_annotations()->mutable_barcode();
  barcode->set_format("QRCode");
  barcode->set_value("https://example.com");
  barcode->set_provenance("zxing-cpp");

  const std::string rendered = grparse::render_canonical_json(document);
  require_contains(rendered, "\"pipestream__barcodes\"",
                   "the projection lands as the namespaced custom field");
  require_contains(rendered,
                   "\"format\": \"QRCode\"",
                   "the payload's fields survive the projection");
  require_contains(rendered, "\"annotations\": []",
                   "the typed arm never echoes on the annotation surface");
}

}  // namespace canonical_json_test
