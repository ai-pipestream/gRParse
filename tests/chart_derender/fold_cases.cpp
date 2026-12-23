// What the answers fold into, once and attributed.

#include "cases.h"
#include "common.h"

#include <cstdint>
#include <string>
#include <vector>

#include "grparse/chart_derender.h"
#include "grparse/data_totals.h"
#include "support/check.h"

namespace chart_derender_test {

void verify_fold_attributes_the_table_to_the_model() {
  docv1::Document document = sample_document();
  enrichv1::ItemAnnotation annotation;
  annotation.set_self_ref("#/pictures/0");
  annotation.set_model("granite-vision");
  *annotation.mutable_chart_table() = canned_table("Revenue by region");
  annotation.mutable_chart_table()->mutable_table()->set_num_rows(0);
  require(grparse::fold_chart_table(annotation, "http://vlm.test:8085", &document),
          "a table for a known picture folds");
  const docv1::PictureItem& picture = document.pictures(0);
  const docv1::PictureTabularChartData* tabular = nullptr;
  for (const docv1::PictureAnnotation& one : picture.annotations()) {
    if (one.has_tabular_chart()) tabular = &one.tabular_chart();
  }
  require(tabular != nullptr && tabular->kind().empty() &&
              tabular->title() == "Revenue by region" && tabular->chart_data().num_rows() == 3 &&
              tabular->chart_data().num_cols() == 2 && tabular->chart_data().table_cells_size() == 6,
          "the typed annotation carries the title and the cells with the extent stated");
  require(tabular->chart_data().table_cells(3).value().number() == 120,
          "numeric cells keep their typed value");
  require(picture.meta().tabular_chart().created_by() == "granite-vision" &&
              picture.meta().tabular_chart().title() == "Revenue by region" &&
              picture.meta().tabular_chart().chart_data().table_cells_size() == 6,
          "meta names the model that produced the table");
  require(picture.source_size() == 1 && picture.source(0).has_generation() &&
              picture.source(0).generation().model() == "granite-vision" &&
              picture.source(0).generation().endpoint() == "http://vlm.test:8085",
          "provenance is a typed GenerationSource, not a keyed string");
  require(picture.meta().custom_fields().empty(), "no custom_fields keys");
  require(grparse::chart_derender_candidates(document).empty(),
          "a folded picture is no longer a candidate");

  enrichv1::ItemAnnotation stranger = annotation;
  stranger.set_self_ref("#/pictures/9");
  require(!grparse::fold_chart_table(stranger, "", &document), "an unknown self_ref folds nothing");
  enrichv1::ItemAnnotation empty = annotation;
  empty.set_self_ref("#/pictures/1");
  empty.mutable_chart_table()->clear_table();
  require(!grparse::fold_chart_table(empty, "", &document) &&
              document.pictures(1).annotations_size() == 1,
          "an empty table folds nothing and leaves the picture untouched");
}

void verify_fold_picture_description_and_code() {
  docv1::Document document = sample_document();
  enrichv1::ItemAnnotation description;
  description.set_self_ref("#/pictures/1");
  description.set_model("granite-vision");
  description.mutable_description()->set_text("A photo of a circuit board");
  require(grparse::fold_picture_description(description, "http://vlm.test:8085", &document),
          "a description for a known picture folds");
  require(document.pictures(1).meta().description().text() == "A photo of a circuit board" &&
              document.pictures(1).meta().description().created_by() == "granite-vision",
          "meta description names the model");
  require(!grparse::fold_picture_description(description, "", &document),
          "a second description does not overwrite");

  auto* code = document.add_texts()->mutable_code();
  code->set_self_ref("#/texts/0");
  code->set_text("print(1)");
  enrichv1::ItemAnnotation code_ann;
  code_ann.set_self_ref("#/texts/0");
  code_ann.mutable_code()->set_text("print(42)");
  code_ann.mutable_code()->set_language(docv1::CODE_LANGUAGE_LABEL_PYTHON);
  require(grparse::fold_code_annotation(code_ann, &document), "code enrichment folds");
  require(document.texts(0).code().text() == "print(42)" &&
              document.texts(0).code().code_language() == docv1::CODE_LANGUAGE_LABEL_PYTHON,
          "code text and language update");

  auto* formula = document.add_texts()->mutable_formula();
  formula->mutable_base()->set_self_ref("#/texts/1");
  formula->mutable_base()->set_text("x");
  enrichv1::ItemAnnotation formula_ann;
  formula_ann.set_self_ref("#/texts/1");
  formula_ann.mutable_formula()->set_text("x^2");
  require(grparse::fold_formula_annotation(formula_ann, &document), "formula enrichment folds");
  require(document.texts(1).formula().base().text() == "x^2", "formula text updates");
}

void verify_leg_dials_folds_and_counts() {
  FakeEnrichService fake(FakeMode::kAnswer);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  const uint64_t before = grparse::data_totals().charts_derendered;
  const uint64_t skipped_before = grparse::data_totals().chart_derender_skipped;
  const grparse::ChartDerenderReport report =
      grparse::derender_charts(server.channel(), options_for(server.target()), &document);
  require(report.candidates == 1 && report.derendered == 1 && report.skipped == 0,
          "one candidate, one table, nothing skipped: " + std::to_string(report.warnings.size()));
  require(report.warnings.empty(), "a clean leg has no warnings");
  require(grparse::data_totals().charts_derendered == before + 1 &&
              grparse::data_totals().chart_derender_skipped == skipped_before,
          "the counters move by the folded count only");
  const FakeEnrichService::Seen seen = fake.seen();
  require(seen.options_first && seen.options.do_chart_extraction() &&
              !seen.options.do_picture_description() && seen.options.timeout_seconds() == 5 &&
              seen.options.vlm_endpoint() == "http://vlm.test:8085" && !seen.options.return_document(),
          "options lead the stream and ask for chart extraction only");
  require(seen.chunk_parsed, "the completing chunk parses as a Document");
  require(seen.images_before_complete && seen.complete_seen && seen.image_refs.size() == 1 &&
              seen.image_refs[0] == "#/pictures/0" && seen.image_bytes[0] == kPng,
          "the crop arrives before the completing chunk, keyed by self_ref");
  require(seen.document.pictures_size() == 1 && seen.document.pictures(0).image().uri().empty(),
          "the peer receives only the candidate, stripped of inline pixels");
  require(document.pictures(0).meta().tabular_chart().created_by() == "fake-vlm" &&
              document.pictures(0).source_size() == 1,
          "the fold landed on the original document");
  require(document.pictures(1).annotations_size() == 1 && document.pictures(3).annotations_size() == 1,
          "the other pictures are untouched");
  require(document.texts_size() == 0 && document.tables_size() == 0,
          "the leg adds annotations only, never items");
}

// A peer that sends two tables for one picture folds one: the picture ends
// with a single tabular annotation and a single GenerationSource, the report
// never goes negative, and the process skip counter does not move (a
// negative skip count cast to uint64 would wrap the exported metric).
void verify_duplicate_tables_fold_once_and_never_go_negative() {
  FakeEnrichService fake(FakeMode::kDuplicate);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  const uint64_t derendered_before = grparse::data_totals().charts_derendered;
  const uint64_t skipped_before = grparse::data_totals().chart_derender_skipped;
  const grparse::ChartDerenderReport report =
      grparse::derender_charts(server.channel(), options_for(server.target()), &document);
  require(report.candidates == 1 && report.derendered == 1,
          "one candidate answered twice is one derendered chart, got " +
              std::to_string(report.derendered));
  require(report.skipped == 0, "a duplicate answer is not a skip, got skipped=" +
                                   std::to_string(report.skipped));
  require(grparse::data_totals().charts_derendered == derendered_before + 1 &&
              grparse::data_totals().chart_derender_skipped == skipped_before,
          "the counters move by one derendered chart and no skips");
  int tabular = 0;
  for (const docv1::PictureAnnotation& one : document.pictures(0).annotations()) {
    if (one.has_tabular_chart()) ++tabular;
  }
  require(tabular == 1, "the picture carries one tabular annotation, got " + std::to_string(tabular));
  require(document.pictures(0).source_size() == 1, "the picture carries one GenerationSource");
  require(report.warnings.size() == 1 && report.warnings[0].message.contains("#/pictures/0") &&
              report.warnings[0].message.contains("duplicate"),
          "the second table is reported as a duplicate: " +
              (report.warnings.empty() ? std::string("no warning") : report.warnings[0].message));
}

// A picture the arena never named gets the positional self_ref on the wire,
// so the table the peer returns under that name has to land on it.
void verify_fold_lands_on_a_picture_without_self_ref() {
  docv1::Document document = sample_document();
  document.mutable_pictures(0)->clear_self_ref();
  const std::vector<grparse::ChartCandidate> candidates =
      grparse::chart_derender_candidates(document);
  require(candidates.size() == 1 && candidates[0].self_ref == "#/pictures/0",
          "an unnamed picture is sent under its positional self_ref");
  enrichv1::ItemAnnotation annotation;
  annotation.set_self_ref(candidates[0].self_ref);
  annotation.set_model("fake-vlm");
  *annotation.mutable_chart_table() = canned_table("Revenue by region");
  require(grparse::fold_chart_table(annotation, "", &document),
          "a table returned under the positional self_ref folds onto the unnamed picture");
  require(document.pictures(0).meta().tabular_chart().created_by() == "fake-vlm",
          "the fold landed on the picture that was sent");
  require(grparse::chart_derender_candidates(document).empty(),
          "the folded picture is no longer a candidate");
}

// A summary the model could not produce is skipped on its own: the table
// and the code still land, the chart counts as derendered, and the warning
// names the output.
void verify_one_failed_output_keeps_the_others() {
  FakeEnrichService fake(FakeMode::kSummarySkipped);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  grparse::ChartDerenderOptions options = options_for(server.target());
  options.chart_extraction = all_outputs_preset();
  const grparse::ChartDerenderReport report =
      grparse::derender_charts(server.channel(), options, &document);
  require(report.derendered == 1 && report.skipped == 0 && report.chart_tables == 1 &&
              report.chart_summaries == 0 && report.chart_codes == 1,
          "the chart is derendered without its summary");
  require(report.warnings.size() == 1 && report.warnings[0].message.contains("CHART_OUTPUT_SUMMARY") &&
              report.warnings[0].message.contains("empty summary"),
          "the warning names the skipped output: " +
              (report.warnings.empty() ? std::string("no warning") : report.warnings[0].message));
  require(!document.pictures(0).meta().has_description() &&
              document.pictures(0).meta().code().text() == "import matplotlib.pyplot as plt",
          "no description, code present");
}

// The fold refuses to overwrite: a picture that already has a description
// or code keeps it.
void verify_summary_and_code_fold_once() {
  docv1::Document document = sample_document();
  enrichv1::ItemAnnotation summary;
  summary.set_self_ref("#/pictures/0");
  summary.set_model("chart-vlm");
  summary.mutable_chart_summary()->set_text("first");
  require(grparse::fold_chart_summary(summary, "", &document), "a summary folds");
  summary.mutable_chart_summary()->set_text("second");
  require(!grparse::fold_chart_summary(summary, "", &document) &&
              document.pictures(0).meta().description().text() == "first",
          "a second summary does not overwrite");
  enrichv1::ItemAnnotation code;
  code.set_self_ref("#/pictures/0");
  code.set_model("chart-vlm");
  code.mutable_chart_code()->set_text("plot()");
  require(grparse::fold_chart_code(code, "", &document) &&
              document.pictures(0).meta().code().language() == docv1::CODE_LANGUAGE_LABEL_PYTHON,
          "code folds as Python even when the peer leaves the language unset");
  code.mutable_chart_code()->set_text("other()");
  require(!grparse::fold_chart_code(code, "", &document) &&
              document.pictures(0).meta().code().text() == "plot()",
          "a second code does not overwrite");
  enrichv1::ItemAnnotation empty = code;
  empty.set_self_ref("#/pictures/1");
  empty.mutable_chart_code()->clear_text();
  require(!grparse::fold_chart_code(empty, "", &document), "empty code folds nothing");
  require(document.pictures(0).source_size() == 1,
          "the same model and endpoint is one GenerationSource");
}

void verify_repetition_truncation_folds_typed() {
  docv1::Document document;
  auto* code = document.add_texts()->mutable_code();
  code->set_self_ref("#/texts/0");
  code->set_text("x");
  auto* formula = document.add_texts()->mutable_formula();
  formula->mutable_base()->set_self_ref("#/texts/1");
  formula->mutable_base()->set_text("y");

  enrichv1::ItemAnnotation code_ann;
  code_ann.set_self_ref("#/texts/0");
  code_ann.set_model("code-formula-v2");
  code_ann.mutable_code()->set_text("\\quad");
  code_ann.mutable_code()->set_truncated_on_repetition(true);
  require(grparse::fold_code_annotation(code_ann, &document), "truncated code still folds");
  const auto& code_sources = document.texts(0).code().source();
  require(code_sources.size() == 1 && code_sources[0].has_generation() &&
              code_sources[0].generation().model() == "code-formula-v2" &&
              code_sources[0].generation().truncation() ==
                  docv1::GENERATION_TRUNCATION_REPETITION,
          "the code item carries a typed REPETITION truncation naming the model");

  enrichv1::ItemAnnotation formula_ann;
  formula_ann.set_self_ref("#/texts/1");
  formula_ann.set_model("code-formula-v2");
  formula_ann.mutable_formula()->set_text("a+b");
  require(grparse::fold_formula_annotation(formula_ann, &document), "formula folds");
  require(document.texts(1).formula().base().source().empty(),
          "an untruncated formula gets no truncation source");
  formula_ann.mutable_formula()->set_truncated_on_repetition(true);
  require(grparse::fold_formula_annotation(formula_ann, &document), "truncated formula folds");
  require(grparse::fold_formula_annotation(formula_ann, &document), "folds again");
  const auto& formula_sources = document.texts(1).formula().base().source();
  require(formula_sources.size() == 1 &&
              formula_sources[0].generation().truncation() ==
                  docv1::GENERATION_TRUNCATION_REPETITION,
          "the formula carries one REPETITION truncation per model");
}

}  // namespace chart_derender_test

