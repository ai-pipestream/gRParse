// Proves the chart derender leg against an in-process fake EnrichService:
// candidate selection (verdict, pixels, no office charts), the request
// shape on the wire (options first, crops, then the completing chunk), the
// fold (typed annotation, meta created_by, GenerationSource), the counters,
// the skip and empty-table paths, the deadline path, an unreachable peer,
// and the off-by-default path in which nothing is dialed.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <unistd.h>

#include "../src/source_parse.h"
#include "ai/pipestream/enrich/v1/enrich_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/chart_derender.h"
#include "grparse/data_totals.h"
#include "grparse/document_parser_service.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace enrichv1 = ai::pipestream::enrich::v1;

namespace {

using grparse_test::require;
using grparse_test::require_equal;

const std::string kPng = "\x89PNG\r\n\x1a\nfake-chart-pixels";

docv1::PictureItem* add_picture(docv1::Document* document, const std::string& verdict,
                                bool with_image) {
  docv1::PictureItem* picture = document->add_pictures();
  picture->set_self_ref("#/pictures/" + std::to_string(document->pictures_size() - 1));
  picture->mutable_parent()->set_ref("#/body");
  picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  document->mutable_body()->add_children()->set_ref(picture->self_ref());
  if (!verdict.empty()) {
    docv1::PictureClassificationData* classification =
        picture->add_annotations()->mutable_classification();
    classification->set_provenance("figure-classifier");
    docv1::PictureClassificationClass* top = classification->add_predicted_classes();
    top->set_class_name(verdict);
    top->set_confidence(0.9);
    docv1::PictureClassificationClass* second = classification->add_predicted_classes();
    second->set_class_name("other");
    second->set_confidence(0.1);
  }
  if (with_image) {
    docv1::ImageRef* image = picture->mutable_image();
    image->set_mimetype("image/png");
    image->set_uri("data:image/png;base64," + grparse::encode_base64(kPng.data(), kPng.size()));
  }
  return picture;
}

// The document the leg sees after a parse: a raster bar chart with pixels,
// a photo, an office chart already bound to its typed table, and a chart
// verdict whose picture carries no pixels.
docv1::Document sample_document() {
  docv1::Document document;
  document.set_schema_name("docling_document_v2");
  document.set_name("charts.png");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  add_picture(&document, "bar_chart", true);
  add_picture(&document, "other", true);
  docv1::PictureItem* office = add_picture(&document, "", true);
  office->set_label(docv1::DOC_ITEM_LABEL_CHART);
  office->add_annotations()->mutable_tabular_chart()->set_title("Office chart");
  add_picture(&document, "pie_chart", false);
  return document;
}

enrichv1::ChartTable canned_table(const std::string& title) {
  enrichv1::ChartTable chart;
  chart.set_title(title);
  chart.set_csv("Region,Q1\nNorth,120\nSouth,80\n");
  docv1::TableData* table = chart.mutable_table();
  const char* texts[3][2] = {{"Region", "Q1"}, {"North", "120"}, {"South", "80"}};
  for (int row = 0; row < 3; row++) {
    for (int column = 0; column < 2; column++) {
      docv1::TableCell* cell = table->add_table_cells();
      cell->set_start_row_offset_idx(row);
      cell->set_end_row_offset_idx(row + 1);
      cell->set_start_col_offset_idx(column);
      cell->set_end_col_offset_idx(column + 1);
      cell->set_row_span(1);
      cell->set_col_span(1);
      cell->set_text(texts[row][column]);
      if (row == 0) cell->set_column_header(true);
      if (row > 0 && column == 1) cell->mutable_value()->set_number(std::atof(texts[row][column]));
    }
  }
  return chart;
}

enum class FakeMode {
  kAnswer,
  kSkip,
  kRefused,
  kItemTimeout,
  kItemTimeoutThenSlow,
  kEmptyTable,
  kSlow,
  kDuplicate,
  kOutputs,
  kSummarySkipped
};

class FakeEnrichService final : public enrichv1::EnrichService::Service {
 public:
  explicit FakeEnrichService(FakeMode mode) : mode_(mode) {}

  grpc::Status EnrichDocument(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<enrichv1::EnrichDocumentResponse, enrichv1::EnrichDocumentRequest>*
          stream) override {
    enrichv1::EnrichDocumentRequest request;
    Seen seen;
    bool first = true;
    while (stream->Read(&request)) {
      if (first) {
        seen.options_first = request.has_options();
        first = false;
      }
      if (request.has_options()) {
        seen.options = request.options();
      } else if (request.has_image()) {
        seen.images_before_complete = seen.images_before_complete && !seen.complete_seen;
        seen.image_refs.push_back(request.image().self_ref());
        seen.image_bytes.push_back(request.image().data());
      } else if (request.has_chunk()) {
        seen.chunk_bytes += request.chunk().data();
        if (request.chunk().complete()) seen.complete_seen = true;
      }
    }
    seen.chunk_parsed = seen.document.ParseFromString(seen.chunk_bytes);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      seen_ = seen;
    }
    ++calls_;
    if (mode_ == FakeMode::kSlow) {
      // Past any client deadline this test sets; the client must not wait.
      for (int tick = 0; tick < 150 && !context->IsCancelled(); tick++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      return grpc::Status::OK;
    }
    // The trailer counts what was written, as grpc-enrich's does.
    uint32_t annotations = 0;
    uint32_t skips = 0;
    const auto write = [&](const enrichv1::EnrichDocumentResponse& one) {
      if (one.has_annotation()) ++annotations;
      if (one.has_skipped()) ++skips;
      stream->Write(one);
    };
    enrichv1::EnrichDocumentResponse event;
    event.mutable_started()->set_chart_extractions(seen.document.pictures_size());
    write(event);
    for (const docv1::PictureItem& picture : seen.document.pictures()) {
      event.Clear();
      if (mode_ == FakeMode::kOutputs || mode_ == FakeMode::kSummarySkipped) {
        // One event per chart output, the way grpc-enrich answers a request
        // carrying ChartExtractionOptions.
        enrichv1::ItemAnnotation* table = event.mutable_annotation();
        table->set_self_ref(picture.self_ref());
        table->set_model("chart-vlm");
        *table->mutable_chart_table() = canned_table("Revenue by region");
        write(event);
        event.Clear();
        if (mode_ == FakeMode::kSummarySkipped) {
          event.mutable_skipped()->set_self_ref(picture.self_ref());
          event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_VLM_ERROR);
          event.mutable_skipped()->set_chart_output(enrichv1::CHART_OUTPUT_SUMMARY);
          event.mutable_skipped()->set_detail("chart model returned an empty summary");
        } else {
          enrichv1::ItemAnnotation* summary = event.mutable_annotation();
          summary->set_self_ref(picture.self_ref());
          summary->set_model("chart-vlm");
          summary->mutable_chart_summary()->set_text("Revenue is higher in the North.");
        }
        write(event);
        event.Clear();
        enrichv1::ItemAnnotation* code = event.mutable_annotation();
        code->set_self_ref(picture.self_ref());
        code->set_model("chart-vlm");
        code->mutable_chart_code()->set_text("import matplotlib.pyplot as plt");
        code->mutable_chart_code()->set_language(docv1::CODE_LANGUAGE_LABEL_PYTHON);
        write(event);
        continue;
      }
      if (mode_ == FakeMode::kSkip) {
        event.mutable_skipped()->set_self_ref(picture.self_ref());
        event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_VLM_ERROR);
        event.mutable_skipped()->set_detail("endpoint answered 503");
      } else if (mode_ == FakeMode::kItemTimeout || mode_ == FakeMode::kItemTimeoutThenSlow) {
        // grpc-enrich gave up on this item's VLM call; its stream ends OK.
        event.mutable_skipped()->set_self_ref(picture.self_ref());
        event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_VLM_TIMEOUT);
        event.mutable_skipped()->set_detail("the per-call timeout was 300 s");
      } else if (mode_ == FakeMode::kRefused) {
        // grpc-enrich's endpoint policy refused the request's endpoint.
        event.mutable_skipped()->set_self_ref(picture.self_ref());
        event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_ENDPOINT_REFUSED);
        event.mutable_skipped()->set_detail("endpoint host is not public");
      } else {
        enrichv1::ItemAnnotation* annotation = event.mutable_annotation();
        annotation->set_self_ref(picture.self_ref());
        annotation->set_model("fake-vlm");
        *annotation->mutable_chart_table() =
            mode_ == FakeMode::kEmptyTable ? enrichv1::ChartTable() : canned_table("Revenue by region");
      }
      write(event);
      // A peer that answers the same picture twice (a retry that also
      // delivered the first answer): the second table must not count.
      if (mode_ == FakeMode::kDuplicate) write(event);
      // Still at work on the next item when the client has heard enough.
      if (mode_ == FakeMode::kItemTimeoutThenSlow) {
        for (int tick = 0; tick < 300 && !context->IsCancelled(); tick++) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      }
    }
    event.Clear();
    event.mutable_complete()->set_succeeded(annotations);
    event.mutable_complete()->set_skipped(skips);
    write(event);
    return grpc::Status::OK;
  }

  struct Seen {
    bool options_first = false;
    bool images_before_complete = true;
    bool complete_seen = false;
    bool chunk_parsed = false;
    enrichv1::EnrichOptions options;
    std::vector<std::string> image_refs;
    std::vector<std::string> image_bytes;
    std::string chunk_bytes;
    docv1::Document document;
  };

  Seen seen() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return seen_;
  }
  int calls() const { return calls_.load(); }

 private:
  const FakeMode mode_;
  mutable std::mutex mutex_;
  Seen seen_;
  std::atomic<int> calls_{0};
};

class ServerFixture {
 public:
  explicit ServerFixture(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) {
      throw std::runtime_error("fake enrich server failed to start");
    }
  }
  ~ServerFixture() {
    if (server_ != nullptr) server_->Shutdown();
  }
  std::string target() const { return "127.0.0.1:" + std::to_string(port_); }
  std::shared_ptr<grpc::Channel> channel() const {
    return grpc::CreateChannel(target(), grpc::InsecureChannelCredentials());
  }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

grparse::ChartDerenderOptions options_for(const std::string& target,
                                          std::chrono::milliseconds timeout =
                                              std::chrono::milliseconds(5000)) {
  grparse::ChartDerenderOptions options;
  options.target = target;
  options.timeout = timeout;
  options.item_timeout = std::chrono::milliseconds(4500);
  options.vlm_endpoint = "http://vlm.test:8085";
  return options;
}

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

void verify_skip_events_and_empty_tables_count_as_skipped() {
  for (FakeMode mode : {FakeMode::kSkip, FakeMode::kRefused, FakeMode::kEmptyTable}) {
    FakeEnrichService fake(mode);
    ServerFixture server(&fake);
    docv1::Document document = sample_document();
    const std::string before = document.SerializeAsString();
    const uint64_t skipped_before = grparse::data_totals().chart_derender_skipped;
    const grparse::ChartDerenderReport report =
        grparse::derender_charts(server.channel(), options_for(server.target()), &document);
    require(report.candidates == 1 && report.derendered == 0 && report.skipped == 1,
            "a skip event or an empty table is one skipped candidate");
    require(report.warnings.size() == 1 && report.warnings[0].message.contains("#/pictures/0"),
            "the skip names the picture: " +
                (report.warnings.empty() ? std::string("no warning") : report.warnings[0].message));
    if (mode == FakeMode::kSkip) {
      require(report.warnings[0].message.contains("SKIP_REASON_VLM_ERROR") &&
                  report.warnings[0].message.contains("503"),
              "the peer's reason and detail survive");
    }
    if (mode == FakeMode::kRefused) {
      require(report.warnings[0].message.contains("SKIP_REASON_ENDPOINT_REFUSED") &&
                  report.warnings[0].message.contains("not public"),
              "an endpoint the enrich policy refused is reported by name: " + report.warnings[0].message);
    }
    require(grparse::data_totals().chart_derender_skipped == skipped_before + 1,
            "the skipped counter moves by one");
    require(report.timeout_error.empty() && grparse::enrich_leg_status(report).ok(),
            "a skip that is not a timeout fails nothing");
    require(document.SerializeAsString() == before, "the document is byte-identical");
  }
}

// A VLM call the peer gave up on comes back as a skip on a stream that ends
// OK, so the stream's status alone would pass it off as enriched.
void verify_an_item_the_peer_timed_out_is_an_error() {
  FakeEnrichService fake(FakeMode::kItemTimeout);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  const grparse::ChartDerenderReport report =
      grparse::derender_charts(server.channel(), options_for(server.target()), &document);
  const grpc::Status status = grparse::enrich_leg_status(report);
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
          "an item the peer timed out fails the leg DEADLINE_EXCEEDED");
  require(status.error_message().contains("#/pictures/0 within the limit on one call, 4.5 s "
                                           "(GRPARSE_ENRICH_ITEM_TIMEOUT_MS)") &&
              status.error_message().contains("the per-call timeout was 300 s"),
          "the error names the item, the limit, its setting and the peer's words: " +
              status.error_message());
  // A limit the request set is named as the request's.
  docv1::Document asked = sample_document();
  grparse::ChartDerenderOptions from_request = options_for(server.target());
  from_request.item_timeout_setting = "picture_description_api.timeout";
  require(grparse::enrich_leg_status(
              grparse::derender_charts(server.channel(), from_request, &asked))
              .error_message()
              .contains("4.5 s (picture_description_api.timeout)"),
          "the request's own limit is the one named");
}

// The first timed-out item has failed the request, so the leg does not wait
// for a peer that is still working through the rest.
void verify_the_first_item_timeout_ends_the_leg() {
  FakeEnrichService fake(FakeMode::kItemTimeoutThenSlow);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  const auto started = std::chrono::steady_clock::now();
  const grparse::ChartDerenderReport report =
      grparse::derender_charts(server.channel(), options_for(server.target()), &document);
  require(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(1200),
          "the leg ends at the first item timeout, not at the peer's pace");
  const grpc::Status status = grparse::enrich_leg_status(report);
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED &&
              status.error_message().contains("GRPARSE_ENRICH_ITEM_TIMEOUT_MS"),
          "the item limit stays the reason after the cancel: " + status.error_message());
  for (const grparse::Warning& warning : report.warnings) {
    require(!warning.message.contains("CANCELLED"),
            "the leg's own cancel is not reported as the peer's failure: " + warning.message);
  }
}

void verify_deadline_bounds_the_leg_and_is_an_error() {
  FakeEnrichService fake(FakeMode::kSlow);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  const std::string before = document.SerializeAsString();
  const auto started = std::chrono::steady_clock::now();
  const grparse::ChartDerenderReport report = grparse::derender_charts(
      server.channel(), options_for(server.target(), std::chrono::milliseconds(300)), &document);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(elapsed < std::chrono::milliseconds(1200),
          "the leg returns at its own deadline, not the peer's pace");
  require(report.candidates == 1 && report.derendered == 0 && report.skipped == 1,
          "a timed-out candidate is skipped");
  require(!report.warnings.empty() && report.warnings[0].message.contains("DEADLINE_EXCEEDED"),
          "the timeout is reported as such: " +
              (report.warnings.empty() ? std::string("no warning") : report.warnings[0].message));
  require(document.SerializeAsString() == before, "a timeout leaves the document untouched");
  const grpc::Status status = grparse::enrich_leg_status(report);
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED &&
              status.error_message().contains("0.3 s limit (GRPARSE_ENRICH_TIMEOUT_MS)"),
          "a timeout is an error that names the setting that ran out: " +
              status.error_message());
  // The inbound call's own deadline caps the leg even when the configured
  // timeout is generous.
  docv1::Document again = sample_document();
  const auto started_again = std::chrono::steady_clock::now();
  const grpc::Status inbound = grparse::enrich_leg_status(
      grparse::derender_charts(server.channel(), options_for(server.target()), &again,
                               std::chrono::system_clock::now() + std::chrono::milliseconds(200)));
  require(std::chrono::steady_clock::now() - started_again < std::chrono::milliseconds(1200),
          "the inbound deadline wins over the leg's own timeout");
  require(inbound.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED &&
              inbound.error_message().contains("the request's deadline ran out"),
          "the request's deadline is named, not the setting: " + inbound.error_message());
  require(grparse::ChartDerenderOptions().timeout == std::chrono::hours(1) &&
              grparse::ChartDerenderOptions().item_timeout == std::chrono::seconds(120),
          "by default a model call gets 120 s and the whole leg one hour");
}

// The leg ends with the inbound call: a cancelled caller cancels the enrich
// call instead of leaving it to run out its own timeout.
void verify_cancel_hook_ends_the_leg() {
  FakeEnrichService fake(FakeMode::kSlow);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  const auto started = std::chrono::steady_clock::now();
  const grparse::ChartDerenderReport report = grparse::derender_charts(
      server.channel(), options_for(server.target()), &document, grparse::kNoCollectorDeadline,
      [started] { return std::chrono::steady_clock::now() - started > std::chrono::milliseconds(200); });
  require(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(1000),
          "the leg returns once the caller is gone, not at the peer's pace");
  require(!report.warnings.empty() && report.warnings[0].message.contains("CANCELLED"),
          "the cancel is reported as such: " +
              (report.warnings.empty() ? std::string("no warning") : report.warnings[0].message));
}

// A peer that answers each image before it reads the next: its answers fill
// this client's receive window, it stops reading, and an upload that sent
// every image before reading anything would stall until the deadline.
class InterleavingEnrichService final : public enrichv1::EnrichService::Service {
 public:
  grpc::Status EnrichDocument(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<enrichv1::EnrichDocumentResponse, enrichv1::EnrichDocumentRequest>*
          stream) override {
    enrichv1::EnrichDocumentRequest request;
    enrichv1::EnrichDocumentResponse event;
    uint32_t skips = 0;
    while (stream->Read(&request)) {
      if (!request.has_image()) continue;
      event.Clear();
      event.mutable_skipped()->set_self_ref(request.image().self_ref());
      event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_VLM_ERROR);
      event.mutable_skipped()->set_detail(std::string(512U * 1024U, 'x'));
      if (!stream->Write(event)) break;
      ++skips;
    }
    event.Clear();
    event.mutable_complete()->set_skipped(skips);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

void verify_answers_are_read_while_images_go_out() {
  InterleavingEnrichService fake;
  ServerFixture server(&fake);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const std::string pixels = kPng + std::string(512U * 1024U, 'p');
  constexpr int kPictures = 40;
  for (int index = 0; index < kPictures; ++index) {
    add_picture(&document, "bar_chart", false)
        ->mutable_image()
        ->set_uri("data:image/png;base64," + grparse::encode_base64(pixels.data(), pixels.size()));
  }
  const auto started = std::chrono::steady_clock::now();
  const grparse::ChartDerenderReport report = grparse::derender_charts(
      server.channel(), options_for(server.target(), std::chrono::milliseconds(20000)), &document);
  require(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(10000),
          "the leg finishes long before its deadline");
  require(report.candidates == kPictures && report.skipped == kPictures,
          "every image was answered: " + std::to_string(report.skipped));
  for (const grparse::Warning& warning : report.warnings) {
    require(!warning.message.contains("DEADLINE_EXCEEDED"),
            "the leg did not stall: " + warning.message.substr(0, 200));
  }
}

void verify_unreachable_peer_is_a_warning() {
  docv1::Document document = sample_document();
  const std::string before = document.SerializeAsString();
  // Port 1 refuses; wait_for_ready is off so the call fails fast.
  auto channel = grpc::CreateChannel("127.0.0.1:1", grpc::InsecureChannelCredentials());
  const auto started = std::chrono::steady_clock::now();
  const grparse::ChartDerenderReport report = grparse::derender_charts(
      channel, options_for("127.0.0.1:1", std::chrono::milliseconds(2000)), &document);
  require(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(2500),
          "an unreachable peer does not hold the parse past the leg's timeout");
  require(report.derendered == 0 && report.skipped == 1 && !report.warnings.empty(),
          "the failure is one skipped candidate and a warning");
  require(document.SerializeAsString() == before, "the document is untouched");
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

grparse::ChartExtractionPreset all_outputs_preset() {
  grparse::ChartExtractionPreset preset;
  preset.id = "charts";
  preset.model = "chart-vlm";
  preset.vlm_endpoint = "http://charts.test:9000";
  preset.chart2summary = true;
  preset.chart2code = true;
  preset.use_natural_language_prompts = true;
  return preset;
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

// Reads the request to its end, then answers with the same events whatever
// was asked: the stream a test wants the client to reconcile.
class ScriptedEnrichService final : public enrichv1::EnrichService::Service {
 public:
  explicit ScriptedEnrichService(std::vector<enrichv1::EnrichDocumentResponse> events)
      : events_(std::move(events)) {}

  grpc::Status EnrichDocument(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<enrichv1::EnrichDocumentResponse, enrichv1::EnrichDocumentRequest>*
          stream) override {
    enrichv1::EnrichDocumentRequest request;
    while (stream->Read(&request)) {
    }
    for (const enrichv1::EnrichDocumentResponse& event : events_) stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  const std::vector<enrichv1::EnrichDocumentResponse> events_;
};

enrichv1::EnrichDocumentResponse started_event(uint32_t descriptions, uint32_t code,
                                               uint32_t formulas) {
  enrichv1::EnrichDocumentResponse event;
  event.mutable_started()->set_picture_descriptions(descriptions);
  event.mutable_started()->set_code_enrichments(code);
  event.mutable_started()->set_formula_enrichments(formulas);
  return event;
}

enum class Job { kDescription, kCode, kFormula };

enrichv1::EnrichDocumentResponse annotation_event(Job job, const std::string& self_ref,
                                                  const std::string& text) {
  enrichv1::EnrichDocumentResponse event;
  enrichv1::ItemAnnotation* annotation = event.mutable_annotation();
  annotation->set_self_ref(self_ref);
  annotation->set_model("scripted-vlm");
  switch (job) {
    case Job::kDescription: annotation->mutable_description()->set_text(text); break;
    case Job::kCode: annotation->mutable_code()->set_text(text); break;
    case Job::kFormula: annotation->mutable_formula()->set_text(text); break;
  }
  return event;
}

enrichv1::EnrichDocumentResponse skipped_event(const std::string& self_ref) {
  enrichv1::EnrichDocumentResponse event;
  event.mutable_skipped()->set_self_ref(self_ref);
  event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_VLM_ERROR);
  event.mutable_skipped()->set_detail("endpoint answered 503");
  return event;
}

enrichv1::EnrichDocumentResponse complete_event(uint32_t succeeded, uint32_t skipped,
                                                uint32_t failed) {
  enrichv1::EnrichDocumentResponse event;
  event.mutable_complete()->set_succeeded(succeeded);
  event.mutable_complete()->set_skipped(skipped);
  event.mutable_complete()->set_failed(failed);
  return event;
}

// sample_document plus a code item at #/texts/0 and a formula at #/texts/1.
docv1::Document document_with_code_and_formula() {
  docv1::Document document = sample_document();
  auto* code = document.add_texts()->mutable_code();
  code->set_self_ref("#/texts/0");
  code->set_text("x");
  auto* formula = document.add_texts()->mutable_formula();
  formula->mutable_base()->set_self_ref("#/texts/1");
  formula->mutable_base()->set_text("y");
  return document;
}

// The leg with every job but chart extraction on, against `events`.
grparse::ChartDerenderReport enrich_against(std::vector<enrichv1::EnrichDocumentResponse> events,
                                            docv1::Document* document) {
  ScriptedEnrichService fake(std::move(events));
  ServerFixture server(&fake);
  grparse::ChartDerenderOptions options = options_for(server.target());
  options.do_chart_extraction = false;
  options.do_picture_description = true;
  options.do_code_enrichment = true;
  options.do_formula_enrichment = true;
  return grparse::derender_charts(server.channel(), options, document);
}

std::vector<grparse::Warning> warnings_coded(const grparse::ChartDerenderReport& report,
                                             docv1::WarningCode code) {
  std::vector<grparse::Warning> found;
  for (const grparse::Warning& warning : report.warnings) {
    if (warning.code == code) found.push_back(warning);
  }
  return found;
}

std::string all_messages(const grparse::ChartDerenderReport& report) {
  std::string text;
  for (const grparse::Warning& warning : report.warnings) text += "\n  " + warning.message;
  return text.empty() ? " (no warnings)" : text;
}

// An annotation the document cannot take (a reference it does not hold, an
// item of another kind) is not in the document afterwards, and the caller is
// told which item, typed, for the description, code and formula jobs alike.
void verify_unapplied_annotations_are_typed_warnings() {
  docv1::Document document = document_with_code_and_formula();
  const grparse::ChartDerenderReport report = enrich_against(
      {started_event(2, 2, 2),
       annotation_event(Job::kDescription, "#/pictures/1", "A photograph."),
       annotation_event(Job::kDescription, "#/pictures/9", "No such picture."),
       annotation_event(Job::kCode, "#/texts/0", "int x;"),
       annotation_event(Job::kCode, "#/texts/1", "that item is a formula"),
       annotation_event(Job::kFormula, "#/texts/1", "a+b"),
       annotation_event(Job::kFormula, "#/texts/5", "no such item"),
       complete_event(6, 0, 0)},
      &document);
  require(report.pictures_described == 1 && report.codes_enriched == 1 &&
              report.formulas_enriched == 1,
          "the annotations that fit are applied");
  require(document.pictures(1).meta().description().text() == "A photograph." &&
              document.texts(0).code().text() == "int x;" &&
              document.texts(1).formula().base().text() == "a+b",
          "and are in the document");
  const std::vector<grparse::Warning> unapplied =
      warnings_coded(report, docv1::WARNING_CODE_ENRICHMENT_NOT_APPLIED);
  require(unapplied.size() == 3 && unapplied[0].item_ref == "#/pictures/9" &&
              unapplied[1].item_ref == "#/texts/1" && unapplied[2].item_ref == "#/texts/5",
          "each unapplied annotation is one ENRICHMENT_NOT_APPLIED warning on its item:" +
              all_messages(report));
  require_equal(report.warnings.size(), size_t{3},
                "a stream whose counts add up raises nothing else");
  require_equal(report.annotations_received, 6, "every annotation on the stream is counted");
  require_equal(report.annotations_not_applied, 3,
                "the annotations that could not be applied are counted");
}

// EnrichStarted.unmatched_images: crops this side sent whose self_ref named
// no item in the peer's reading of the document, so their bytes reached
// nothing. The two sides disagree about the document, and the caller is
// told how many crops that cost, typed.
void verify_crops_the_peer_could_not_place_are_reported() {
  docv1::Document document = document_with_code_and_formula();
  enrichv1::EnrichDocumentResponse started = started_event(0, 1, 0);
  started.mutable_started()->set_unmatched_images(2);
  enrichv1::EnrichDocumentResponse code = annotation_event(Job::kCode, "#/texts/0", "int x;");
  code.mutable_annotation()->set_input(enrichv1::ANNOTATION_INPUT_IMAGE);
  const grparse::ChartDerenderReport report =
      enrich_against({started, code, complete_event(1, 0, 0)}, &document);
  require_equal(report.codes_enriched, 1, "the annotation that arrived is applied");
  const std::vector<grparse::Warning> mismatched =
      warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH);
  require(mismatched.size() == 1 && report.warnings.size() == 1,
          "crops the peer could not place are one COLLECTOR_COUNT_MISMATCH warning:" +
              all_messages(report));
  require(mismatched[0].count == std::optional<uint64_t>(2) &&
              mismatched[0].message.contains("crop"),
          "it states how many crops it stands for:" + all_messages(report));
}

// ItemAnnotation.input: a code or formula annotation marked TEXT_ONLY was
// written from the item's existing text, with no image of the item. It is a
// rewrite, not a reading of the page, and it replaces the item's text, so
// the caller is told on the item, typed. An annotation read from the image,
// or from a peer that does not say, raises nothing.
void verify_a_text_only_rewrite_is_said_on_the_item() {
  docv1::Document document = document_with_code_and_formula();
  enrichv1::EnrichDocumentResponse code = annotation_event(Job::kCode, "#/texts/0", "int x;");
  code.mutable_annotation()->set_input(enrichv1::ANNOTATION_INPUT_TEXT_ONLY);
  enrichv1::EnrichDocumentResponse formula = annotation_event(Job::kFormula, "#/texts/1", "a+b");
  formula.mutable_annotation()->set_input(enrichv1::ANNOTATION_INPUT_IMAGE);
  const grparse::ChartDerenderReport report =
      enrich_against({started_event(0, 1, 1), code, formula, complete_event(2, 0, 0)}, &document);
  require(report.codes_enriched == 1 && report.formulas_enriched == 1 &&
              document.texts(0).code().text() == "int x;" &&
              document.texts(1).formula().base().text() == "a+b",
          "both annotations are applied");
  const std::vector<grparse::Warning> text_only =
      warnings_coded(report, docv1::WARNING_CODE_ENRICHMENT_CROP_MISSING);
  require(text_only.size() == 1 && report.warnings.size() == 1,
          "the text-only rewrite is one ENRICHMENT_CROP_MISSING warning, and the item read "
          "from its image raises none:" + all_messages(report));
  require(text_only[0].item_ref == "#/texts/0" && text_only[0].message.contains("text alone"),
          "it is on the rewritten item and says what the model was given:" +
              all_messages(report));
}

// The trailer and the selection counts are read and held against what
// arrived: an item the peer says failed, a count the events do not bear
// out, and a stream that ends without its trailer each reach the caller
// typed, and the trailer's numbers are on the report.
void verify_the_trailer_is_reconciled_with_the_events() {
  {
    // Two descriptions selected, one answered, one failed at the peer.
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(2, 0, 0),
         annotation_event(Job::kDescription, "#/pictures/1", "A photograph."),
         complete_event(1, 0, 1)},
        &document);
    require(report.trailer_seen && report.trailer_succeeded == 1 && report.items_failed == 1,
            "the trailer's counts are on the report");
    const std::vector<grparse::Warning> mismatched =
        warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH);
    require(mismatched.size() == 2 && report.warnings.size() == 2,
            "a failed item is reported from the trailer and from the selection it leaves "
            "unanswered:" + all_messages(report));
    require(mismatched[0].count == std::optional<uint64_t>(1) &&
                mismatched[0].message.contains("failed") &&
                mismatched[1].count == std::optional<uint64_t>(1) &&
                mismatched[1].message.contains("picture description"),
            "each states how many items it stands for:" + all_messages(report));
  }
  {
    // A trailer that claims more than the stream carried.
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(1, 0, 0),
         annotation_event(Job::kDescription, "#/pictures/1", "A photograph."),
         complete_event(3, 2, 0)},
        &document);
    const std::vector<grparse::Warning> mismatched =
        warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH);
    require(mismatched.size() == 2 && report.warnings.size() == 2 &&
                mismatched[0].message.contains("3 annotation") &&
                mismatched[1].message.contains("2 skip"),
            "annotations and skips the trailer counts but the stream never carried are "
            "each a count mismatch:" + all_messages(report));
  }
  {
    // No trailer at all behind an OK status.
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(1, 0, 0),
         annotation_event(Job::kDescription, "#/pictures/1", "A photograph.")},
        &document);
    require(!report.trailer_seen &&
                warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_STREAM_INCOMPLETE).size() ==
                    1 &&
                report.warnings.size() == 1,
            "a stream that ends without EnrichComplete is reported as incomplete:" +
                all_messages(report));
  }
  {
    // Every selected item answered, by an annotation or a skip, and a
    // trailer that agrees: only the peer's own skip is passed on.
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(1, 1, 1),
         annotation_event(Job::kDescription, "#/pictures/1", "A photograph."),
         skipped_event("#/texts/0"), skipped_event("#/texts/1"), complete_event(1, 2, 0)},
        &document);
    require(report.skips_received == 2 && report.warnings.size() == 2 &&
                warnings_coded(report, docv1::WARNING_CODE_UNSPECIFIED).size() == 2,
            "a stream whose counts add up raises no warning of its own:" +
                all_messages(report));
  }
}

// grpc-enrich counts an item that failed outside the VLM call in the
// trailer's `failed` only, and also names it in a skip event with
// SKIP_REASON_INTERNAL_ERROR. That stream adds up: the failure is reported
// once, the skip is not a count the trailer contradicts, and the item was
// answered. A reason newer than the vendored contract arrives as a bare
// number and is passed on as one.
void verify_a_failed_item_named_by_a_skip_is_one_failure() {
  enrichv1::EnrichDocumentResponse internal_error = skipped_event("#/pictures/0");
  internal_error.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_INTERNAL_ERROR);
  internal_error.mutable_skipped()->set_detail(
      "unexpected failure enriching this item: IllegalStateException");
  {
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(2, 0, 0),
         annotation_event(Job::kDescription, "#/pictures/1", "A photograph."), internal_error,
         complete_event(1, 0, 1)},
        &document);
    const std::vector<grparse::Warning> mismatched =
        warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH);
    require(mismatched.size() == 1 && mismatched[0].message.contains("failed") &&
                mismatched[0].count == std::optional<uint64_t>(1),
            "a failed item the peer also names in a skip is one count mismatch, the "
            "failure:" + all_messages(report));
    require(report.skips_received == 1 && report.items_failed == 1 &&
                report.warnings.size() == 2 &&
                warnings_coded(report, docv1::WARNING_CODE_UNSPECIFIED).size() == 1,
            "beside it only the peer's own skip is passed on:" + all_messages(report));
    require(report.warnings[0].message.contains("#/pictures/0") &&
                report.warnings[0].message.contains("SKIP_REASON_INTERNAL_ERROR") &&
                report.warnings[0].message.contains("IllegalStateException"),
            "the peer's skip is passed on with its reason and detail: " +
                report.warnings[0].message);
  }
  {
    // A reason this build's contract has no name for.
    enrichv1::EnrichDocumentResponse newer = skipped_event("#/pictures/0");
    newer.mutable_skipped()->set_reason(static_cast<enrichv1::SkipReason>(99));
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(1, 0, 0), newer, complete_event(0, 1, 0)}, &document);
    require(report.warnings.size() == 1 &&
                report.warnings[0].message.contains("skip reason 99"),
            "a skip reason this build has no name for is passed on by its number:" +
                all_messages(report));
  }
  {
    // More skip events than the trailer's skipped and failed can account for.
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(2, 0, 0), internal_error, skipped_event("#/pictures/1"),
         complete_event(0, 0, 1)},
        &document);
    const std::vector<grparse::Warning> mismatched =
        warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH);
    require(mismatched.size() == 2 && mismatched[0].message.contains("skip") &&
                mismatched[1].message.contains("failed"),
            "skip events neither trailer count explains are still a mismatch:" +
                all_messages(report));
  }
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

}  // namespace

int main() {
  // The data log on, so the header-value check covers its lines too.
  setenv("GRPARSE_DATA_LOG", "on", 1);
  return grparse_test::run_test_main("chart-derender-test", "all checks passed", {
      verify_candidates_need_a_chart_verdict_pixels_and_no_typed_table,
      verify_fold_attributes_the_table_to_the_model,
      verify_fold_picture_description_and_code,
      verify_leg_dials_folds_and_counts,
      verify_picture_description_engine_fields_reach_enrich,
      verify_picture_description_class_filters,
      verify_cancel_hook_ends_the_leg,
      verify_answers_are_read_while_images_go_out,
      verify_skip_events_and_empty_tables_count_as_skipped,
      verify_deadline_bounds_the_leg_and_is_an_error,
      verify_an_item_the_peer_timed_out_is_an_error,
      verify_the_first_item_timeout_ends_the_leg,
      verify_unreachable_peer_is_a_warning,
      verify_duplicate_tables_fold_once_and_never_go_negative,
      verify_fold_lands_on_a_picture_without_self_ref,
      verify_off_by_default_dials_nothing,
      verify_chart_outputs_reach_enrich_and_fold_into_meta,
      verify_one_failed_output_keeps_the_others,
      verify_summary_and_code_fold_once,
      verify_picture_description_api_call_reaches_enrich,
      verify_code_formula_options_reach_enrich_typed,
      verify_unapplied_annotations_are_typed_warnings,
      verify_crops_the_peer_could_not_place_are_reported,
      verify_a_text_only_rewrite_is_said_on_the_item,
      verify_the_trailer_is_reconciled_with_the_events,
      verify_a_failed_item_named_by_a_skip_is_one_failure,
      verify_undecodable_inline_pixels_are_reported,
      verify_repetition_truncation_folds_typed,
      verify_item_crops_reach_enrich_with_code_formula_jobs,
  });
}
