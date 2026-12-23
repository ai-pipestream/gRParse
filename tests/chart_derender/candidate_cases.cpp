// What is sent to the enrich service, and with which options.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#include "grparse/chart_derender.h"
#include "grparse/data_totals.h"
#include "grparse/document_parser_service.h"
#include "../../src/source_parse.h"
#include "support/check.h"

namespace chart_derender_test {

void verify_candidates_need_a_chart_verdict_pixels_and_no_typed_table() {
  const docv1::Document document = sample_document();
  const std::vector<grparse::ChartCandidate> candidates =
      grparse::chart_derender_candidates(document);
  require(candidates.size() == 1, "only the raster chart with pixels is a candidate");
  require(candidates[0].self_ref == "#/pictures/0" && candidates[0].picture_index == 0,
          "the candidate keeps its arena identity");
  require(candidates[0].mimetype == "image/png" && candidates[0].bytes == kPng,
          "the data URI decodes back to the original bytes");
  const docv1::Document request = grparse::chart_derender_request_document(document, candidates);
  require(request.pictures_size() == 1 && request.pictures(0).self_ref() == "#/pictures/0" &&
              request.pictures(0).image().uri().empty() &&
              request.pictures(0).annotations_size() == 1 &&
              request.body().children_size() == 1,
          "the request carries the candidate without its pixels and lists it under the body");
  require(grparse::chart_derender_candidates(request).empty(),
          "a stripped picture is not a candidate again: the pixels travel separately");

  // The same picture with its pixels in ImageRef.data, where a producer that
  // holds the bytes puts them.
  docv1::Document held = sample_document();
  held.mutable_pictures(0)->mutable_image()->clear_uri();
  held.mutable_pictures(0)->mutable_image()->set_data(kPng);
  const std::vector<grparse::ChartCandidate> from_data = grparse::chart_derender_candidates(held);
  require(from_data.size() == 1 && from_data[0].self_ref == "#/pictures/0",
          "a picture whose pixels are in the data field is a candidate");
  require(from_data[0].mimetype == "image/png" && from_data[0].bytes == kPng,
          "with the bytes as they are and the ref's own media type");
  const docv1::Document held_request = grparse::chart_derender_request_document(held, from_data);
  require(held_request.pictures_size() == 1 && !held_request.pictures(0).image().has_data() &&
              held_request.pictures(0).image().uri().empty(),
          "the request leaves the pixels out wherever the picture kept them");
  docv1::Document malformed = document;
  malformed.mutable_pictures(0)->mutable_image()->set_uri("data:image/png;base64,@@@");
  require(grparse::chart_derender_candidates(malformed).empty(),
          "a data URI that is not base64 skips its picture instead of throwing");
}

void verify_picture_description_engine_fields_reach_enrich() {
  FakeEnrichService fake(FakeMode::kAnswer);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  grparse::ChartDerenderOptions options = options_for(server.target());
  options.do_chart_extraction = false;
  options.do_picture_description = true;
  options.picture_description_preset_raw = "ibm-granite/granite-vision";
  options.vlm_endpoint = "http://api.vlm:9000/v1";
  options.concurrency = 3;
  options.item_timeout = std::chrono::milliseconds(2500);
  const grparse::ChartDerenderReport report =
      grparse::derender_charts(server.channel(), options, &document);
  require(report.warnings.size() <= 1, "description-only dial may warn on empty describe set");
  const FakeEnrichService::Seen seen = fake.seen();
  require(seen.options.do_picture_description() && !seen.options.do_chart_extraction() &&
              seen.options.picture_description_preset_raw() == "ibm-granite/granite-vision" &&
              seen.options.vlm_endpoint() == "http://api.vlm:9000/v1" &&
              seen.options.concurrency() == 3 && seen.options.timeout_seconds() == 3,
          "local repo_id and api url/concurrency/timeout reach enrich options");
}

void verify_picture_description_class_filters() {
  docv1::Document document = sample_document();
  // sample_document picture 0 is bar_chart with pixels; others vary.
  grparse::ChartDerenderOptions options;
  options.do_picture_description = true;
  options.do_chart_extraction = false;
  options.picture_description_allow = {"photograph"};
  // Force a path that builds candidates without dialing: empty target.
  const grparse::ChartDerenderReport denied =
      grparse::derender_charts(nullptr, options, &document);
  require(denied.candidates == 0 && denied.warnings.empty(),
          "allow=photograph excludes bar_chart candidates before dial");

  options.picture_description_allow = {"bar_chart"};
  options.picture_description_min_confidence = 0.99;
  // sample top confidence is 0.9 — below the floor.
  const grparse::ChartDerenderReport low =
      grparse::derender_charts(nullptr, options, &document);
  require(low.candidates == 0,
          "min confidence above the top class score excludes the picture");

  options.picture_description_min_confidence = 0.5;
  options.target = "enrich:unused";
  const grparse::ChartDerenderReport ready =
      grparse::derender_charts(nullptr, options, &document);
  require(ready.candidates == 0 && ready.warnings.size() == 1 &&
              ready.warnings[0].message.contains("GRPARSE_ENRICH_TARGET"),
          "allow=bar_chart at 0.5 selects the chart but skips without a channel");
}

namespace {

// Everything the process writes to stdout and stderr while `body` runs.
// A redirect that fails throws, so the no-leak checks never pass on an
// empty capture; the streams are restored even when `body` throws.
template <typename Body>
std::string captured_output(Body body) {
  const auto checked = [](int result, const char* what) {
    if (result < 0) throw std::runtime_error(std::string(what) + " failed");
    return result;
  };
  std::fflush(stdout);
  std::fflush(stderr);
  char path[] = "/tmp/chart-derender-output-XXXXXX";
  const int file = checked(mkstemp(path), "mkstemp");
  const int saved_out = checked(dup(STDOUT_FILENO), "dup stdout");
  const int saved_err = checked(dup(STDERR_FILENO), "dup stderr");
  const auto restore = [&] {
    std::fflush(stdout);
    std::fflush(stderr);
    checked(dup2(saved_out, STDOUT_FILENO), "restore stdout");
    checked(dup2(saved_err, STDERR_FILENO), "restore stderr");
    close(saved_out);
    close(saved_err);
    close(file);
  };
  try {
    checked(dup2(file, STDOUT_FILENO), "redirect stdout");
    checked(dup2(file, STDERR_FILENO), "redirect stderr");
    body();
  } catch (...) {
    restore();
    std::remove(path);
    throw;
  }
  restore();
  std::ifstream in(path);
  std::stringstream text;
  text << in.rdbuf();
  std::remove(path);
  return text.str();
}

}  // namespace

// Docling's picture_description_api prompt, params and headers reach
// grpc-enrich as the typed EnrichOptions fields, resolved by the same
// function validate_options runs; a header value never shows up in a
// warning or on the process's output, with the data log on.
void verify_picture_description_api_call_reaches_enrich() {
  namespace parsev1 = ai::pipestream::parse::v1;
  const std::string secret = "Bearer sk-never-logged-4711";
  parsev1::PictureDescriptionApi api;
  api.set_url("http://api.vlm:9000/v1");
  api.set_prompt("List every object in the picture.");
  (*api.mutable_params())["model"].set_string_value("granite-vision");
  (*api.mutable_params())["max_completion_tokens"].set_int_value(512);
  (*api.mutable_params())["temperature"].set_double_value(0.2);
  (*api.mutable_params())["top_p"].set_double_value(0.9);
  (*api.mutable_params())["seed"].set_int_value(7);
  (*api.mutable_headers())["X-Tenant"] = "acme";
  (*api.mutable_headers())["Authorization"] = secret;

  FakeEnrichService fake(FakeMode::kAnswer);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  grparse::ChartDerenderOptions options = options_for(server.target());
  options.do_chart_extraction = false;
  options.do_picture_description = true;
  options.vlm_endpoint = api.url();
  auto call = grparse::picture_description_call(api, "ConvertSource");
  require(call.has_value(),
          "the api's prompt, params and headers resolve: " +
              (call.has_value() ? std::string() : call.error().error_message()));
  options.picture_description_call = std::move(*call);
  grparse::ChartDerenderReport report;
  const std::string output = captured_output(
      [&] { report = grparse::derender_charts(server.channel(), options, &document); });

  const enrichv1::EnrichOptions seen = fake.seen().options;
  require(seen.picture_description_prompt() == "List every object in the picture.",
          "the prompt reaches enrich");
  const enrichv1::VlmGenerationParams& params = seen.picture_description_params();
  require(seen.has_picture_description_params() && params.model() == "granite-vision" &&
              params.has_max_tokens() && params.max_tokens() == 512 &&
              params.has_temperature() && params.temperature() == 0.2 &&
              params.has_top_p() && params.top_p() == 0.9 && params.has_seed() &&
              params.seed() == 7,
          "the params reach enrich as typed fields, max_completion_tokens as max_tokens");
  require(seen.vlm_headers_size() == 2 && seen.vlm_headers(0).name() == "Authorization" &&
              seen.vlm_headers(0).value() == secret && seen.vlm_headers(1).name() == "X-Tenant" &&
              seen.vlm_headers(1).value() == "acme",
          "the headers reach enrich as VlmHeader entries in name order");
  require(seen.vlm_endpoint() == "http://api.vlm:9000/v1",
          "the headers travel with the per-request endpoint they are for");
  for (const grparse::Warning& warning : report.warnings) {
    require(!warning.message.contains("sk-never-logged"), "no warning carries a header value");
  }
  require(!output.contains("sk-never-logged"), "nothing written to stdout or stderr carries "
                                               "a header value");

  // No params and no headers send no message and no entries, so the enrich
  // preset's model and budget stay in place.
  parsev1::PictureDescriptionApi bare;
  bare.set_url("http://api.vlm:9000/v1");
  const auto plain = grparse::picture_description_call(bare, "ConvertSource");
  require(plain.has_value() && plain->prompt.empty() && !plain->params.has_value() &&
              plain->headers.empty(),
          "an api without prompt, params or headers adds nothing");
}

// The resolved preset travels as ChartExtractionOptions, and the table,
// summary and code that come back land in meta.tabular_chart,
// meta.description and meta.code, each created_by the model, with one
// GenerationSource naming the model and the preset's endpoint.
void verify_chart_outputs_reach_enrich_and_fold_into_meta() {
  FakeEnrichService fake(FakeMode::kOutputs);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  grparse::ChartDerenderOptions options = options_for(server.target());
  options.chart_extraction = all_outputs_preset();
  const grparse::ChartDerenderReport report =
      grparse::derender_charts(server.channel(), options, &document);
  require(report.candidates == 1 && report.derendered == 1 && report.skipped == 0 &&
              report.chart_tables == 1 && report.chart_summaries == 1 && report.chart_codes == 1,
          "one chart, three outputs folded");
  require(report.warnings.empty(), "a complete answer has no warnings");
  const FakeEnrichService::Seen seen = fake.seen();
  require(seen.options.has_chart_extraction(), "the preset travels as ChartExtractionOptions");
  const enrichv1::ChartExtractionOptions& chart = seen.options.chart_extraction();
  require(chart.has_csv() && chart.csv() && chart.summary() && chart.code() &&
              chart.natural_language_prompts() && chart.model() == "chart-vlm" &&
              chart.vlm_endpoint() == "http://charts.test:9000",
          "outputs, prompt dialect, model and endpoint all reach enrich");
  require(seen.options.vlm_endpoint() == "http://vlm.test:8085",
          "the request endpoint stays for the other jobs");
  const docv1::PictureItem& picture = document.pictures(0);
  require(picture.meta().tabular_chart().created_by() == "chart-vlm" &&
              picture.meta().tabular_chart().chart_data().table_cells_size() == 6,
          "the table lands in meta.tabular_chart");
  require(picture.meta().description().text() == "Revenue is higher in the North." &&
              picture.meta().description().created_by() == "chart-vlm",
          "the summary lands in meta.description, attributed to the model");
  require(picture.meta().code().text() == "import matplotlib.pyplot as plt" &&
              picture.meta().code().language() == docv1::CODE_LANGUAGE_LABEL_PYTHON &&
              picture.meta().code().created_by() == "chart-vlm",
          "the code lands in meta.code as Python, attributed to the model");
  require(picture.source_size() == 1 && picture.source(0).generation().model() == "chart-vlm" &&
              picture.source(0).generation().endpoint() == "http://charts.test:9000",
          "one GenerationSource names the model and the chart endpoint");
}

void verify_off_by_default_dials_nothing() {
  grparse::CollectorTargets targets;
  require(!targets.derender.enabled(), "no target, no leg");
  grparse::CollectorEndpoints endpoints(targets);
  require(!endpoints.has_derender() && endpoints.enrich_channel() == nullptr,
          "unconfigured endpoints hand out no enrich channel");
  docv1::Document document = sample_document();
  const std::string before = document.SerializeAsString();
  const uint64_t skipped_before = grparse::data_totals().chart_derender_skipped;
  const grparse::ChartDerenderReport report =
      grparse::derender_charts(nullptr, grparse::ChartDerenderOptions{}, &document);
  require(report.candidates == 1 && report.derendered == 0 && report.skipped == 1 &&
              report.warnings.size() == 1 && report.warnings[0].message.contains("GRPARSE_ENRICH_TARGET"),
          "calling the leg without a target names the variable and skips");
  require(grparse::data_totals().chart_derender_skipped == skipped_before + 1,
          "the skip is counted");
  require(document.SerializeAsString() == before, "nothing changed");
  docv1::Document plain;
  plain.mutable_body()->set_self_ref("#/body");
  const grparse::ChartDerenderReport nothing =
      grparse::derender_charts(nullptr, grparse::ChartDerenderOptions{}, &plain);
  require(nothing.candidates == 0 && nothing.warnings.empty(),
          "a document without chart candidates is not even a warning");

  grparse::CollectorTargets configured;
  configured.derender.target = "enrich:50056";
  grparse::CollectorEndpoints wired(configured);
  require(wired.has_derender() && wired.enrich_channel() != nullptr &&
              wired.enrich_channel() == wired.enrich_channel(),
          "a configured target gets one lazily created channel");
}

void verify_code_formula_options_reach_enrich_typed() {
  FakeEnrichService fake(FakeMode::kAnswer);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  grparse::ChartDerenderOptions options = options_for(server.target());
  options.do_chart_extraction = false;
  options.do_code_enrichment = true;
  options.code_formula_preset = enrichv1::CODE_FORMULA_PRESET_GRANITE_DOCLING;
  options.code_formula_expansion_factor = 0.25;
  options.code_formula_stop_on_repetition = false;
  grparse::derender_charts(server.channel(), options, &document);
  const FakeEnrichService::Seen seen = fake.seen();
  require(seen.options.do_code_enrichment() &&
              seen.options.code_formula_preset() == enrichv1::CODE_FORMULA_PRESET_GRANITE_DOCLING &&
              seen.options.code_formula_preset_raw().empty(),
          "the code/formula preset travels typed, never as a raw name");
  require(seen.options.has_code_formula_expansion_factor() &&
              seen.options.code_formula_expansion_factor() == 0.25,
          "expansion_factor reaches enrich");
  require(seen.options.has_code_formula_stop_on_repetition() &&
              !seen.options.code_formula_stop_on_repetition(),
          "an explicit stop_on_repetition=false reaches enrich");

  FakeEnrichService defaults_fake(FakeMode::kAnswer);
  ServerFixture defaults_server(&defaults_fake);
  docv1::Document second = sample_document();
  grparse::ChartDerenderOptions defaults = options_for(defaults_server.target());
  defaults.do_chart_extraction = false;
  defaults.do_formula_enrichment = true;
  grparse::derender_charts(defaults_server.channel(), defaults, &second);
  const FakeEnrichService::Seen default_seen = defaults_fake.seen();
  require(default_seen.options.code_formula_preset() ==
              enrichv1::CODE_FORMULA_PRESET_CODE_FORMULA_V2,
          "the Docling default preset (CodeFormulaV2) is sent typed");
  require(!default_seen.options.has_code_formula_expansion_factor() &&
              !default_seen.options.has_code_formula_stop_on_repetition(),
          "unset tunables stay unset so enrich applies Docling's defaults");
  require(default_seen.options.formula_prompt() == enrichv1::FORMULA_PROMPT_UNSPECIFIED,
          "an unset formula prompt lets enrich choose by model");

  FakeEnrichService pinned_fake(FakeMode::kAnswer);
  ServerFixture pinned_server(&pinned_fake);
  docv1::Document third = sample_document();
  grparse::ChartDerenderOptions pinned = options_for(pinned_server.target());
  pinned.do_chart_extraction = false;
  pinned.do_formula_enrichment = true;
  pinned.formula_prompt = enrichv1::FORMULA_PROMPT_CODEFORMULA_TOKEN;
  grparse::derender_charts(pinned_server.channel(), pinned, &third);
  require(pinned_fake.seen().options.formula_prompt() == enrichv1::FORMULA_PROMPT_CODEFORMULA_TOKEN,
          "a pinned formula prompt reaches enrich");
}

// Code and formula crops ride the stream as ItemImage frames under the item's
// self_ref, ahead of the completing chunk, and only when one of those jobs
// is on: a chart-only call never carries them.
void verify_item_crops_reach_enrich_with_code_formula_jobs() {
  grparse::ChartCandidate crop;
  crop.picture_index = -1;
  crop.self_ref = "#/texts/3";
  crop.mimetype = "image/png";
  crop.bytes = kPng + "formula";

  FakeEnrichService fake(FakeMode::kAnswer);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  grparse::ChartDerenderOptions options = options_for(server.target());
  options.do_chart_extraction = false;
  options.do_formula_enrichment = true;
  grparse::derender_charts(server.channel(), options, &document, grparse::kNoCollectorDeadline, {},
                           {crop});
  const FakeEnrichService::Seen seen = fake.seen();
  require(std::ranges::find(seen.image_refs, "#/texts/3") != seen.image_refs.end(),
          "the formula crop goes out under its self_ref");
  const auto at = std::ranges::find(seen.image_refs, "#/texts/3") - seen.image_refs.begin();
  require(seen.image_bytes[static_cast<size_t>(at)] == crop.bytes, "with its pixels unchanged");
  require(seen.images_before_complete, "before the completing document chunk");

  FakeEnrichService chart_fake(FakeMode::kAnswer);
  ServerFixture chart_server(&chart_fake);
  docv1::Document second = sample_document();
  grparse::derender_charts(chart_server.channel(), options_for(chart_server.target()), &second,
                           grparse::kNoCollectorDeadline, {}, {crop});
  const FakeEnrichService::Seen chart_seen = chart_fake.seen();
  require(std::ranges::find(chart_seen.image_refs, "#/texts/3") == chart_seen.image_refs.end(),
          "a chart-only call sends no code/formula crop");
}

// A selected picture whose inline pixels do not decode is never sent, so no
// answer can come back for it; that is said, on the picture, rather than
// left to look like a picture nobody selected.
void verify_undecodable_inline_pixels_are_reported() {
  docv1::Document document = sample_document();
  document.mutable_pictures(0)->mutable_image()->set_uri("data:image/png;base64,@@@");
  grparse::ChartDerenderOptions options;
  options.target = "enrich:unused";
  const grparse::ChartDerenderReport report = grparse::derender_charts(nullptr, options, &document);
  require_equal(report.pictures_undecodable, 1, "the undecodable chart picture is counted");
  const std::vector<grparse::Warning> missing =
      warnings_coded(report, docv1::WARNING_CODE_ENRICHMENT_CROP_MISSING);
  require(missing.size() == 1 && missing[0].item_ref == "#/pictures/0" &&
              report.warnings.size() == 1,
          "and reported once, on the picture:" + all_messages(report));

  // Selected by two jobs, still one picture and one warning.
  docv1::Document both = sample_document();
  both.mutable_pictures(0)->mutable_image()->set_uri("data:image/png;base64,@@@");
  both.mutable_pictures(1)->mutable_image()->clear_uri();
  both.mutable_pictures(2)->mutable_image()->clear_uri();
  options.do_picture_description = true;
  const grparse::ChartDerenderReport twice = grparse::derender_charts(nullptr, options, &both);
  require(twice.pictures_undecodable == 1 &&
              warnings_coded(twice, docv1::WARNING_CODE_ENRICHMENT_CROP_MISSING).size() == 1,
          "a picture two jobs selected is reported once:" + all_messages(twice));
}

}  // namespace chart_derender_test

