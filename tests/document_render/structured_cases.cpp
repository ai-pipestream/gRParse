// The page split, and the JSON and YAML exports.

#include "cases.h"
#include "common.h"

#include <cstddef>
#include <string>
#include <vector>

#include <google/protobuf/util/json_util.h>
#include <grpcpp/grpcpp.h>
#include <yaml-cpp/yaml.h>

#include "org/apache/opennlp/grpc/v1/opennlp_annotations.pb.h"
#include "org/apache/opennlp/grpc/v1/opennlp_document.pb.h"
#include "grparse/document_render.h"
#include "support/check.h"

namespace document_render_test {

void verify_split_page_assigns_by_provenance() {
  docv1::Document document = base_document("split.pdf");
  auto& first_page = (*document.mutable_pages())[1];
  first_page.set_page_no(1);
  first_page.mutable_size()->set_width(100.0);
  first_page.mutable_size()->set_height(100.0);
  first_page.mutable_image()->set_uri("page1.png");
  auto& second_page = (*document.mutable_pages())[2];
  second_page.set_page_no(2);
  second_page.mutable_size()->set_width(100.0);
  second_page.mutable_size()->set_height(100.0);

  // A leading un-provenanced item joins the first provenanced page; a
  // trailing one stays with the page in effect.
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "T0");
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "A");
  add_prov_to_last_text(&document, 1, 0, 0, 10, 10);
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "B");
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "C");
  add_prov_to_last_text(&document, 2, 0, 0, 10, 10);

  const std::string html = grparse::render_html_split_page(document);
  const std::string expected =
      "<!DOCTYPE html>\n<html>\n<head><meta charset=\"UTF-8\"/>"
      "<title>split.pdf</title></head>\n<body>\n"
      "<table>\n<tbody>\n"
      "<tr>\n<td>\n"
      "<figure><img src=\"page1.png\"></figure>\n"
      "</td>\n<td>\n<div class='page'>\n"
      "<p>T0</p>\n<p>A</p>\n<p>B</p>\n"
      "</div>\n</td>\n</tr>\n"
      "<tr>\n<td>\n"
      "<figure>no page-image found</figure>\n"
      "</td>\n<td>\n<div class='page'>\n"
      "<p>C</p>\n"
      "</div>\n</td>\n</tr>\n"
      "</tbody>\n</table>\n</body>\n</html>";
  require(html == expected, "split-page assignment differs:\n" + html);
}

void verify_split_page_without_provenance_is_one_page() {
  docv1::Document document = base_document("flat.pdf");
  add_text(&document, "#/body", docv1::BaseTextItem::kTitle,
           docv1::DOC_ITEM_LABEL_TITLE, "Only");
  add_text(&document, "#/body", docv1::BaseTextItem::kText,
           docv1::DOC_ITEM_LABEL_TEXT, "content");
  const std::string html = grparse::render_html_split_page(document);
  require(html.contains("<div class='page'>") &&
              html.find("<div class='page'>") == html.rfind("<div class='page'>"),
          "a document with no provenance renders exactly one page:\n" + html);
  require(html.contains("<figure>no page-image found</figure>"),
          "a page without an image renders docling's placeholder");
  require(html.contains("<h1>Only</h1>") &&
              html.contains("<p>content</p>"),
          "the lone page holds the whole body");
}

void verify_yaml_matches_json_structure() {
  const std::string yaml = grparse::render_yaml(rich_document());
  require_contains(yaml, "name: \"report.pdf\"", "yaml keeps the document name");
  require_contains(yaml, "texts:", "yaml keeps the text arena");
  require_contains(yaml, "#/body", "yaml keeps reference strings");
  require_contains(yaml, "self_ref:", "yaml preserves proto field names");
  require(!yaml.contains("selfRef"),
          "yaml must not use camelCase field names");
  require(!yaml.starts_with('{'), "yaml renders block style, not flow JSON");
}

// Strings a YAML 1.1 loader would otherwise resolve to an int, a bool, a
// float, a timestamp or null must come out quoted, so the export keeps the
// JSON's string type (a pydantic str field rejects the typed scalar).
void verify_yaml_keeps_string_scalars() {
  docv1::Document document = base_document("types.pdf");
  const std::vector<std::string> texts = {"true", "0123", "null", "2024", "1.5",
                                          "Yes", "off", "~", "2024-01-02", "0x1F"};
  for (const auto& text : texts) {
    add_text(&document, "#/body", docv1::BaseTextItem::kText,
             docv1::DOC_ITEM_LABEL_TEXT, text);
  }
  const std::string yaml = grparse::render_yaml(document);
  for (const auto& text : texts) {
    require_contains(yaml, "text: \"" + text + "\"",
                     "yaml quotes the string scalar " + text);
  }
  const YAML::Node parsed = YAML::Load(yaml);
  require(parsed["texts"].IsSequence() && parsed["texts"].size() == texts.size(),
          "yaml round-trips the text arena:\n" + yaml);
  std::size_t index = 0;
  for (const auto& item : parsed["texts"]) {
    const YAML::Node text = item["text"]["base"]["text"];
    require(text.IsScalar() && text.Tag() == "!" && text.Scalar() == texts[index],
            "yaml round-trips " + texts[index] + " as a quoted string");
    ++index;
  }
}

void verify_empty_document_renders() {
  const docv1::Document document = base_document("empty.pdf");
  require(grparse::render_markdown(document).empty(),
          "an empty body renders empty markdown");
  require(grparse::render_html(document) ==
              "<!DOCTYPE html>\n<html>\n<head><meta charset=\"UTF-8\"/>"
              "<title>empty.pdf</title></head>\n<body>\n</body>\n</html>",
          "an empty body renders the bare html skeleton");
  const std::string json = grparse::render_json(document);
  docv1::Document parsed;
  require(google::protobuf::util::JsonStringToMessage(json, &parsed).ok(),
          "empty-document json parses back");
  require(parsed.name() == "empty.pdf", "empty-document json keeps the name");
  require(grparse::render_doctags(document) == "<doctag>\n</doctag>",
          "an empty body renders the bare doctag wrapper");
  require(grparse::render_doclang(document) ==
              "<doclang xmlns=\"http://docling-project.org/ns/doclang/v1\">\n</doclang>",
          "an empty body renders the bare doclang root");
  require(grparse::render_vtt(document) == "WEBVTT",
          "an empty body renders the bare WEBVTT header");
  require(grparse::render_latex(document) ==
              "\\documentclass[11pt,a4paper]{article}\n"
              "\n"
              "\\usepackage[utf8]{inputenc} % allow utf-8 input\n"
              "\\usepackage[T1]{fontenc}    % use 8-bit T1 fonts\n"
              "\\usepackage{hyperref}       % hyperlinks\n"
              "\\usepackage{url}            % simple URL typesetting\n"
              "\\usepackage{booktabs}       % professional-quality tables\n"
              "\\usepackage{amsfonts}       % blackboard math symbols\n"
              "\\usepackage{nicefrac}       % compact symbols for 1/2, etc.\n"
              "\\usepackage{microtype}      % microtypography\n"
              "\\usepackage{xcolor}         % colors\n"
              "\\usepackage{graphicx}       % graphics\n"
              "\\usepackage[normalem]{ulem} % strikethrough\n"
              "\n\\begin{document}\n"
              "\n\\end{document}",
          "an empty body renders the LaTeX preamble around an empty document environment");
  require(!grparse::render_yaml(document).empty(), "an empty body still renders yaml");
}

void verify_json_preserves_field_names_and_round_trips() {
  const docv1::Document document = rich_document();
  const std::string json = grparse::render_json(document);
  require_contains(json, "\"self_ref\"", "json keeps proto field names");
  require(!json.contains("\"selfRef\""),
          "json must not use camelCase field names:\n" + json.substr(0, 200));
  docv1::Document parsed;
  require(google::protobuf::util::JsonStringToMessage(json, &parsed).ok(),
          "document json parses back into the proto");
  require(parsed.texts_size() == document.texts_size() &&
              parsed.tables_size() == document.tables_size() &&
              parsed.pictures_size() == document.pictures_size() &&
              parsed.groups_size() == document.groups_size(),
          "round-tripped json keeps every arena");
  require(parsed.SerializeAsString() == document.SerializeAsString(),
          "round-tripped json is lossless");
}

// Document.analyses keeps the OpenNLP answer as its own typed message, so the
// JSON export names its fields and reads back without loss, and the upstream
// dialect leaves it out.
void verify_json_round_trips_opennlp_analysis() {
  namespace nlp = org::apache::opennlp::grpc::v1;
  docv1::Document document = rich_document();
  auto* analysis = document.add_analyses();
  analysis->mutable_source()->set_collector("opennlp");
  analysis->mutable_source()->set_version("3.0.0");
  analysis->mutable_over()->set_producer("grparse-test");
  analysis->mutable_over()->set_options_digest("0123456789abcdef");
  analysis->set_stream_start(4);
  analysis->set_stream_end(15);
  (*analysis->mutable_layer_sources())["opennlp:entities"].set_model("en-ner-person");
  nlp::OpenNlpDocument* result = analysis->mutable_opennlp();
  result->set_raw_text("Ada Lovelace");
  result->set_offset_encoding(nlp::OFFSET_ENCODING_UNICODE_CODE_POINT);
  nlp::AnnotationLayer* layer = result->mutable_layers()->add_layers();
  layer->set_id("opennlp:entities");
  layer->set_scope(nlp::LAYER_SCOPE_POSITIONAL);
  nlp::StringAnnotation* entity = layer->mutable_string_values()->add_annotations();
  entity->mutable_span()->set_start(0);
  entity->mutable_span()->set_end(12);
  entity->mutable_span()->set_space(nlp::COORDINATE_SPACE_CHAR_DOCUMENT);
  entity->set_value("person");
  entity->set_probability(0.93);

  const std::string json = grparse::render_json(document);
  require_contains(json, "\"analyses\"", "json names the analyses field");
  require_contains(json, "\"raw_text\"", "json keeps the OpenNLP field names");
  require_contains(json, "\"OFFSET_ENCODING_UNICODE_CODE_POINT\"",
                   "json spells the offset unit by name");
  docv1::Document parsed;
  require(google::protobuf::util::JsonStringToMessage(json, &parsed).ok(),
          "json with an analysis parses back into the proto");
  require(parsed.SerializeAsString() == document.SerializeAsString(),
          "round-tripped analysis is lossless");
  require(!grparse::render_canonical_json(document).contains("opennlp"),
          "the upstream dialect leaves the analysis out");
}

// The typed arm keeps each annotation kind as its own message, so a place's
// coordinates and an entity's votes come back from JSON exactly.
void verify_json_round_trips_typed_opennlp_annotations() {
  namespace nlp = org::apache::opennlp::grpc::v1;
  docv1::Document document = rich_document();
  auto* analysis = document.add_analyses();
  analysis->mutable_source()->set_collector("opennlp");
  analysis->set_stream_start(0);
  analysis->set_stream_end(12);
  nlp::OpenNlpAnnotations* typed = analysis->mutable_opennlp_annotations();
  typed->set_raw_text("Paris, Texas");
  typed->set_offset_encoding(nlp::OFFSET_ENCODING_UNICODE_CODE_POINT);
  auto* model = typed->add_models();
  model->set_model_ref("ner-1");
  model->set_component("TokenNameFinder");
  nlp::TypedLayer* entities = typed->add_layers();
  entities->set_id("opennlp:entities");
  entities->set_scope(nlp::LAYER_SCOPE_POSITIONAL);
  entities->add_model_refs("ner-1");
  nlp::Annotation* entity = entities->add_annotations();
  entity->mutable_span()->set_start(0);
  entity->mutable_span()->set_end(12);
  entity->set_probability(0.91);
  entity->mutable_entity()->set_type("location");
  entity->mutable_entity()->set_text("Paris, Texas");
  entity->mutable_entity()->add_votes()->set_recognizer_id("location");
  nlp::TypedLayer* places = typed->add_layers();
  places->set_id("opennlp:locations");
  nlp::Annotation* place = places->add_annotations();
  place->mutable_span()->set_start(0);
  place->mutable_span()->set_end(12);
  auto* resolved = place->mutable_place();
  resolved->set_confidence(0.8);
  resolved->mutable_place()->set_name("Paris");
  resolved->mutable_place()->mutable_location()->set_latitude(33.6609);
  resolved->mutable_place()->mutable_location()->set_longitude(-95.5555);
  resolved->mutable_place()->set_feature_class(nlp::PLACE_FEATURE_CLASS_CITY);

  const std::string json = grparse::render_json(document);
  require_contains(json, "\"opennlp_annotations\"", "json names the typed arm");
  require_contains(json, "\"PLACE_FEATURE_CLASS_CITY\"", "json spells typed enums by name");
  docv1::Document parsed;
  require(google::protobuf::util::JsonStringToMessage(json, &parsed).ok(),
          "json with typed annotations parses back into the proto");
  require(parsed.SerializeAsString() == document.SerializeAsString(),
          "round-tripped typed annotations are lossless");
}

}  // namespace document_render_test

