// The options sent to the peer, and what a converted document is normalized
// to: heading levels, stop reasons, no maps.

#include "cases.h"
#include "common.h"

#include <chrono>
#include <initializer_list>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include "grparse/document_parser_service.h"
#include "grparse/page_previews.h"
#include "grparse/vlm_convert.h"
#include "../../src/source_parse.h"
#include "support/check.h"

namespace vlm_convert_test {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

void verify_apply_maps_granite_docling_and_raw_api_url() {
  parsev1::ConvertDocumentOptions convert;
  convert.set_vlm_pipeline_model(parsev1::VLM_MODEL_TYPE_GRANITEDOCLING);
  convert.set_render_scale(2.0);
  convert.set_abort_on_error(true);
  convert.mutable_page_range()->set_start(1);
  convert.mutable_page_range()->set_end(2);
  grparse::VlmConvertOptions options;
  grparse::apply_vlm_convert_options(convert, &options);
  require(options.preset == vlmv1::VLM_PRESET_GRANITE_DOCLING, "granite-docling preset");
  require(options.render_dpi == 144.0, "render_scale 2.0 is 144 DPI");
  require(options.abort_on_error && options.page_range.has_value() &&
              options.page_range->first == 1 && options.page_range->second == 2,
          "abort and page_range copy");

  parsev1::ConvertDocumentOptions api;
  api.mutable_vlm_pipeline_model_api()->set_url("http://vlm.example:8080/v1");
  grparse::VlmConvertOptions api_options;
  grparse::apply_vlm_convert_options(api, &api_options);
  require(api_options.endpoint == "http://vlm.example:8080/v1", "http api url is endpoint");

  parsev1::ConvertDocumentOptions local;
  local.mutable_vlm_pipeline_model_local()->set_repo_id("ibm-granite/granite-vision");
  local.mutable_vlm_pipeline_model_local()->set_scale(1.5);
  grparse::VlmConvertOptions local_options;
  grparse::apply_vlm_convert_options(local, &local_options);
  require(local_options.preset == vlmv1::VLM_PRESET_RAW &&
              local_options.preset_raw == "ibm-granite/granite-vision" &&
              local_options.scale == 1.5,
          "typed local model maps repo_id and scale");
}

// Every docling 2.142.1 ResponseFormat has a member and a name; the five the
// collector maps reach it from local, api, and the custom config's spec, and
// the raw docling name stands in for an unset typed field.
void verify_response_formats_cover_docling_and_reach_the_collector() {
  const std::pair<parsev1::ResponseFormat, const char*> docling[] = {
      {parsev1::RESPONSE_FORMAT_DOCTAGS, "doctags"},
      {parsev1::RESPONSE_FORMAT_DOCLANG, "doclang"},
      {parsev1::RESPONSE_FORMAT_MARKDOWN, "markdown"},
      {parsev1::RESPONSE_FORMAT_DEEPSEEKOCR_MARKDOWN, "deepseekocr_markdown"},
      {parsev1::RESPONSE_FORMAT_UNLIMITED_OCR_MARKDOWN, "unlimited_ocr_markdown"},
      {parsev1::RESPONSE_FORMAT_HTML, "html"},
      {parsev1::RESPONSE_FORMAT_OTSL, "otsl"},
      {parsev1::RESPONSE_FORMAT_PLAINTEXT, "plaintext"},
      {parsev1::RESPONSE_FORMAT_CHANDRA_HTML, "chandra_html"},
      {parsev1::RESPONSE_FORMAT_DOTS_JSON, "dots_json"},
      {parsev1::RESPONSE_FORMAT_NEMOTRON_PARSE_V2, "nemotron_parse_v2"},
      {parsev1::RESPONSE_FORMAT_NEMOTRON_PARSE_V3_5, "nemotron_parse_v3_5"},
      {parsev1::RESPONSE_FORMAT_MINERU2, "mineru2"},
      {parsev1::RESPONSE_FORMAT_SURYA_HTML, "surya_html"},
      {parsev1::RESPONSE_FORMAT_LIGHTONOCR_MARKDOWN, "lightonocr_markdown"},
      {parsev1::RESPONSE_FORMAT_UNLIMITED_OCR2, "unlimited_ocr2"},
  };
  require(parsev1::ResponseFormat_descriptor()->value_count() == 17,
          "ResponseFormat is UNSPECIFIED plus docling's 16 members");
  for (const auto& [format, name] : docling) {
    require(grparse::response_format_name(format) == std::string_view(name) &&
                grparse::response_format_from_name(name) == format,
            std::string("docling name round-trips: ") + name);
  }
  require(!grparse::response_format_name(parsev1::RESPONSE_FORMAT_UNSPECIFIED).has_value() &&
              !grparse::response_format_from_name("DOCTAGS").has_value(),
          "UNSPECIFIED has no name and names are docling's lowercase values");
  // Every docling format but mineru2 maps to the collector's member of the
  // same name, and apply_vlm_convert_options forwards the docling name as
  // response_format_raw beside the typed value.
  for (const auto& [format, name] : docling) {
    const auto mapped = grparse::vlm_collector_response_format(format);
    if (!mapped.has_value()) {
      require(format == parsev1::RESPONSE_FORMAT_MINERU2 ||
                  format == parsev1::RESPONSE_FORMAT_SURYA_HTML ||
                  format == parsev1::RESPONSE_FORMAT_LIGHTONOCR_MARKDOWN ||
                  format == parsev1::RESPONSE_FORMAT_UNLIMITED_OCR2,
              std::string(name) + " is refused until the collector maps it");
      parsev1::ConvertDocumentOptions refused;
      refused.mutable_vlm_pipeline_model_api()->set_url("http://vlm.example:8080/v1");
      refused.mutable_vlm_pipeline_model_api()->set_response_format(format);
      const grpc::Status status = grparse::validate_options(refused, "parse");
      require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                  status.error_message().contains(name),
              std::string(name) + " is refused by field: " + status.error_message());
      continue;
    }
    vlmv1::ResponseFormat expected = vlmv1::RESPONSE_FORMAT_UNSPECIFIED;
    require(vlmv1::ResponseFormat_Parse(parsev1::ResponseFormat_Name(format), &expected) &&
                mapped == expected,
            std::string("the collector maps docling's ") + name + " to its own member");
    parsev1::ConvertDocumentOptions typed;
    typed.mutable_vlm_pipeline_model_api()->set_url("http://vlm.example:8080/v1");
    typed.mutable_vlm_pipeline_model_api()->set_response_format(format);
    grparse::VlmConvertOptions typed_options;
    grparse::apply_vlm_convert_options(typed, &typed_options);
    require(typed_options.response_format == expected &&
                typed_options.response_format_raw == name,
            std::string("the typed format and its docling name reach the collector: ") + name);
    parsev1::ConvertDocumentOptions raw;
    raw.mutable_vlm_pipeline_model_api()->set_url("http://vlm.example:8080/v1");
    raw.mutable_vlm_pipeline_model_api()->set_response_format_raw(name);
    grparse::VlmConvertOptions raw_options;
    grparse::apply_vlm_convert_options(raw, &raw_options);
    require(raw_options.response_format == expected && raw_options.response_format_raw == name,
            std::string("the raw docling name reaches the collector: ") + name);
  }
  {
    parsev1::ConvertDocumentOptions mineru;
    mineru.mutable_vlm_pipeline_model_api()->set_url("http://vlm.example:8080/v1");
    mineru.mutable_vlm_pipeline_model_api()->set_response_format(parsev1::RESPONSE_FORMAT_MINERU2);
    const grpc::Status status = grparse::validate_options(mineru, "parse");
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("mineru2"),
            "a mineru2 VLM leg is refused by field before any page: " + status.error_message());
  }
  {
    require(static_cast<int>(vlmv1::RESPONSE_FORMAT_SURYA_HTML) == 14 &&
                static_cast<int>(parsev1::RESPONSE_FORMAT_SURYA_HTML) == 14,
            "collector and parse ResponseFormat agree on SURYA_HTML = 14");
    parsev1::ConvertDocumentOptions req;
    req.mutable_vlm_pipeline_model_api()->set_response_format(
        parsev1::RESPONSE_FORMAT_SURYA_HTML);
    std::string bytes;
    require(req.SerializeToString(&bytes), "SURYA_HTML ConvertDocumentOptions serializes");
    parsev1::ConvertDocumentOptions back;
    require(back.ParseFromString(bytes) && back.vlm_pipeline_model_api().has_response_format() &&
                back.vlm_pipeline_model_api().response_format() ==
                    parsev1::RESPONSE_FORMAT_SURYA_HTML,
            "RESPONSE_FORMAT_SURYA_HTML round-trips on ConvertDocumentOptions wire");

    parsev1::ConvertDocumentOptions raw_only;
    raw_only.mutable_vlm_pipeline_model_local()->set_response_format_raw("custom_unknown_format");
    require(raw_only.SerializeToString(&bytes) && back.ParseFromString(bytes) &&
                !back.vlm_pipeline_model_local().has_response_format() &&
                back.vlm_pipeline_model_local().response_format_raw() ==
                    "custom_unknown_format",
            "unknown response format stays in response_format_raw without coercing enum");
  }
  {
    require(static_cast<int>(vlmv1::RESPONSE_FORMAT_LIGHTONOCR_MARKDOWN) == 15 &&
                static_cast<int>(parsev1::RESPONSE_FORMAT_LIGHTONOCR_MARKDOWN) == 15,
            "collector and parse ResponseFormat agree on LIGHTONOCR_MARKDOWN = 15");
    parsev1::ConvertDocumentOptions req;
    req.mutable_vlm_pipeline_model_api()->set_response_format(
        parsev1::RESPONSE_FORMAT_LIGHTONOCR_MARKDOWN);
    std::string bytes;
    require(req.SerializeToString(&bytes), "LIGHTONOCR_MARKDOWN ConvertDocumentOptions serializes");
    parsev1::ConvertDocumentOptions back;
    require(back.ParseFromString(bytes) && back.vlm_pipeline_model_api().has_response_format() &&
                back.vlm_pipeline_model_api().response_format() ==
                    parsev1::RESPONSE_FORMAT_LIGHTONOCR_MARKDOWN,
            "RESPONSE_FORMAT_LIGHTONOCR_MARKDOWN round-trips on ConvertDocumentOptions wire");
  }
  {
    require(static_cast<int>(vlmv1::RESPONSE_FORMAT_UNLIMITED_OCR2) == 16 &&
                static_cast<int>(parsev1::RESPONSE_FORMAT_UNLIMITED_OCR2) == 16,
            "collector and parse ResponseFormat agree on UNLIMITED_OCR2 = 16");
    parsev1::ConvertDocumentOptions req;
    req.mutable_vlm_pipeline_model_api()->set_response_format(
        parsev1::RESPONSE_FORMAT_UNLIMITED_OCR2);
    std::string bytes;
    require(req.SerializeToString(&bytes), "UNLIMITED_OCR2 ConvertDocumentOptions serializes");
    parsev1::ConvertDocumentOptions back;
    require(back.ParseFromString(bytes) && back.vlm_pipeline_model_api().has_response_format() &&
                back.vlm_pipeline_model_api().response_format() ==
                    parsev1::RESPONSE_FORMAT_UNLIMITED_OCR2,
            "RESPONSE_FORMAT_UNLIMITED_OCR2 round-trips on ConvertDocumentOptions wire");

    parsev1::ConvertDocumentOptions preset_req;
    preset_req.set_pipeline(parsev1::PROCESSING_PIPELINE_VLM);
    preset_req.set_vlm_pipeline_preset("unlimited_ocr2");
    require(grparse::validate_options(preset_req, "parse").ok(),
            "vlm_pipeline_preset string 'unlimited_ocr2' is accepted");
  }

  parsev1::ConvertDocumentOptions local;
  local.mutable_vlm_pipeline_model_local()->set_repo_id("ibm-granite/granite-docling-258M");
  local.mutable_vlm_pipeline_model_local()->set_response_format(parsev1::RESPONSE_FORMAT_DOCTAGS);
  grparse::VlmConvertOptions local_options;
  grparse::apply_vlm_convert_options(local, &local_options);
  require(local_options.response_format == vlmv1::RESPONSE_FORMAT_DOCTAGS,
          "the local model's typed format reaches the collector");

  parsev1::ConvertDocumentOptions api;
  api.mutable_vlm_pipeline_model_api()->set_url("http://vlm.example:8080/v1");
  api.mutable_vlm_pipeline_model_api()->set_response_format_raw("markdown");
  grparse::VlmConvertOptions api_options;
  grparse::apply_vlm_convert_options(api, &api_options);
  require(api_options.response_format == vlmv1::RESPONSE_FORMAT_MARKDOWN,
          "the api model's raw docling name reaches the collector");

  parsev1::ConvertDocumentOptions custom;
  auto* spec = custom.mutable_vlm_pipeline_custom_config()->mutable_model_spec();
  spec->set_name("granite_docling");
  spec->set_default_repo_id("ibm-granite/granite-docling-258M");
  spec->set_response_format(parsev1::RESPONSE_FORMAT_HTML);
  grparse::VlmConvertOptions custom_options;
  grparse::apply_vlm_convert_options(custom, &custom_options);
  require(custom_options.response_format == vlmv1::RESPONSE_FORMAT_HTML,
          "the custom config's spec format reaches the collector");
  {
    // The custom config's spec names the model, prompt and scale; an
    // explicit local engine still picks the model.
    parsev1::ConvertDocumentOptions wired;
    auto* config = wired.mutable_vlm_pipeline_custom_config();
    config->mutable_model_spec()->set_name("dots");
    config->mutable_model_spec()->set_default_repo_id("rednote-hilab/dots.ocr");
    config->mutable_model_spec()->set_prompt("Convert the page.");
    config->mutable_model_spec()->set_response_format(parsev1::RESPONSE_FORMAT_DOTS_JSON);
    config->set_scale(1.25);
    grparse::VlmConvertOptions wired_options;
    grparse::apply_vlm_convert_options(wired, &wired_options);
    require(wired_options.preset == vlmv1::VLM_PRESET_RAW &&
                wired_options.preset_raw == "rednote-hilab/dots.ocr" &&
                wired_options.prompt == "Convert the page." && wired_options.scale == 1.25 &&
                wired_options.response_format == vlmv1::RESPONSE_FORMAT_DOTS_JSON &&
                wired_options.response_format_raw == "dots_json",
            "vlm_pipeline_custom_config's spec names model, prompt, scale and format");
    wired.mutable_vlm_pipeline_model_local()->set_repo_id("ibm-granite/granite-docling-258M");
    grparse::VlmConvertOptions explicit_options;
    grparse::apply_vlm_convert_options(wired, &explicit_options);
    require(explicit_options.preset_raw == "ibm-granite/granite-docling-258M",
            "an explicit local model wins over the custom config's repo");
  }

  parsev1::ConvertDocumentOptions none;
  none.set_vlm_pipeline_model(parsev1::VLM_MODEL_TYPE_GRANITEDOCLING);
  grparse::VlmConvertOptions none_options;
  grparse::apply_vlm_convert_options(none, &none_options);
  require(none_options.response_format == vlmv1::RESPONSE_FORMAT_UNSPECIFIED,
          "no format named leaves the preset's own");
}

void verify_convert_rasters_dials_and_merges() {
  FakeVlmConvertService fake;
  ServerFixture server(&fake);
  auto bytes = std::make_shared<const std::string>("fake-pdf-bytes");
  // Inject a page source by converting through a channel; convert_vlm_pages
  // opens via open_in_memory_document, so use a real tiny PNG raster instead.
  cv::Mat image(16, 12, CV_8UC3, cv::Scalar(1, 2, 3));
  std::vector<unsigned char> png;
  require(cv::imencode(".png", image, png, grparse::kPngEncodeParams), "encode fixture");
  bytes = std::make_shared<const std::string>(reinterpret_cast<const char*>(png.data()),
                                             png.size());

  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(5000);
  options.preset = vlmv1::VLM_PRESET_GRANITE_DOCLING;
  options.endpoint = "http://vlm.test:9";
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const grparse::VlmConvertReport report =
      grparse::convert_vlm_pages(server.channel(), options, bytes, /*pdf=*/false, &document);
  require(report.success && report.pages_sent == 1 && report.pages_ok == 1,
          "one raster page converts: " + report.error);
  require(document.texts_size() == 1 && document.texts(0).text().base().text() == "page-1",
          "page document merges into the target");
  {
    const auto& base = document.texts(0).text().base();
    const docv1::GenerationSource* generation = nullptr;
    for (const auto& source : base.source()) {
      if (source.has_generation()) generation = &source.generation();
    }
    require(generation != nullptr && generation->model() == "granite-docling",
            "the fragment's GenerationSource survives the merge");
    require(generation->stop_reason() == docv1::VLM_STOP_REASON_LENGTH,
            "a merged VLM fragment carries a typed stop reason");
    require(generation->finish_reason() == "length", "finish_reason keeps the verbatim value");
  }
  require(report.warnings.size() == 2 &&
              report.warnings[0].message ==
                  "vlm convert: page 1: PAGE_WARNING_CODE_TABLE_TRUNCATED: kept 500 of 90000 "
                  "rows (#/tables/0)" &&
              report.warnings[1].message == "vlm convert: page 1: page warning 77",
          "the fragment's cap warnings reach the report by code name");
  require(report.warnings[0].code == docv1::WARNING_CODE_SOURCE_CONTENT_TRUNCATED &&
              report.warnings[0].page_no == 1 && report.warnings[0].item_ref.empty(),
          "a cap warning is typed and names its page; the fragment's own ref is not an "
          "item_ref of the merged document");
  require(report.warnings[1].code == docv1::WARNING_CODE_UNSPECIFIED &&
              report.warnings[1].page_no == 1,
          "a page warning code this build does not know keeps its page and no code");
  require(report.pages.size() == 1 && report.pages[0].page_no == 1 &&
              report.pages[0].status == grparse::VlmPageStatus::kOk,
          "the converted page has an ok outcome");
  const FakeVlmConvertService::Seen seen = fake.seen();
  require(seen.options_first && seen.options.preset() == vlmv1::VLM_PRESET_GRANITE_DOCLING &&
              seen.options.endpoint() == "http://vlm.test:9" && seen.page_nos.size() == 1 &&
              seen.page_nos[0] == 1 && seen.page_bytes[0] > 0,
          "options lead and one full-page PNG is sent");
}

// docling 2.140 VlmStopReason: every upstream value name and OpenAI "stop"
// classify; anything else stays UNSPECIFIED with no guess.
// docling's vlm_utils.normalize_section_header_levels: the six formats that
// emit raw heading depth (h1 is the document title) have every section
// header shifted up one when none is already at level 1, once per document.
void verify_section_header_levels_normalize_like_docling() {
  const vlmv1::ResponseFormat raw_depth[] = {
      vlmv1::RESPONSE_FORMAT_CHANDRA_HTML,       vlmv1::RESPONSE_FORMAT_DEEPSEEKOCR_MARKDOWN,
      vlmv1::RESPONSE_FORMAT_DOTS_JSON,          vlmv1::RESPONSE_FORMAT_NEMOTRON_PARSE_V2,
      vlmv1::RESPONSE_FORMAT_NEMOTRON_PARSE_V3_5, vlmv1::RESPONSE_FORMAT_UNLIMITED_OCR_MARKDOWN,
  };
  for (const auto format : raw_depth) {
    require(grparse::raw_heading_depth_format(format),
            "raw heading depth format: " + vlmv1::ResponseFormat_Name(format));
  }
  for (const auto format : {vlmv1::RESPONSE_FORMAT_UNSPECIFIED, vlmv1::RESPONSE_FORMAT_DOCTAGS,
                            vlmv1::RESPONSE_FORMAT_DOCLANG, vlmv1::RESPONSE_FORMAT_MARKDOWN,
                            vlmv1::RESPONSE_FORMAT_HTML, vlmv1::RESPONSE_FORMAT_OTSL,
                            vlmv1::RESPONSE_FORMAT_PLAINTEXT}) {
    require(!grparse::raw_heading_depth_format(format),
            "not a raw heading depth format: " + vlmv1::ResponseFormat_Name(format));
  }

  auto headed = [](std::initializer_list<int> levels) {
    docv1::Document document;
    for (const int level : levels) document.add_texts()->mutable_section_header()->set_level(level);
    document.add_texts()->mutable_text()->mutable_base()->set_text("body");
    return document;
  };
  docv1::Document deep = headed({2, 3, 2});
  grparse::normalize_section_header_levels(&deep);
  require(deep.texts(0).section_header().level() == 1 &&
              deep.texts(1).section_header().level() == 2 &&
              deep.texts(2).section_header().level() == 1 && deep.texts(3).has_text(),
          "all headers below level 1 shift up one");
  docv1::Document has_top = headed({1, 3});
  grparse::normalize_section_header_levels(&has_top);
  require(has_top.texts(0).section_header().level() == 1 &&
              has_top.texts(1).section_header().level() == 3,
          "a document with a level-1 header is left alone");
  docv1::Document none = headed({});
  grparse::normalize_section_header_levels(&none);
  require(none.texts_size() == 1 && none.texts(0).has_text(), "no headers is a no-op");
  grparse::normalize_section_header_levels(nullptr);
}

// End to end: the collector forwards the typed format and its docling name,
// and the converted document's raw depths are normalized for a raw-depth
// format but not for one that is not (DocLang), matching docling.
void verify_raw_heading_formats_normalize_the_converted_document() {
  cv::Mat image(16, 12, CV_8UC3, cv::Scalar(1, 2, 3));
  std::vector<unsigned char> png;
  require(cv::imencode(".png", image, png, grparse::kPngEncodeParams), "encode fixture");
  auto bytes = std::make_shared<const std::string>(reinterpret_cast<const char*>(png.data()),
                                                   png.size());
  for (const auto& [format, name, expected_level] :
       {std::tuple{vlmv1::RESPONSE_FORMAT_CHANDRA_HTML, "chandra_html", 1},
        std::tuple{vlmv1::RESPONSE_FORMAT_DOCLANG, "doclang", 2}}) {
    FakeVlmConvertService fake;
    fake.set_heading_level(2);
    ServerFixture server(&fake);
    grparse::VlmConvertOptions options;
    options.target = server.target();
    options.timeout = std::chrono::milliseconds(5000);
    options.preset = vlmv1::VLM_PRESET_RAW;
    options.preset_raw = "datalab-to/chandra";
    options.response_format = format;
    options.response_format_raw = name;
    docv1::Document document;
    document.mutable_body()->set_self_ref("#/body");
    const grparse::VlmConvertReport report =
        grparse::convert_vlm_pages(server.channel(), options, bytes, /*pdf=*/false, &document);
    require(report.success, std::string("converts: ") + name + ": " + report.error);
    const auto seen = fake.seen();
    require(seen.options.response_format() == format &&
                seen.options.response_format_raw() == name,
            std::string("the peer sees the typed format and the docling name: ") + name);
    const docv1::SectionHeaderItem* header = nullptr;
    for (const auto& item : document.texts()) {
      if (item.has_section_header()) header = &item.section_header();
    }
    require(header != nullptr && header->level() == expected_level,
            std::string("heading level after convert: ") + name);
  }
}

void verify_vlm_stop_reason_classifies_like_docling() {
  const std::vector<std::pair<std::string, docv1::VlmStopReason>> cases{
      {"length", docv1::VLM_STOP_REASON_LENGTH},
      {"stop_sequence", docv1::VLM_STOP_REASON_STOP_SEQUENCE},
      {"end_of_sequence", docv1::VLM_STOP_REASON_END_OF_SEQUENCE},
      {"stop", docv1::VLM_STOP_REASON_END_OF_SEQUENCE},
      {"content_filter", docv1::VLM_STOP_REASON_CONTENT_FILTERED},
      {"repetition", docv1::VLM_STOP_REASON_REPETITION},
      {"REPETITION", docv1::VLM_STOP_REASON_UNSPECIFIED},
      {"inference_error", docv1::VLM_STOP_REASON_INFERENCE_ERROR},
      {"unspecified", docv1::VLM_STOP_REASON_UNSPECIFIED},
      {"tool_calls", docv1::VLM_STOP_REASON_END_OF_SEQUENCE},
      {"TOOL_CALLS", docv1::VLM_STOP_REASON_UNSPECIFIED},
      {"LENGTH", docv1::VLM_STOP_REASON_UNSPECIFIED},
      {"", docv1::VLM_STOP_REASON_UNSPECIFIED},
  };
  for (const auto& [raw, expected] : cases) {
    require(grparse::vlm_stop_reason(raw) == expected,
            "finish_reason '" + raw + "' classifies as " + docv1::VlmStopReason_Name(expected));
  }
}

// A page's fragment is taken out of its event, not copied (#529): the
// fragment has the page's items and the event's Document is empty after.
void verify_page_fragment_is_moved_out_of_its_event() {
  vlmv1::PageDocument page;
  page.set_page_no(3);
  page.mutable_document()->add_texts()->mutable_text()->mutable_base()->set_text("page three");
  page.mutable_document()->add_pictures()->set_self_ref("#/pictures/0");
  const docv1::Document fragment = grparse::take_page_fragment(&page);
  require(fragment.texts_size() == 1 && fragment.texts(0).text().base().text() == "page three" &&
              fragment.pictures_size() == 1,
          "the fragment has the page's text and picture");
  require(page.document().texts_size() == 0 && page.document().pictures_size() == 0,
          "the event keeps nothing of it: the fragment was moved, not copied");
  require(page.page_no() == 3, "the rest of the event is left as it was");
}

// The fold reaches every GenerationSource in the document (texts, nested
// table cells' owners, pictures), keeps a producer's own stop_reason, and
// leaves a generation without finish_reason unset.
void verify_type_generation_stop_reasons_walks_the_document() {
  docv1::Document document;
  auto* text = document.add_texts()->mutable_text();
  text->mutable_base()->add_source()->mutable_generation()->set_finish_reason("content_filter");
  text->mutable_base()->add_source()->mutable_collector()->set_collector("vlm-convert");
  auto* picture = document.add_pictures();
  auto* produced = picture->add_source()->mutable_generation();
  produced->set_finish_reason("length");
  produced->set_stop_reason(docv1::VLM_STOP_REASON_STOP_SEQUENCE);
  picture->add_source()->mutable_generation()->set_model("no-finish-reason");
  auto* table = document.add_tables();
  table->add_source()->mutable_generation()->set_finish_reason("stop");

  grparse::type_generation_stop_reasons(&document);

  require(document.texts(0).text().base().source(0).generation().stop_reason() ==
              docv1::VLM_STOP_REASON_CONTENT_FILTERED,
          "a text item's generation is typed");
  require(document.texts(0).text().base().source(1).has_collector(),
          "non-generation sources are untouched");
  require(document.pictures(0).source(0).generation().stop_reason() ==
              docv1::VLM_STOP_REASON_STOP_SEQUENCE,
          "a producer's own stop_reason is kept, not re-derived");
  require(document.pictures(0).source(0).generation().finish_reason() == "length",
          "finish_reason is never rewritten");
  require(document.pictures(0).source(1).generation().stop_reason() ==
              docv1::VLM_STOP_REASON_UNSPECIFIED,
          "no finish_reason, no stop_reason");
  require(document.tables(0).source(0).generation().stop_reason() ==
              docv1::VLM_STOP_REASON_END_OF_SEQUENCE,
          "a table's generation is typed");

  docv1::Document wire;
  require(wire.ParseFromString(document.SerializeAsString()), "parse serialized document");
  require(wire.tables(0).source(0).generation().stop_reason() ==
              docv1::VLM_STOP_REASON_END_OF_SEQUENCE,
          "stop_reason survives the wire");
}

// docling #5621: vLLM finish_reason "repetition" is VlmStopReason.REPETITION,
// tag 6 on the wire. It is the endpoint's own stop, so it never sets the
// separate streaming flag GenerationTruncation.REPETITION, and a streaming
// cut that set that flag keeps its own finish_reason classification.
void verify_repetition_stop_reason_is_apart_from_the_streaming_flag() {
  const auto* value = docv1::VlmStopReason_descriptor()->FindValueByNumber(6);
  require(value != nullptr && value->name() == "VLM_STOP_REASON_REPETITION",
          "VlmStopReason tag 6 is VLM_STOP_REASON_REPETITION");
  require(docv1::VlmStopReason_descriptor()->FindValueByNumber(5)->name() ==
              "VLM_STOP_REASON_INFERENCE_ERROR",
          "INFERENCE_ERROR keeps tag 5");
  require(docv1::GenerationTruncation_descriptor()->FindValueByNumber(1)->name() ==
              "GENERATION_TRUNCATION_REPETITION",
          "the streaming flag keeps its own enum and tag");

  docv1::Document document;
  auto* endpoint =
      document.add_texts()->mutable_text()->mutable_base()->add_source()->mutable_generation();
  endpoint->set_finish_reason("repetition");
  auto* streamed =
      document.add_texts()->mutable_text()->mutable_base()->add_source()->mutable_generation();
  streamed->set_finish_reason("stop");
  streamed->set_truncation(docv1::GENERATION_TRUNCATION_REPETITION);

  grparse::type_generation_stop_reasons(&document);

  docv1::Document wire;
  require(wire.ParseFromString(document.SerializeAsString()), "parse serialized document");
  const auto& endpoint_out = wire.texts(0).text().base().source(0).generation();
  require(endpoint_out.stop_reason() == docv1::VLM_STOP_REASON_REPETITION,
          "finish_reason repetition is typed REPETITION and survives the wire");
  require(endpoint_out.finish_reason() == "repetition", "finish_reason is kept verbatim");
  require(!endpoint_out.has_truncation(),
          "an endpoint repetition stop does not set GenerationTruncation");
  const auto& streamed_out = wire.texts(1).text().base().source(0).generation();
  require(streamed_out.stop_reason() == docv1::VLM_STOP_REASON_END_OF_SEQUENCE &&
              streamed_out.truncation() == docv1::GENERATION_TRUNCATION_REPETITION,
          "a streaming repetition cut keeps its flag and its own stop reason");
}

namespace {

// True when `message`, or any message reachable from it through its fields
// (map entries included), is GenerationSource.
bool reaches_generation_source(const google::protobuf::Descriptor* message,
                               std::set<const google::protobuf::Descriptor*>* seen) {
  if (message == docv1::GenerationSource::descriptor()) return true;
  if (!seen->insert(message).second) return false;
  for (int index = 0; index < message->field_count(); ++index) {
    const google::protobuf::FieldDescriptor* field = message->field(index);
    if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE &&
        reaches_generation_source(field->message_type(), seen)) {
      return true;
    }
  }
  return false;
}

// Collects every map field reachable from `message` through message fields.
void collect_map_fields(const google::protobuf::Descriptor* message,
                        std::set<const google::protobuf::Descriptor*>* seen,
                        std::vector<const google::protobuf::FieldDescriptor*>* maps) {
  if (!seen->insert(message).second) return;
  for (int index = 0; index < message->field_count(); ++index) {
    const google::protobuf::FieldDescriptor* field = message->field(index);
    if (field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) continue;
    if (field->is_map()) maps->push_back(field);
    collect_map_fields(field->message_type(), seen, maps);
  }
}

}  // namespace

// type_generation_stop_reasons does not walk map fields, which is only
// sound while no map reachable from Document can hold a GenerationSource.
// A schema change that adds one fails here instead of leaving that
// generation's stop_reason silently unset.
void verify_no_map_in_document_reaches_a_generation_source() {
  std::set<const google::protobuf::Descriptor*> walked;
  require(reaches_generation_source(docv1::Document::descriptor(), &walked),
          "the guard sees the GenerationSource fields the fold does walk");

  std::set<const google::protobuf::Descriptor*> visited;
  std::vector<const google::protobuf::FieldDescriptor*> maps;
  collect_map_fields(docv1::Document::descriptor(), &visited, &maps);
  require(!maps.empty(), "the Document schema has map fields to check");
  for (const google::protobuf::FieldDescriptor* map : maps) {
    const google::protobuf::FieldDescriptor* value = map->message_type()->map_value();
    if (value->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) continue;
    std::set<const google::protobuf::Descriptor*> seen;
    require(!reaches_generation_source(value->message_type(), &seen),
            "map field " + std::string(map->full_name()) +
                " can hold a GenerationSource, which type_generation_stop_reasons skips");
  }
}

void verify_missing_target_is_failed_precondition() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  auto bytes = std::make_shared<const std::string>("x");
  const grparse::VlmConvertReport report = grparse::convert_vlm_pages(
      nullptr, grparse::VlmConvertOptions{}, bytes, false, &document);
  require(!report.success && report.code == grpc::StatusCode::FAILED_PRECONDITION &&
              report.error.contains("GRPARSE_VLM_CONVERT_TARGET"),
          "unconfigured target names the env var");
}

void verify_endpoints_lazy_channel() {
  grparse::CollectorTargets targets;
  require(!targets.vlm.enabled(), "default off");
  grparse::CollectorEndpoints empty(targets);
  require(!empty.has_vlm() && empty.vlm_channel() == nullptr, "no channel without target");
  targets.vlm.target = "vlm-convert:50058";
  grparse::CollectorEndpoints wired(targets);
  require(wired.has_vlm() && wired.vlm_channel() != nullptr &&
              wired.vlm_channel() == wired.vlm_channel(),
          "configured target gets one lazy channel");
}

// Granite Docling v2 on the wire (#513): the typed preset at field 77
// reaches grpc-vlm-convert as the model repository with the doclang
// response format, and a DocLang task list as docling's page prompt.
void verify_granite_v2_and_doclang_tasks_reach_the_peer() {
  cv::Mat image(16, 12, CV_8UC3, cv::Scalar(1, 2, 3));
  std::vector<unsigned char> png;
  require(cv::imencode(".png", image, png, grparse::kPngEncodeParams), "encode fixture");
  const auto bytes = std::make_shared<const std::string>(
      reinterpret_cast<const char*>(png.data()), png.size());
  const auto seen_for = [&](const parsev1::ConvertDocumentOptions& convert) {
    require(grparse::validate_options(convert, "ConvertSource").ok(), "the request is valid");
    FakeVlmConvertService peer;
    ServerFixture server(&peer);
    grparse::VlmConvertOptions options;
    grparse::apply_vlm_convert_options(convert, &options);
    options.target = server.target();
    options.timeout = std::chrono::milliseconds(5000);
    docv1::Document document;
    document.mutable_body()->set_self_ref("#/body");
    const auto report =
        grparse::convert_vlm_pages(server.channel(), options, bytes, /*pdf=*/false, &document);
    require(report.success, "the page converts: " + report.error);
    // The options frame as the peer parsed it off the wire.
    return peer.seen().options;
  };

  parsev1::ConvertDocumentOptions empty_vlm;
  const vlmv1::ConvertOptions empty_seen = seen_for(empty_vlm);
  require(empty_seen.preset() == vlmv1::VLM_PRESET_GRANITE_DOCLING_V2_500M &&
              empty_seen.preset_raw() == "ibm-granite/granite-docling-v2-500m" &&
              empty_seen.response_format() == vlmv1::RESPONSE_FORMAT_DOCLANG &&
              empty_seen.response_format_raw() == "doclang" &&
              empty_seen.prompt() == "<doclang>",
          "unset VLM selection defaults to Granite-Docling v2 500m: " + empty_seen.preset_raw());

  parsev1::ConvertDocumentOptions default_alias;
  default_alias.set_vlm_pipeline_preset("default");
  const vlmv1::ConvertOptions alias_seen = seen_for(default_alias);
  require(alias_seen.preset() == vlmv1::VLM_PRESET_GRANITE_DOCLING_V2_500M &&
              alias_seen.preset_raw() == "ibm-granite/granite-docling-v2-500m" &&
              alias_seen.response_format() == vlmv1::RESPONSE_FORMAT_DOCLANG &&
              alias_seen.response_format_raw() == "doclang" &&
              alias_seen.prompt() == "<doclang>",
          "vlm_pipeline_preset='default' resolves to Granite-Docling v2 500m");

  parsev1::ConvertDocumentOptions full_page;
  full_page.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_2B);
  const vlmv1::ConvertOptions full = seen_for(full_page);
  require(full.preset() == vlmv1::VLM_PRESET_GRANITE_DOCLING_V2_2B &&
              full.preset_raw() == "ibm-granite/granite-docling-v2-2b" &&
              full.response_format() == vlmv1::RESPONSE_FORMAT_DOCLANG &&
              full.response_format_raw() == "doclang" && full.prompt() == "<doclang>" &&
              !full.has_doclang(),
          "preset 30 reaches the peer as its preset, repo, doclang, full page: " +
              full.preset_raw() + " / " + full.prompt());

  parsev1::ConvertDocumentOptions small;
  small.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_500M);
  const vlmv1::ConvertOptions small_seen = seen_for(small);
  require(small_seen.preset() == vlmv1::VLM_PRESET_GRANITE_DOCLING_V2_500M &&
              small_seen.preset_raw() == "ibm-granite/granite-docling-v2-500m" &&
              small_seen.response_format() == vlmv1::RESPONSE_FORMAT_DOCLANG,
          "preset 29 reaches the peer as its preset and repo");

  parsev1::ConvertDocumentOptions tasks = small;
  auto* cfg = tasks.mutable_vlm_pipeline_custom_config();
  cfg->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
  cfg->mutable_model_spec()->set_name("Granite-Docling-v2-500M");
  cfg->mutable_model_spec()->set_default_repo_id("ibm-granite/granite-docling-v2-500m");
  cfg->mutable_model_spec()->set_response_format(parsev1::RESPONSE_FORMAT_DOCLANG);
  auto* selection = cfg->mutable_doclang()->mutable_doclang_tasks();
  selection->add_values(parsev1::DOCLANG_TASK_TABLE);
  selection->add_values(parsev1::DOCLANG_TASK_OCR);
  selection->add_values(parsev1::DOCLANG_TASK_TABLE);
  const vlmv1::ConvertOptions with_tasks = seen_for(tasks);
  require(with_tasks.prompt() == "<doclang> [<table>, <ocr>]" &&
              with_tasks.preset() == vlmv1::VLM_PRESET_GRANITE_DOCLING_V2_500M &&
              with_tasks.preset_raw() == "ibm-granite/granite-docling-v2-500m" &&
              with_tasks.response_format() == vlmv1::RESPONSE_FORMAT_DOCLANG &&
              with_tasks.has_doclang() && with_tasks.doclang().has_doclang_tasks() &&
              with_tasks.doclang().doclang_tasks().values_size() == 2 &&
              with_tasks.doclang().doclang_tasks().values(0) == vlmv1::DOC_LANG_TASK_TABLE &&
              with_tasks.doclang().doclang_tasks().values(1) == vlmv1::DOC_LANG_TASK_OCR,
          "the typed task list and page prompt reach the peer: " + with_tasks.prompt());

  // Omitted doclang_tasks on a present DocLangOptions reaches the peer as None (full page).
  parsev1::ConvertDocumentOptions omitted_tasks = tasks;
  omitted_tasks.mutable_vlm_pipeline_custom_config()->mutable_doclang()->clear_doclang_tasks();
  const vlmv1::ConvertOptions seen_omitted = seen_for(omitted_tasks);
  require(seen_omitted.has_doclang() && !seen_omitted.doclang().has_doclang_tasks() &&
              seen_omitted.prompt() == "<doclang>",
          "omitted tasks reach the peer as full-page (None), not an empty list");

  // An empty task list never reaches the peer.
  parsev1::ConvertDocumentOptions empty = tasks;
  empty.mutable_vlm_pipeline_custom_config()->mutable_doclang()->mutable_doclang_tasks()
      ->Clear();
  const auto refused = grparse::validate_options(empty, "ConvertSource");
  require(refused.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              refused.error_message().contains("doclang_tasks"),
          "an empty task list is refused before the dial: " + refused.error_message());
}

}  // namespace vlm_convert_test

