// ConvertSource on the shared scheduler: its options, their refusals, and
// concurrent and cancelled calls.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "grparse/document_assembly.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "../../src/chunking/token_counter.h"
#include "../../src/render/renderer_base.h"
#include "support/check.h"

namespace streaming_service_test {

void verify_unary_uses_scheduler_and_shared_assembly(TestServer* server) {
  auto client = server->unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, unary_request(), &response);
  require(status.ok(), "unary conversion failed: " + status.error_message());

  const auto& result = response.response().document();
  require(response.response().status() == pipestream::parse::v1::CONVERSION_STATUS_SUCCESS,
          "unary conversion status");
  require(result.doc().schema_name() == "docling_document_v2" &&
              result.doc().version() == "1.10.0",
          "the merged document carries the fleet-wide schema identity");
  require(result.doc().pages_size() == 3 && result.doc().texts_size() == 3,
          "unary page and text counts");
  require(result.doc().texts(0).text().base().self_ref() == "#/texts/0" &&
              result.doc().texts(2).text().base().self_ref() == "#/texts/2",
          "unary stable references");
  require(result.exports().text() == "one\ntwo\nthree", "unary text export");
  require(response.response().timings().count("total") == 1,
          "unary timings carry the wall-clock total");
  require(response.response().profiling().count("total") == 1,
          "unary profiling carries the matching ProfilingItem");
  const auto& profile = response.response().profiling().at("total");
  require(profile.scope() == pipestream::parse::v1::PROFILING_SCOPE_DOCUMENT,
          "profiling total is document-scoped");
  require(profile.count() == 1 && profile.times_size() == 1,
          "profiling total has one sample");
  require(profile.times(0) == response.response().timings().at("total"),
          "profiling sample matches the timings total");
}

void verify_unsupported_options_are_rejected(TestServer* server) {
  auto client = server->unary_stub();
  auto request = unary_request();
  request.mutable_request()->mutable_options()->set_ocr_engine(
      pipestream::parse::v1::OCR_ENGINE_EASYOCR);
  grpc::ClientContext context;
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "unsupported conversion options must be rejected");
  require(status.error_message().contains("ocr_engine") &&
              status.error_message().contains("OCR_ENGINE_EASYOCR"),
          "the rejection must name the unimplemented engine: " + status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->set_ocr_engine(
      pipestream::parse::v1::OCR_ENGINE_TESSERACT_CLI);
  grpc::ClientContext tesseract_cli_context;
  pipestream::parse::v1::ConvertSourceResponse tesseract_cli_response;
  const grpc::Status tesseract_cli_status =
      client->ConvertSource(&tesseract_cli_context, request, &tesseract_cli_response);
  require(tesseract_cli_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "OCR_ENGINE_TESSERACT_CLI must be rejected until hosted");
  require(tesseract_cli_status.error_message().contains("OCR_ENGINE_TESSERACT_CLI"),
          "the rejection must name OCR_ENGINE_TESSERACT_CLI: " +
              tesseract_cli_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->clear_to_formats();
  request.mutable_request()->mutable_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_UNSPECIFIED);
  grpc::ClientContext unspecified_context;
  pipestream::parse::v1::ConvertSourceResponse unspecified_response;
  const grpc::Status unspecified_status =
      client->ConvertSource(&unspecified_context, request, &unspecified_response);
  require(unspecified_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "an unrenderable output format must be rejected");
  require(unspecified_status.error_message().contains("OUTPUT_FORMAT_UNSPECIFIED"),
          "the rejection must name the unrenderable format: " +
              unspecified_status.error_message());
}

void verify_a_calendar_input_is_not_implemented(TestServer* server) {
  auto client = server->unary_stub();
  auto request = unary_request();
  request.mutable_request()->mutable_sources(0)->mutable_file()->set_filename("invite.ics");
  grpc::ClientContext context;
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              status.error_message().contains("INPUT_FORMAT_CALENDAR"),
          "a detected calendar input is refused: " + status.error_message());

  // unary_request names image.png but its bytes are the text "memory", so
  // the sniffed type is text/plain and the detected InputFormat is MD.
  request = unary_request();
  request.mutable_request()->mutable_options()->add_from_formats(
      pipestream::parse::v1::INPUT_FORMAT_IMAGE);
  request.mutable_request()->mutable_options()->add_from_formats(
      pipestream::parse::v1::INPUT_FORMAT_CALENDAR);
  grpc::ClientContext image_only;
  pipestream::parse::v1::ConvertSourceResponse image_only_response;
  const grpc::Status image_only_status =
      client->ConvertSource(&image_only, request, &image_only_response);
  require(image_only_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              image_only_status.error_message().contains("INPUT_FORMAT_MD"),
          "CALENDAR beside IMAGE does not allow the detected markdown bytes: " +
              image_only_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->add_from_formats(
      pipestream::parse::v1::INPUT_FORMAT_MD);
  request.mutable_request()->mutable_options()->add_from_formats(
      pipestream::parse::v1::INPUT_FORMAT_CALENDAR);
  grpc::ClientContext allowed;
  pipestream::parse::v1::ConvertSourceResponse allowed_response;
  const grpc::Status allowed_status =
      client->ConvertSource(&allowed, request, &allowed_response);
  require(allowed_status.ok(),
          "from_formats may name CALENDAR beside the detected format: " +
              allowed_status.error_message());
}

// The docling-serve parity options: the export and heading tunings are
// accepted, a STANDARD pipeline is the default path, and the response carries
// the CV leg's confidence report. Pipelines gRParse has no models for are
// rejected by name; NATIVE on raster input, which has no text layer to take
// as it is, is a precondition failure rather than a modelled document under
// a model-free label; and disagreeing heading switches are rejected.
// A request-named model endpoint is a peer calling an address the caller
// chose, so it is refused until the operator opts in; the refusal names
// the variable that would allow it.
void verify_remote_services_are_opt_in() {
  TestServer server;
  auto client = server.unary_stub();
  const auto refused = [&client](const pipestream::parse::v1::ConvertSourceRequest& request,
                                 const std::string& field) {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
                status.error_message().contains(field) &&
                status.error_message().contains("GRPARSE_ENABLE_REMOTE_SERVICES"),
            field + " must be refused while remote services are off: " +
                status.error_message());
  };
  auto request = unary_request();
  request.mutable_request()->mutable_options()->mutable_picture_description_api()->set_url(
      "http://169.254.169.254/latest/meta-data");
  refused(request, "picture_description_api.url");
  request = unary_request();
  request.mutable_request()->mutable_options()->mutable_vlm_pipeline_model_api()->set_url(
      "http://internal.example:8080/v1");
  refused(request, "vlm_pipeline_model_api.url");
}

void verify_parity_options_and_confidence(TestServer* server) {
  auto client = server->unary_stub();
  auto request = unary_request();
  auto* options = request.mutable_request()->mutable_options();
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_MARKDOWN);
  options->set_pipeline(pipestream::parse::v1::PROCESSING_PIPELINE_STANDARD);
  options->set_include_page_images(false);
  options->set_md_page_break_placeholder("<!-- page -->");
  options->set_md_compact_tables(true);
  options->set_do_pdf_heading_hierarchy(true);
  options->mutable_pdf_heading_hierarchy_options()->set_max_level(3);
  options->set_ocr_engine(pipestream::parse::v1::OCR_ENGINE_RAPIDOCR);
  // This server's scheduler runs no layout, table-structure or figure
  // model, so the two pass switches are populated with the value it can
  // honour. true is turned down here, and accepted where the passes run:
  // verify_an_explicit_request_for_a_disabled_pass_is_rejected and
  // verify_a_disabled_model_pass_is_warned_once_per_document.
  options->set_do_table_structure(false);
  options->set_table_mode(pipestream::parse::v1::TABLE_FORMER_MODE_ACCURATE);
  options->set_do_picture_classification(false);
  options->add_ocr_lang("en");
  options->set_pdf_backend(pipestream::parse::v1::PDF_BACKEND_DOCLING_PARSE);
  options->set_table_cell_matching(true);
  options->set_abort_on_error(false);
  options->set_do_chart_extraction(false);
  options->set_do_picture_description(false);
  options->set_do_code_enrichment(false);
  options->set_do_formula_enrichment(false);
  options->mutable_picture_description_api()->set_url("http://vlm.test:8085");
  options->mutable_picture_description_api()->set_concurrency(2);
  options->mutable_picture_description_api()->set_timeout(3.0);
  options->set_vlm_pipeline_model(pipestream::parse::v1::VLM_MODEL_TYPE_GRANITEDOCLING);
  options->set_ocr_preset("rapidocr");
  // empty ScalarValue map is a no-op; presence of keys is accepted below
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.ok(), "the parity options must be accepted: " + status.error_message());
  const auto& converted = response.response();
  const auto& document = converted.document();
  require(document.doc().pages_size() == 3, "the options do not change the parse itself");
  require(converted.has_confidence(), "a CV conversion reports its confidence");
  const auto& confidence = converted.confidence();
  require(confidence.has_ocr_score() && std::abs(confidence.ocr_score() - 0.95) < 1e-6,
          "the OCR axis is the mean of the recognizer's line scores");
  require(!confidence.has_layout_score() && !confidence.has_table_score(),
          "axes no model measured stay unset rather than reading as zero");
  require(confidence.has_mean_score() && confidence.has_low_score(),
          "the document-level scores are stated");
  require(confidence.mean_grade() == pipestream::parse::v1::QUALITY_GRADE_EXCELLENT &&
              confidence.low_grade() == pipestream::parse::v1::QUALITY_GRADE_EXCELLENT,
          "0.95 grades as excellent on both aggregates");
  require(confidence.pages_size() == 3, "one ConfidenceScores.pages entry per page");
  for (int page_no = 1; page_no <= 3; ++page_no) {
    require(confidence.pages().contains(page_no), "pages are keyed by 1-based page number");
    const auto& page = confidence.pages().at(page_no);
    require(page.has_ocr_score() && std::abs(page.ocr_score() - 0.95) < 1e-6,
            "each page carries its own OCR axis");
    require(!page.has_layout_score() && !page.has_table_score(), "unmeasured page axes stay unset");
    require(page.mean_grade() == pipestream::parse::v1::QUALITY_GRADE_EXCELLENT &&
                page.low_grade() == pipestream::parse::v1::QUALITY_GRADE_EXCELLENT,
            "each page is graded");
    require(page.pages_size() == 0, "page entries are flat");
  }
  require(document.exports().has_md(), "markdown was requested");

  request = unary_request();
  (*request.mutable_request()->mutable_options()->mutable_ocr_custom_config())["lang"]
      .set_string_value("en");
  grpc::ClientContext lang_custom;
  pipestream::parse::v1::ConvertSourceResponse lang_response;
  const grpc::Status lang_status =
      client->ConvertSource(&lang_custom, request, &lang_response);
  require(lang_status.ok(), "an ocr_custom_config.lang the models read must be accepted: " +
                                lang_status.error_message());

  // No OCR engine reads the rest of the map: any other key is turned down by
  // name rather than ignored.
  request = unary_request();
  (*request.mutable_request()->mutable_options()->mutable_ocr_custom_config())["bitmap_area_threshold"]
      .set_double_value(0.05);
  grpc::ClientContext scalar_maps;
  pipestream::parse::v1::ConvertSourceResponse scalar_response;
  const grpc::Status scalar_status =
      client->ConvertSource(&scalar_maps, request, &scalar_response);
  require(scalar_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              scalar_status.error_message().contains("ocr_custom_config.bitmap_area_threshold"),
          "an unread ocr_custom_config key must be rejected by name: " +
              scalar_status.error_message());

  // The maps no leg reads are turned down by name rather than ignored.
  for (const char* unread : {"table_structure_custom_config", "layout_custom_config"}) {
    request = unary_request();
    auto* unread_options = request.mutable_request()->mutable_options();
    auto& map = std::string(unread) == "layout_custom_config"
                    ? *unread_options->mutable_layout_custom_config()
                    : *unread_options->mutable_table_structure_custom_config();
    map["mode"].set_string_value("accurate");
    grpc::ClientContext unread_context;
    pipestream::parse::v1::ConvertSourceResponse unread_response;
    const grpc::Status unread_status =
        client->ConvertSource(&unread_context, request, &unread_response);
    require(unread_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                unread_status.error_message().contains(unread),
            std::string(unread) + " must be rejected by name: " + unread_status.error_message());
  }

  request = unary_request();
  auto* vlm_custom =
      request.mutable_request()->mutable_options()->mutable_vlm_pipeline_custom_config();
  vlm_custom->mutable_engine_options()->set_engine_type(
      pipestream::parse::v1::VLM_ENGINE_TYPE_TRANSFORMERS);
  vlm_custom->mutable_model_spec()->set_name("granite");
  vlm_custom->mutable_model_spec()->set_default_repo_id("ibm-granite/granite-vision");
  grpc::ClientContext typed_vlm;
  pipestream::parse::v1::ConvertSourceResponse typed_vlm_response;
  const grpc::Status typed_vlm_status =
      client->ConvertSource(&typed_vlm, request, &typed_vlm_response);
  require(typed_vlm_status.ok(),
          "typed vlm_pipeline_custom_config must be accepted: " +
              typed_vlm_status.error_message());

  request = unary_request();
  auto* local = request.mutable_request()->mutable_options()->mutable_picture_description_local();
  local->set_repo_id("ibm-granite/granite-vision");
  local->add_classification_allow(pipestream::parse::v1::PICTURE_CLASSIFICATION_LABEL_PHOTOGRAPH);
  local->set_classification_min_confidence(0.5);
  grpc::ClientContext class_filter;
  pipestream::parse::v1::ConvertSourceResponse class_response;
  const grpc::Status class_status =
      client->ConvertSource(&class_filter, request, &class_response);
  require(class_status.ok(),
          "picture_description_local class filters must be accepted: " +
              class_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->set_vlm_pipeline_model(
      pipestream::parse::v1::VLM_MODEL_TYPE_GRANITEDOCLING);
  request.mutable_request()->mutable_options()->set_vlm_pipeline_preset("vlm-default");
  grpc::ClientContext both_vlm;
  pipestream::parse::v1::ConvertSourceResponse both_vlm_response;
  const grpc::Status both_vlm_status =
      client->ConvertSource(&both_vlm, request, &both_vlm_response);
  require(both_vlm_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              both_vlm_status.error_message().contains("mutually exclusive"),
          "VLM selection fields must not both be set: " + both_vlm_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->mutable_picture_description_local()->set_repo_id(
      "ibm-granite/granite-vision");
  request.mutable_request()->mutable_options()->mutable_picture_description_api()->set_url(
      "http://vlm.test:8085");
  grpc::ClientContext both_engines;
  pipestream::parse::v1::ConvertSourceResponse both_response;
  const grpc::Status both_status =
      client->ConvertSource(&both_engines, request, &both_response);
  require(both_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              both_status.error_message().contains("mutually exclusive"),
          "local and api picture description engines must not both be set: " +
              both_status.error_message());

  // The enrich dial forwards the api's headers, typed params and prompt, so
  // a keyed API is accepted; an untyped param is still refused by name.
  request = unary_request();
  auto* api_opts =
      request.mutable_request()->mutable_options()->mutable_picture_description_api();
  api_opts->set_url("http://vlm.test:8085");
  api_opts->set_prompt("describe");
  (*api_opts->mutable_headers())["Authorization"] = "secret";
  (*api_opts->mutable_params())["model"].set_string_value("granite-vision");
  grpc::ClientContext keyed_context;
  pipestream::parse::v1::ConvertSourceResponse keyed_response;
  const grpc::Status keyed_status =
      client->ConvertSource(&keyed_context, request, &keyed_response);
  require(keyed_status.ok(), "picture_description_api headers, params and prompt must be "
                             "accepted: " + keyed_status.error_message());
  request = unary_request();
  api_opts = request.mutable_request()->mutable_options()->mutable_picture_description_api();
  api_opts->set_url("http://vlm.test:8085");
  (*api_opts->mutable_params())["frequency_penalty"].set_double_value(0.5);
  grpc::ClientContext params_context;
  pipestream::parse::v1::ConvertSourceResponse params_response;
  const grpc::Status params_status =
      client->ConvertSource(&params_context, request, &params_response);
  require(params_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              params_status.error_message().contains(
                  "picture_description_api.params.frequency_penalty"),
          "an untyped picture_description_api param must be rejected by name: " +
              params_status.error_message());

  request = unary_request();
  auto* local_opts =
      request.mutable_request()->mutable_options()->mutable_picture_description_local();
  local_opts->set_repo_id("ibm-granite/granite-vision");
  local_opts->set_prompt("describe");
  (*local_opts->mutable_generation_config())["max_new_tokens"].set_int_value(64);
  grpc::ClientContext gen_context;
  pipestream::parse::v1::ConvertSourceResponse gen_response;
  const grpc::Status gen_status = client->ConvertSource(&gen_context, request, &gen_response);
  require(gen_status.ok(),
          "picture_description_local generation_config must be accepted: " +
              gen_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->set_pipeline(
      pipestream::parse::v1::PROCESSING_PIPELINE_VLM);
  grpc::ClientContext vlm_context;
  pipestream::parse::v1::ConvertSourceResponse vlm_response;
  const grpc::Status vlm_status = client->ConvertSource(&vlm_context, request, &vlm_response);
  require(vlm_status.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
              vlm_status.error_message().contains("GRPARSE_VLM_CONVERT_TARGET"),
          "VLM without a convert peer is rejected by name: " + vlm_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->add_collectors(
      pipestream::parse::v1::COLLECTOR_VLM);
  grpc::ClientContext vlm_collector_context;
  pipestream::parse::v1::ConvertSourceResponse vlm_collector_response;
  const grpc::Status vlm_collector_status =
      client->ConvertSource(&vlm_collector_context, request, &vlm_collector_response);
  require(vlm_collector_status.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
              vlm_collector_status.error_message().contains("GRPARSE_VLM_CONVERT_TARGET"),
          "COLLECTOR_VLM without a convert peer is rejected by name: " +
              vlm_collector_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->add_collectors(
      pipestream::parse::v1::COLLECTOR_VLM);
  request.mutable_request()->mutable_options()->add_collectors(
      pipestream::parse::v1::COLLECTOR_PDF);
  grpc::ClientContext mixed_vlm;
  pipestream::parse::v1::ConvertSourceResponse mixed_vlm_response;
  const grpc::Status mixed_vlm_status =
      client->ConvertSource(&mixed_vlm, request, &mixed_vlm_response);
  require(mixed_vlm_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              mixed_vlm_status.error_message().contains("COLLECTOR_VLM"),
          "COLLECTOR_VLM mixed with other collectors is rejected: " +
              mixed_vlm_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->clear_to_formats();
  request.mutable_request()->mutable_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_CHUNKS);
  request.mutable_request()->mutable_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_TEXT);
  request.mutable_request()->mutable_options()->mutable_hierarchical_chunking()->set_include_raw_text(
      true);
  grpc::ClientContext chunks_context;
  pipestream::parse::v1::ConvertSourceResponse chunks_response;
  const grpc::Status chunks_status =
      client->ConvertSource(&chunks_context, request, &chunks_response);
  require(chunks_status.ok(),
          "OUTPUT_FORMAT_CHUNKS with hierarchical_chunking must succeed: " +
              chunks_status.error_message());
  require(chunks_response.response().chunks_size() > 0,
          "ConvertSource must populate chunks when OUTPUT_FORMAT_CHUNKS is set");
  const auto& offsets = chunks_response.response().text_offsets();
  require(!offsets.empty() &&
              offsets.size() == chunks_response.response().document().doc().texts_size(),
          "ConvertSource returns one offset row per text item");
  // The rows index the real plain-text export, not a copy of its rules:
  // each one slices its own item's text out of exports.text.
  const auto& exported_document = chunks_response.response().document();
  const auto exported = grparse::chunking::decode_utf8(exported_document.exports().text());
  std::uint64_t previous_end = 0;
  for (const auto& row : offsets) {
    require(row.utf_start() >= previous_end && row.utf_end() >= row.utf_start(),
            "offset rows run in stream order");
    const int index = std::stoi(row.self_ref().substr(std::string_view("#/texts/").size()));
    const auto* base = grparse::render::text_base(exported_document.doc().texts(index));
    require(base != nullptr && row.utf_end() <= exported.size() &&
                grparse::chunking::encode_utf8(exported.data() + row.utf_start(),
                                               exported.data() + row.utf_end()) ==
                    base->text(),
            "each offset row slices its item's text out of exports.text");
    require(row.source() == pipestream::parse::v1::TEXT_SOURCE_OCR,
            "the CV path's rows keep how their text was read");
    previous_end = row.utf_end();
  }

  request = unary_request();
  request.mutable_request()->mutable_options()->clear_to_formats();
  request.mutable_request()->mutable_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_DCLX);
  grpc::ClientContext dclx_context;
  pipestream::parse::v1::ConvertSourceResponse dclx_response;
  const grpc::Status dclx_status =
      client->ConvertSource(&dclx_context, request, &dclx_response);
  require(dclx_status.ok(),
          "OUTPUT_FORMAT_DCLX must succeed: " + dclx_status.error_message());
  require(dclx_response.response().document().has_exports() &&
              dclx_response.response().document().exports().has_dclx(),
          "ConvertSource must populate exports.dclx when OUTPUT_FORMAT_DCLX is set");
  {
    const auto& archive = dclx_response.response().document().exports().dclx();
    require(archive.size() >= 4 && archive[0] == 'P' && archive[1] == 'K',
            "exports.dclx must be a ZIP archive");
  }

  request = unary_request();
  request.mutable_request()->mutable_options()->set_chunking_preset("hierarchical");
  grpc::ClientContext preset_without_chunks;
  pipestream::parse::v1::ConvertSourceResponse preset_response;
  const grpc::Status preset_status =
      client->ConvertSource(&preset_without_chunks, request, &preset_response);
  require(preset_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              preset_status.error_message().contains("OUTPUT_FORMAT_CHUNKS"),
          "chunking_preset without CHUNKS format is rejected: " +
              preset_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->set_pipeline(
      pipestream::parse::v1::PROCESSING_PIPELINE_NATIVE);
  grpc::ClientContext native_context;
  pipestream::parse::v1::ConvertSourceResponse native_response;
  const grpc::Status native_status =
      client->ConvertSource(&native_context, request, &native_response);
  require(native_status.error_code() == grpc::StatusCode::FAILED_PRECONDITION,
          "NATIVE on raster input cannot be honoured: " + native_status.error_message());

  request = unary_request();
  request.mutable_request()->mutable_options()->set_do_pdf_heading_hierarchy(false);
  request.mutable_request()
      ->mutable_options()
      ->mutable_pdf_heading_hierarchy_options()
      ->set_enabled(true);
  grpc::ClientContext heading_context;
  pipestream::parse::v1::ConvertSourceResponse heading_response;
  const grpc::Status heading_status =
      client->ConvertSource(&heading_context, request, &heading_response);
  require(heading_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              heading_status.error_message().contains("disagree"),
          "contradictory heading switches are rejected: " + heading_status.error_message());
}

// The recognition options are accepted, validated by name, and steer the CV
// leg: do_ocr false yields no text from pages without an embedded layer, and
// render_scale resolves to the DPI the source factory sees.
void verify_recognition_options_steer_the_cv_leg(TestServer* server) {
  auto client = server->unary_stub();

  // do_ocr true and force_ocr true are the recognizing modes; on a source
  // with no embedded layer both convert every page through the recognizer.
  for (const bool force : {false, true}) {
    auto request = unary_request();
    if (force) {
      request.mutable_request()->mutable_options()->set_force_ocr(true);
    } else {
      request.mutable_request()->mutable_options()->set_do_ocr(true);
    }
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.ok(), "a recognizing mode must be accepted: " + status.error_message());
    require(response.response().document().exports().text() == "one\ntwo\nthree",
            "a recognizing mode must deliver recognized text");
  }

  // do_ocr false reads only the embedded layer; these pages have none, so
  // the parse succeeds with pages and no text.
  {
    const int calls_before = server->recognizer_calls();
    auto request = unary_request();
    request.mutable_request()->mutable_options()->set_do_ocr(false);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.ok(), "do_ocr false must be accepted: " + status.error_message());
    require(server->recognizer_calls() == calls_before,
            "do_ocr false must not invoke the recognizer");
    const auto& document = response.response().document().doc();
    require(document.pages_size() == 3 && document.texts_size() == 0,
            "pages without an embedded layer must yield no text under do_ocr false");
    require(response.response().document().exports().text().empty(),
            "the do_ocr false text export must be empty");
  }

  // render_scale is multiples of 72 DPI; 2.0 reaches the source factory as
  // 144, unset keeps the 200 DPI default.
  {
    auto request = unary_request();
    request.mutable_request()->mutable_options()->set_render_scale(2.0);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.ok(), "render_scale 2.0 must be accepted: " + status.error_message());
    require(server->last_render_dpi() == 144.0,
            "render_scale must resolve to multiples of 72 DPI");

    grpc::ClientContext default_context;
    default_context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse default_response;
    const grpc::Status default_status =
        client->ConvertSource(&default_context, unary_request(), &default_response);
    require(default_status.ok(), "default-scale conversion failed");
    require(server->last_render_dpi() == 200.0,
            "an unset render_scale must keep the 200 DPI default");
  }

  // Out-of-range scales and the contradictory mode pair are rejected by name.
  for (const double scale : {0.5, 9.0}) {
    auto request = unary_request();
    request.mutable_request()->mutable_options()->set_render_scale(scale);
    grpc::ClientContext context;
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            "render_scale outside [1.0, 8.0] must be rejected");
    require(status.error_message().contains("render_scale"),
            "the rejection must name render_scale: " + status.error_message());
  }
  {
    auto request = unary_request();
    request.mutable_request()->mutable_options()->set_do_ocr(false);
    request.mutable_request()->mutable_options()->set_force_ocr(true);
    grpc::ClientContext context;
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            "do_ocr false with force_ocr true must be rejected");
    require(status.error_message().contains("do_ocr") &&
                status.error_message().contains("force_ocr"),
            "the rejection must name both options: " + status.error_message());
  }
}

void verify_unary_digital_path_bypasses_ocr() {
  TestServer server(0ms, true);
  auto client = server.unary_stub();
  grpc::ClientContext context;
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, unary_request(), &response);
  require(status.ok(), "digital unary conversion failed: " + status.error_message());
  require(server.recognizer_calls() == 0, "unary conversion bypassed the scheduler digital path");
  require(response.response().document().exports().text() ==
              "native-one\nnative-two\nnative-three",
          "digital unary text export");

  auto stream_client = server.stub();
  grpc::ClientContext stream_context;
  auto stream = stream_client->StreamProcessDocument(&stream_context);
  require(stream->Write(chunk(true)), "digital stream could not write source chunk");
  stream->WritesDone();
  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) events.push_back(event);
  const grpc::Status stream_status = stream->Finish();
  require(stream_status.ok(), "digital stream failed: " + stream_status.error_message());
  require(events.size() == 4 && events.back().has_complete(), "digital stream event count");
  require(server.recognizer_calls() == 0, "digital unary or stream conversion entered RapidOCR");

  const auto& unary_document = response.response().document().doc();
  uint64_t expected_offset = 0;
  for (int page_index = 0; page_index < 3; ++page_index) {
    const auto& streamed_page = events.at(page_index).page();
    require(streamed_page.texts_size() == 1 && streamed_page.text_offsets_size() == 1,
            "digital stream page payload");
    require(same_message(streamed_page.texts(0), unary_document.texts(page_index)),
            "unary and stream core text fidelity differs");
    const auto& offset = streamed_page.text_offsets(0);
    require(offset.utf_start() == expected_offset, "digital stream offset start");
    expected_offset = offset.utf_end() + (page_index == 2 ? 0 : 1);
    require(offset.source() == pipestream::parse::v1::TEXT_SOURCE_DIGITAL_PDF,
            "digital stream source metadata");
  }
  require(expected_offset == grparse::utf8_codepoint_count(
                                 response.response().document().exports().text()),
          "stream offsets do not cover the unary text export");
}

void verify_get_service_info(TestServer* server) {
  auto client = server->unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::GetServiceInfoResponse response;
  const grpc::Status status =
      client->GetServiceInfo(&context, pipestream::parse::v1::GetServiceInfoRequest{}, &response);
  require(status.ok(), "GetServiceInfo failed: " + status.error_message());
  require(response.name() == "gRParse", "GetServiceInfo name");
  // The served version is "grparse-<CMake project version>-<ORT flavor>";
  // both halves reach this test through the same compile definitions the
  // server was built with, so a hand-edited version string cannot drift
  // from the one release bump in CMakeLists.txt.
  const std::string expected_version =
      std::string("grparse-") + GRPARSE_VERSION + "-" + GRPARSE_ORT_PACKAGE_NAME;
  require(response.version() == expected_version,
          "GetServiceInfo version " + response.version() + " != " + expected_version);
  require(response.ui().title() == "gRParse" && response.ui().path() == "/ui/grparse" &&
              !response.ui().description().empty(),
          "GetServiceInfo ui advertisement");
}

namespace {

class SinglePageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  cv::Mat render_page(int) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(1)).clone();
  }
};

// Holds every recognition until `expected` of them are in flight, and records
// the peak overlap. One page per document means the overlap it measures is the
// number of unary calls being parsed at once, not pipeline depth inside one
// document. The wait is bounded so a server that serializes conversions fails
// on the peak instead of hanging the suite.
class RendezvousRecognizer final : public grparse::PageRecognizer {
 public:
  explicit RendezvousRecognizer(int expected) : expected_(expected) {}

  grparse::OcrPage extract_page(const cv::Mat&) override {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      ++in_flight_;
      peak_ = std::max(peak_, in_flight_);
      if (in_flight_ >= expected_) opened_ = true;
      arrived_.notify_all();
      // A latch, not a barrier: once open it stays open, so the threads that
      // leave first cannot push the others back below the threshold.
      arrived_.wait_for(lock, 10s, [this] { return opened_; });
      --in_flight_;
    }
    return {100, 200, {{"page", {{1, 2}, {20, 2}, {20, 12}, {1, 12}}}}};
  }

  int peak() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return peak_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable arrived_;
  const int expected_;
  int in_flight_ = 0;
  int peak_ = 0;
  bool opened_ = false;
};

}  // namespace

// The unary surfaces run on gRPC's callback API, so a parse blocks a
// CallExecutor worker and never the thread that reacted to the call. Four
// conversions issued at once must therefore be parsed at once: under the old
// sync handlers the same proof would need four free sync-server threads, and
// under an inline callback handler it could not hold at all.
void verify_unary_callback_path_admits_concurrent_conversions() {
  constexpr int kCalls = 4;
  grparse::PageScheduler::Options options{
      .document_queue_capacity = 8,
      .render_queue_capacity = 8,
      .inference_queue_capacity = 8,
      .assembly_queue_capacity = 8,
      .render_workers = kCalls,
      .inference_workers = kCalls,
      .assembly_workers = 2,
      .page_window = 4,
  };
  RendezvousRecognizer recognizer(kCalls);
  grparse::PageScheduler scheduler(recognizer, options,
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<SinglePageSource>();
                                   });
  grparse::DocumentParserService service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}),
      {.workers = kCalls, .queue_capacity = 8});
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "concurrency test server failed to start");

  const auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port),
                                           grpc::InsecureChannelCredentials());
  std::vector<std::thread> callers;
  std::vector<grpc::Status> results(kCalls);
  std::vector<std::string> texts(kCalls);
  callers.reserve(kCalls);
  for (int call = 0; call < kCalls; ++call) {
    callers.emplace_back([&, call] {
      auto client = pipestream::parse::v1::ParseService::NewStub(channel);
      grpc::ClientContext context;
      context.set_deadline(std::chrono::system_clock::now() + 30s);
      pipestream::parse::v1::ConvertSourceResponse response;
      results.at(call) = client->ConvertSource(&context, unary_request(), &response);
      texts.at(call) = response.response().document().exports().text();
    });
  }
  for (auto& caller : callers) caller.join();
  for (int call = 0; call < kCalls; ++call) {
    require(results.at(call).ok(),
            "concurrent conversion failed: " + results.at(call).error_message());
    require(texts.at(call) == "page", "concurrent conversion text export");
  }
  require(recognizer.peak() >= kCalls,
          "the callback path must parse conversions concurrently; peak overlap was " +
              std::to_string(recognizer.peak()));
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

// A deadline and a client cancel each end their call cleanly, cancel the
// scheduler work behind it, and leave the service serving: the reactor still
// finishes exactly once, so nothing is left holding the call or the worker.
void verify_unary_cancellation_finishes_without_wedging() {
  TestServer server(400ms);
  auto client = server.unary_stub();

  grpc::ClientContext deadline_context;
  deadline_context.set_deadline(std::chrono::system_clock::now() + 80ms);
  pipestream::parse::v1::ConvertSourceResponse deadline_response;
  const grpc::Status deadline_status =
      client->ConvertSource(&deadline_context, unary_request(), &deadline_response);
  require(deadline_status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED ||
              deadline_status.error_code() == grpc::StatusCode::CANCELLED,
          "an exceeded deadline must end the unary call");

  grpc::ClientContext cancel_context;
  cancel_context.set_deadline(std::chrono::system_clock::now() + 30s);
  std::thread canceller([&cancel_context] {
    std::this_thread::sleep_for(60ms);
    cancel_context.TryCancel();
  });
  pipestream::parse::v1::ConvertSourceResponse cancelled_response;
  const grpc::Status cancelled_status =
      client->ConvertSource(&cancel_context, unary_request(), &cancelled_response);
  canceller.join();
  require(cancelled_status.error_code() == grpc::StatusCode::CANCELLED,
          "a client cancel must end the unary call as CANCELLED");

  for (int attempt = 0; attempt < 200 && server.metrics().pages_cancelled == 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(server.metrics().pages_cancelled > 0,
          "an abandoned unary call must cancel its queued page work");

  grpc::ClientContext survivor_context;
  survivor_context.set_deadline(std::chrono::system_clock::now() + 30s);
  pipestream::parse::v1::ConvertSourceResponse survivor_response;
  const grpc::Status survivor_status =
      client->ConvertSource(&survivor_context, unary_request(), &survivor_response);
  require(survivor_status.ok(),
          "the service must keep serving after a cancelled call: " +
              survivor_status.error_message());
  require(survivor_response.response().document().exports().text() == "one\ntwo\nthree",
          "the call after a cancellation must convert normally");
}

// document_timeout bounds the in-process CV leg too, not only dialed legs.
void verify_document_timeout_bounds_the_cv_leg() {
  TestServer server(500ms);
  auto client = server.unary_stub();
  auto request = unary_request();
  request.mutable_request()->mutable_options()->set_document_timeout(0.1);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
          "document_timeout must stop the CV leg: " + status.error_message());
}

}  // namespace streaming_service_test
