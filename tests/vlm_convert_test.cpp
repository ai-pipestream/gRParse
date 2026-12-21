#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <grpcpp/grpcpp.h>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include "ai/pipestream/vlm/v1/vlm_convert.grpc.pb.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_previews.h"
#include "grparse/vlm_convert.h"
#include "../src/source_parse.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"

namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace vlmv1 = ai::pipestream::vlm::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using grparse_test::require;

class FakeVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    vlmv1::ConvertPagesRequest request;
    Seen seen;
    bool first = true;
    while (stream->Read(&request)) {
      if (first) {
        seen.options_first = request.has_options();
        first = false;
      }
      if (request.has_options()) {
        seen.options = request.options();
      } else if (request.has_page_image()) {
        seen.page_nos.push_back(request.page_image().page_no());
        seen.page_bytes.push_back(request.page_image().png().size());
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      seen_ = seen;
    }
    ++calls_;
    for (uint32_t page_no : seen.page_nos) {
      vlmv1::ConvertPagesResponse event;
      event.mutable_page_started()->set_page_no(page_no);
      stream->Write(event);
      event.Clear();
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* text = page->mutable_document()->add_texts()->mutable_text();
      text->mutable_base()->set_self_ref("#/texts/" + std::to_string(page_no - 1));
      text->mutable_base()->set_text("page-" + std::to_string(page_no));
      // The peer names the generation with the provider's verbatim stop
      // reason only, the way a producer older than VlmStopReason does.
      auto* generation = text->mutable_base()->add_source()->mutable_generation();
      generation->set_model("granite-docling");
      generation->set_finish_reason(finish_reason());
      if (const int level = heading_level_.load(); level != 0) {
        auto* header = page->mutable_document()->add_texts()->mutable_section_header();
        header->mutable_base()->set_self_ref("#/texts/" + std::to_string(page_no));
        header->mutable_base()->set_text("heading-" + std::to_string(page_no));
        header->set_level(level);
      }
      (*page->mutable_document()->mutable_pages())[page_no].set_page_no(page_no);
      auto* warning = page->add_warnings();
      warning->set_code(vlmv1::PAGE_WARNING_CODE_TABLE_TRUNCATED);
      warning->set_message("kept 500 of 90000 rows");
      warning->set_ref("#/tables/0");
      page->add_warnings()->set_code(static_cast<vlmv1::PageWarningCode>(77));
      if (finish_reason() == "repetition") {
        // grpc-vlm-convert counts a repetition stop as a short page.
        auto* cut = page->add_warnings();
        cut->set_code(vlmv1::PAGE_WARNING_CODE_GENERATION_TRUNCATED);
        cut->set_message("the model's answer ended early (finish reason repetition)");
      }
      stream->Write(event);
    }
    vlmv1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(seen.page_nos.size());
    done.mutable_complete()->set_pages_ok(seen.page_nos.size());
    stream->Write(done);
    return grpc::Status::OK;
  }

  struct Seen {
    bool options_first = false;
    vlmv1::ConvertOptions options;
    std::vector<uint32_t> page_nos;
    std::vector<size_t> page_bytes;
  };

  Seen seen() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return seen_;
  }
  int calls() const { return calls_.load(); }
  // Non-zero: every page document also carries one section header at this
  // raw depth, the way a raw-heading-depth peer format answers.
  void set_heading_level(int level) { heading_level_.store(level); }
  // The verbatim finish_reason every page's generation carries ("length"
  // unless set).
  void set_finish_reason(std::string reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    finish_reason_ = std::move(reason);
  }
  std::string finish_reason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return finish_reason_;
  }

 private:
  mutable std::mutex mutex_;
  std::string finish_reason_ = "length";
  Seen seen_;
  std::atomic<int> calls_{0};
  std::atomic<int> heading_level_{0};
};

class ServerFixture {
 public:
  explicit ServerFixture(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) {
      throw std::runtime_error("fake vlm-convert server failed to start");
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

// Answers the first page with page_raw, then keeps the stream open until the
// client cancels it (or ten seconds pass), standing in for a peer still busy
// with the rest of the document.
class StallingVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    vlmv1::ConvertPagesRequest request;
    while (stream->Read(&request)) {
    }
    vlmv1::ConvertPagesResponse event;
    event.mutable_page_raw()->set_page_no(1);
    event.mutable_page_raw()->set_error("model refused the page");
    stream->Write(event);
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!context->IsCancelled() && std::chrono::steady_clock::now() < give_up) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return grpc::Status::OK;
  }
};

std::shared_ptr<const std::string> one_page_png() {
  cv::Mat image(16, 12, CV_8UC3, cv::Scalar(1, 2, 3));
  std::vector<unsigned char> png;
  require(cv::imencode(".png", image, png, grparse::kPngEncodeParams), "encode fixture");
  return std::make_shared<const std::string>(reinterpret_cast<const char*>(png.data()),
                                             png.size());
}

// abort_on_error on a page_raw event cancels the call before Finish, so the
// abort returns at once instead of waiting out a peer that is still working.
void verify_abort_cancels_the_stream() {
  StallingVlmConvertService stalling;
  ServerFixture server(&stalling);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(30000);
  options.abort_on_error = true;
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const auto started = std::chrono::steady_clock::now();
  const grparse::VlmConvertReport report = grparse::convert_vlm_pages(
      server.channel(), options, one_page_png(), /*pdf=*/false, &document);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(!report.success && report.code == grpc::StatusCode::INTERNAL &&
              report.error.contains("model refused the page"),
          "the page_raw event aborts the convert: " + report.error);
  require(elapsed < std::chrono::seconds(5), "the abort does not wait for the peer to finish");
}

// A cancelled request or a passed deadline stops before the next page: nothing
// is rasterized further and the peer is never dialed for it.
void verify_cancel_and_deadline_stop_before_rendering() {
  FakeVlmConvertService fake;
  ServerFixture server(&fake);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(5000);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");

  const grparse::VlmConvertReport cancelled = grparse::convert_vlm_pages(
      server.channel(), options, one_page_png(), /*pdf=*/false, &document,
      grparse::kNoCollectorDeadline, [] { return true; });
  require(!cancelled.success && cancelled.code == grpc::StatusCode::CANCELLED &&
              cancelled.pages_sent == 0,
          "a cancelled request sends nothing: " + cancelled.error);

  const grparse::VlmConvertReport expired = grparse::convert_vlm_pages(
      server.channel(), options, one_page_png(), /*pdf=*/false, &document,
      std::chrono::system_clock::now() - std::chrono::seconds(1));
  require(!expired.success && expired.code == grpc::StatusCode::DEADLINE_EXCEEDED &&
              expired.pages_sent == 0,
          "a passed deadline sends nothing: " + expired.error);
  require(fake.calls() == 0, "neither stopped request dialed the peer");
}

// A caller that goes away after the pages are sent cancels the stream while
// the client waits on the peer's events, instead of waiting out the peer.
void verify_cancel_after_upload_ends_the_read() {
  StallingVlmConvertService stalling;
  ServerFixture server(&stalling);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(30000);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const auto started = std::chrono::steady_clock::now();
  // Still present for the page loop's own check, gone once the read waits.
  const auto gone_at = started + std::chrono::milliseconds(300);
  const grparse::VlmConvertReport report = grparse::convert_vlm_pages(
      server.channel(), options, one_page_png(), /*pdf=*/false, &document,
      grparse::kNoCollectorDeadline,
      [gone_at] { return std::chrono::steady_clock::now() >= gone_at; });
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(report.pages_sent == 1, "the page goes out before the caller leaves");
  require(!report.success && report.code == grpc::StatusCode::CANCELLED,
          "the read ends cancelled: " + report.error);
  require(elapsed < std::chrono::seconds(5), "the read does not wait out the peer");
}

// A peer that answers each page before it reads the next: its answers fill
// this client's receive window, it stops reading, and an upload that sent
// every page before reading anything would stall until the deadline.
class InterleavingVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    vlmv1::ConvertPagesRequest request;
    uint32_t answered = 0;
    while (stream->Read(&request)) {
      if (!request.has_page_image()) continue;
      const uint32_t page_no = request.page_image().page_no();
      vlmv1::ConvertPagesResponse event;
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* text = page->mutable_document()->add_texts()->mutable_text();
      text->mutable_base()->set_self_ref("#/texts/0");
      text->mutable_base()->set_text(std::string(2U * 1024U * 1024U, 'x'));
      (*page->mutable_document()->mutable_pages())[page_no].set_page_no(page_no);
      if (!stream->Write(event)) break;
      ++answered;
    }
    vlmv1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(answered);
    done.mutable_complete()->set_pages_ok(answered);
    stream->Write(done);
    return grpc::Status::OK;
  }
};

void verify_answers_are_read_while_pages_go_out() {
  InterleavingVlmConvertService interleaving;
  ServerFixture server(&interleaving);
  constexpr int kPages = 12;
  std::vector<cv::Mat> pages;
  cv::RNG noise(7);
  for (int index = 0; index < kPages; ++index) {
    cv::Mat page(700, 700, CV_8UC3);
    noise.fill(page, cv::RNG::UNIFORM, 0, 256);
    pages.push_back(page);
  }
  std::vector<unsigned char> tiff;
  require(cv::imencodemulti(".tiff", pages, tiff), "encode the multi-page fixture");
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(30000);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const auto started = std::chrono::steady_clock::now();
  const grparse::VlmConvertReport report = grparse::convert_vlm_pages(
      server.channel(), options,
      std::make_shared<const std::string>(reinterpret_cast<const char*>(tiff.data()), tiff.size()),
      /*pdf=*/false, &document);
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(15),
          "the convert finishes long before its deadline");
  require(report.success && report.pages_sent == kPages && report.pages_ok == kPages,
          "every page was answered: " + report.error);
  require(report.warnings.empty(), "a stream that reconciles raises nothing");
}

// Reads every page, then answers from a script: one PageDocument per number
// in `documents` (a number may repeat, or name a page that was never sent),
// the PageRaw events as given, and the trailer when there is one. The stream
// always ends OK, the way a peer that stops early without failing does.
class ScriptedVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  struct Script {
    std::vector<uint32_t> documents;
    std::vector<vlmv1::PageRaw> raws;
    std::optional<vlmv1::ConvertComplete> trailer;
  };

  explicit ScriptedVlmConvertService(Script script) : script_(std::move(script)) {}

  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    vlmv1::ConvertPagesRequest request;
    while (stream->Read(&request)) {
    }
    for (const uint32_t page_no : script_.documents) {
      vlmv1::ConvertPagesResponse event;
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* text = page->mutable_document()->add_texts()->mutable_text();
      text->mutable_base()->set_self_ref("#/texts/0");
      text->mutable_base()->set_text("page-" + std::to_string(page_no));
      (*page->mutable_document()->mutable_pages())[page_no].set_page_no(page_no);
      stream->Write(event);
    }
    for (const vlmv1::PageRaw& raw : script_.raws) {
      vlmv1::ConvertPagesResponse event;
      *event.mutable_page_raw() = raw;
      stream->Write(event);
    }
    if (script_.trailer.has_value()) {
      vlmv1::ConvertPagesResponse done;
      *done.mutable_complete() = *script_.trailer;
      stream->Write(done);
    }
    return grpc::Status::OK;
  }

 private:
  const Script script_;
};

vlmv1::ConvertComplete trailer_of(uint32_t started, uint32_t ok, uint32_t failed) {
  vlmv1::ConvertComplete complete;
  complete.set_pages_started(started);
  complete.set_pages_ok(ok);
  complete.set_pages_failed(failed);
  return complete;
}

vlmv1::PageRaw raw_of(uint32_t page_no, const std::string& text, const std::string& error) {
  vlmv1::PageRaw raw;
  raw.set_page_no(page_no);
  raw.set_text(text);
  raw.set_error(error);
  return raw;
}

// A page the peer refused for its size: no text, the typed code, and the
// words grpc-vlm-convert sends with it.
vlmv1::PageRaw too_large_raw_of(uint32_t page_no) {
  vlmv1::PageRaw raw = raw_of(page_no, "",
                              "page PNG of 40000000 bytes is above the 33554432 byte cap "
                              "(GRPC_VLM_MAX_PAGE_BYTES); send a smaller raster");
  raw.set_error_code(vlmv1::PAGE_ERROR_CODE_PAGE_TOO_LARGE);
  return raw;
}

// A multi-page TIFF of `count` small pages.
std::shared_ptr<const std::string> pages_tiff(int count) {
  std::vector<cv::Mat> pages;
  for (int index = 0; index < count; ++index) {
    pages.emplace_back(16, 12, CV_8UC3, cv::Scalar(index + 1, 2, 3));
  }
  std::vector<unsigned char> tiff;
  require(cv::imencodemulti(".tiff", pages, tiff), "encode the multi-page fixture");
  return std::make_shared<const std::string>(reinterpret_cast<const char*>(tiff.data()),
                                             tiff.size());
}

struct ScriptedConvert {
  grparse::VlmConvertReport report;
  docv1::Document document;
};

// Sends `pages` pages to a peer that answers from `script`.
ScriptedConvert convert_against(ScriptedVlmConvertService::Script script, int pages,
                                bool abort_on_error = false) {
  ScriptedVlmConvertService peer(std::move(script));
  ServerFixture server(&peer);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(5000);
  options.abort_on_error = abort_on_error;
  ScriptedConvert result;
  result.document.mutable_body()->set_self_ref("#/body");
  result.report = grparse::convert_vlm_pages(server.channel(), options, pages_tiff(pages),
                                             /*pdf=*/false, &result.document);
  return result;
}

std::vector<grparse::Warning> warnings_with(const grparse::VlmConvertReport& report,
                                            docv1::WarningCode code) {
  std::vector<grparse::Warning> found;
  for (const grparse::Warning& warning : report.warnings) {
    if (warning.code == code) found.push_back(warning);
  }
  return found;
}

// Three pages go out, the peer answers one and closes the stream OK without
// ConvertComplete. gRPC calls that stream OK; the leg must not.
void verify_a_stream_without_its_trailer_is_not_a_finished_convert() {
  const ScriptedConvert convert =
      convert_against({.documents = {1}, .raws = {}, .trailer = std::nullopt}, 3);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.pages_sent == 3 && report.pages_ok == 1,
          "three pages went out and one came back: " + report.error);
  require(!report.success && report.code == grpc::StatusCode::INTERNAL &&
              report.error.contains("ConvertComplete"),
          "a stream that ends without its trailer fails the leg: success=" +
              std::to_string(report.success) + " error='" + report.error + "'");
}

// The peer finishes with its trailer but answered one page of three: the
// document stands, and each page with no answer is named by a typed warning
// and in the per-page outcomes. Under abort_on_error the same loss fails.
void verify_sent_pages_without_an_answer_are_reported_by_page() {
  const ScriptedVlmConvertService::Script script{
      .documents = {1}, .raws = {}, .trailer = trailer_of(3, 1, 0)};
  const ScriptedConvert convert = convert_against(script, 3);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.success && report.pages_sent == 3 && report.pages_ok == 1,
          "the answered page still converts: " + report.error);
  const auto unanswered = warnings_with(report, docv1::WARNING_CODE_PAGE_UNANSWERED);
  require(unanswered.size() == 2 && unanswered[0].page_no == 2 && unanswered[1].page_no == 3,
          "pages 2 and 3 are reported unanswered, by page: " +
              std::to_string(unanswered.size()) + " of " +
              std::to_string(report.warnings.size()) + " warnings");
  require(report.warnings.size() == 2, "the trailer's counts match, so nothing else is raised");
  require(report.pages.size() == 3 && report.pages[0].page_no == 1 &&
              report.pages[0].status == grparse::VlmPageStatus::kOk &&
              report.pages[1].page_no == 2 &&
              report.pages[1].status == grparse::VlmPageStatus::kUnanswered &&
              report.pages[2].page_no == 3 &&
              report.pages[2].status == grparse::VlmPageStatus::kUnanswered,
          "every sent page has an outcome");

  const ScriptedConvert aborted = convert_against(script, 3, /*abort_on_error=*/true);
  require(!aborted.report.success && aborted.report.code == grpc::StatusCode::INTERNAL &&
              aborted.report.error.contains("page 2"),
          "abort_on_error makes an unanswered page the leg's failure: " + aborted.report.error);
}

// Both pages arrive, but the trailer claims five page documents.
void verify_trailer_counts_are_reconciled_with_what_arrived() {
  const ScriptedConvert convert =
      convert_against({.documents = {1, 2}, .raws = {}, .trailer = trailer_of(2, 5, 0)}, 2);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.success && report.pages_ok == 2, "both pages convert: " + report.error);
  require(report.warnings.size() == 1 &&
              report.warnings[0].code == docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH &&
              !report.warnings[0].page_no.has_value(),
          "a trailer that disagrees with the stream is a typed count mismatch: " +
              std::to_string(report.warnings.size()) + " warnings");

  const ScriptedConvert started = convert_against(
      {.documents = {1, 2}, .raws = {}, .trailer = trailer_of(1, 2, 0)}, 2);
  require(started.report.success &&
              warnings_with(started.report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH)
                      .size() == 1,
          "a trailer that started fewer pages than were sent is a count mismatch too");
}

// A page whose model output could not be mapped arrives as PageRaw.text. The
// text is the model's work for that page: it stays in the page's outcome and
// on the Document, and the warning says by code that the page was unmapped.
// A PageRaw with only an error is a failed model call: nothing to keep.
void verify_raw_page_text_is_kept_and_typed() {
  const std::string raw_text = "<doctag><text>half a page<loc_1>";
  const ScriptedConvert convert = convert_against(
      {.documents = {1},
       .raws = {raw_of(2, raw_text, "unbalanced doctags"), raw_of(3, "", "endpoint HTTP 503")},
       .trailer = trailer_of(3, 1, 2)},
      3);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.success && report.pages_ok == 1 && report.pages_failed == 2,
          "one page converts beside two failures: " + report.error);
  require(report.pages.size() == 3 &&
              report.pages[1].status == grparse::VlmPageStatus::kFailed &&
              report.pages[1].raw_text == raw_text &&
              report.pages[1].error == "unbalanced doctags" &&
              report.pages[2].status == grparse::VlmPageStatus::kFailed &&
              report.pages[2].raw_text.empty() && report.pages[2].error == "endpoint HTTP 503",
          "the failed pages' outcomes keep the raw text and the peer's reason");
  const auto unmapped = warnings_with(report, docv1::WARNING_CODE_PAGE_OUTPUT_UNMAPPED);
  require(unmapped.size() == 1 && unmapped[0].page_no == 2 &&
              unmapped[0].message == "vlm convert: page 2 raw: unbalanced doctags",
          "the unmapped page is reported by code and page");
  require(report.warnings.size() == 2 && report.warnings[1].page_no == 3 &&
              report.warnings[1].message == "vlm convert: page 3 raw: endpoint HTTP 503",
          "the failed call keeps the peer's words and its page");
  require(report.warnings[1].code == docv1::WARNING_CODE_PAGE_MODEL_CALL_FAILED,
          "the failed call is typed as a failed model call, not left to its words: " +
              docv1::WarningCode_Name(report.warnings[1].code));
  require(convert.document.generation_traces_size() == 1 &&
              convert.document.generation_traces(0).page_no() == 2 &&
              convert.document.generation_traces(0).text() == raw_text &&
              convert.document.generation_traces(0).source().collector() == "vlm-convert",
          "the model's raw output for the unmapped page reaches the Document: " +
              std::to_string(convert.document.generation_traces_size()) + " traces");
}

// A page over the peer's byte cap comes back as a PageRaw with
// PAGE_ERROR_CODE_PAGE_TOO_LARGE while the stream goes on (grpc-vlm-convert
// #55). It fails alone: the pages around it merge, its outcome carries the
// peer's code, and its warning says by its own code (PAGE_TOO_LARGE) that the
// page was refused for its size, not that a model call failed. Under
// abort_on_error it is the leg's failure.
void verify_an_oversized_page_fails_alone_and_typed() {
  const ScriptedVlmConvertService::Script script{
      .documents = {1, 3}, .raws = {too_large_raw_of(2)}, .trailer = trailer_of(3, 2, 1)};
  const ScriptedConvert convert = convert_against(script, 3);
  const grparse::VlmConvertReport& report = convert.report;
  require(report.success && report.code == grpc::StatusCode::OK && report.pages_sent == 3 &&
              report.pages_ok == 2 && report.pages_failed == 1,
          "the oversized page fails beside two that convert: " + report.error);
  require(report.pages.size() == 3 && report.pages[0].status == grparse::VlmPageStatus::kOk &&
              report.pages[0].error_code == vlmv1::PAGE_ERROR_CODE_UNSPECIFIED &&
              report.pages[1].status == grparse::VlmPageStatus::kFailed &&
              report.pages[1].error_code == vlmv1::PAGE_ERROR_CODE_PAGE_TOO_LARGE &&
              report.pages[1].raw_text.empty() &&
              report.pages[1].error.contains("above the 33554432 byte cap") &&
              report.pages[2].status == grparse::VlmPageStatus::kOk,
          "page 2's outcome carries the peer's typed code: " +
              vlmv1::PageErrorCode_Name(report.pages[1].error_code));
  require(report.warnings.size() == 1 &&
              report.warnings[0].code == docv1::WARNING_CODE_PAGE_TOO_LARGE &&
              report.warnings[0].page_no == 2 &&
              report.warnings[0].message ==
                  "vlm convert: page 2 is over the peer's page size cap and was not read: "
                  "page PNG of 40000000 bytes is above the 33554432 byte cap "
                  "(GRPC_VLM_MAX_PAGE_BYTES); send a smaller raster",
          "the oversized page is one typed warning on its page, not a failed model call: " +
              (report.warnings.empty() ? std::string("no warning")
                                       : docv1::WarningCode_Name(report.warnings[0].code) + " " +
                                             report.warnings[0].message));
  require(convert.document.texts_size() == 2 &&
              convert.document.texts(0).text().base().text() == "page-1" &&
              convert.document.texts(1).text().base().text() == "page-3" &&
              convert.document.generation_traces_size() == 0,
          "the pages around it merge in order and the refused page leaves no trace: " +
              std::to_string(convert.document.texts_size()) + " texts");

  // Only PAGE_TOO_LARGE reads as a refused page: another typed failure
  // with no model output stays a failed model call.
  vlmv1::PageRaw timed_out = raw_of(2, "", "endpoint timed out");
  timed_out.set_error_code(vlmv1::PAGE_ERROR_CODE_TIMEOUT);
  const ScriptedConvert other = convert_against(
      {.documents = {1, 3}, .raws = {timed_out}, .trailer = trailer_of(3, 2, 1)}, 3);
  require(other.report.success && other.report.warnings.size() == 1 &&
              other.report.warnings[0].code == docv1::WARNING_CODE_PAGE_MODEL_CALL_FAILED &&
              other.report.pages[1].error_code == vlmv1::PAGE_ERROR_CODE_TIMEOUT,
          "a timed-out page keeps its own code and stays a failed model call");

  const ScriptedConvert aborted = convert_against(script, 3, /*abort_on_error=*/true);
  require(!aborted.report.success && aborted.report.code == grpc::StatusCode::INTERNAL &&
              aborted.report.error.contains("page 2 is over the peer's page size cap"),
          "under abort_on_error the oversized page fails the leg: " + aborted.report.error);
}

// Each sent page is answered once. A second answer would merge the page
// twice and an answer for a page that never went out belongs to no page of
// this document, so either ends the leg.
void verify_an_answer_for_no_sent_page_is_refused() {
  const ScriptedConvert twice = convert_against(
      {.documents = {1, 1}, .raws = {}, .trailer = trailer_of(2, 2, 0)}, 2);
  require(!twice.report.success && twice.report.code == grpc::StatusCode::INTERNAL &&
              twice.report.error.contains("page 1 was answered twice"),
          "a second answer for one page is refused: " + twice.report.error);

  const ScriptedConvert stray = convert_against(
      {.documents = {1, 7}, .raws = {}, .trailer = trailer_of(2, 2, 0)}, 2);
  require(!stray.report.success && stray.report.code == grpc::StatusCode::INTERNAL &&
              stray.report.error.contains("page 7 was not sent"),
          "an answer for a page that was not sent is refused: " + stray.report.error);
}

// A render stuck on the PDF backend ends with the request: the page source
// is cancelled once the caller goes, instead of waiting out the backend.
void verify_cancel_reaches_a_stalled_render() {
  grparse_test::ScopedPdfBackend pdf_backend;
  const std::string pdf = "%PDF-vlm-stalled-render";
  pdf_backend.backend().add_document(
      pdf, {grparse_test::text_page({"one"}), grparse_test::text_page({"two"})});
  pdf_backend.backend().stall_renders(std::chrono::seconds(20));
  FakeVlmConvertService fake;
  ServerFixture server(&fake);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(30000);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const auto started = std::chrono::steady_clock::now();
  const grparse::VlmConvertReport report = grparse::convert_vlm_pages(
      server.channel(), options, std::make_shared<const std::string>(pdf), /*pdf=*/true,
      &document, grparse::kNoCollectorDeadline, [started] {
        return std::chrono::steady_clock::now() - started > std::chrono::milliseconds(300);
      });
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(5),
          "the stalled render is cancelled, not waited out");
  require(!report.success && report.code == grpc::StatusCode::CANCELLED,
          "the convert ends cancelled: " + report.error);
}

// The open runs after the source is tied to the request: a PDF
// backend that hangs while loading the document ends with the caller.
void verify_cancel_reaches_a_hung_open() {
  grparse_test::ScopedPdfBackend pdf_backend;
  const std::string pdf = "%PDF-vlm-hung-open";
  pdf_backend.backend().add_document(pdf, {grparse_test::text_page({"one"})});
  pdf_backend.backend().block_open(pdf);
  FakeVlmConvertService fake;
  ServerFixture server(&fake);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.timeout = std::chrono::milliseconds(30000);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const auto started = std::chrono::steady_clock::now();
  const grparse::VlmConvertReport report = grparse::convert_vlm_pages(
      server.channel(), options, std::make_shared<const std::string>(pdf), /*pdf=*/true,
      &document, grparse::kNoCollectorDeadline, [started] {
        return std::chrono::steady_clock::now() - started > std::chrono::milliseconds(300);
      });
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(5),
          "the hung open is cancelled, not waited out");
  require(!report.success && report.code == grpc::StatusCode::CANCELLED,
          "the convert ends cancelled: " + report.error);
}

// A page the peer answered with finish_reason "repetition" merges with a
// typed REPETITION stop reason, and the peer's truncated-generation warning
// reaches the report by page: the page is partial, as docling reports it.
void verify_a_repetition_stop_merges_typed_and_reported() {
  FakeVlmConvertService fake;
  fake.set_finish_reason("repetition");
  ServerFixture server(&fake);
  cv::Mat image(16, 12, CV_8UC3, cv::Scalar(1, 2, 3));
  std::vector<unsigned char> png;
  require(cv::imencode(".png", image, png, grparse::kPngEncodeParams), "encode fixture");
  auto bytes = std::make_shared<const std::string>(reinterpret_cast<const char*>(png.data()),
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
  require(report.success && report.pages_ok == 1, "the page converts: " + report.error);
  const docv1::GenerationSource* generation = nullptr;
  for (const auto& source : document.texts(0).text().base().source()) {
    if (source.has_generation()) generation = &source.generation();
  }
  require(generation != nullptr &&
              generation->stop_reason() == docv1::VLM_STOP_REASON_REPETITION &&
              generation->finish_reason() == "repetition" && !generation->has_truncation(),
          "the merged fragment carries REPETITION, the verbatim reason, and no streaming flag");
  bool reported = false;
  for (const auto& warning : report.warnings) {
    if (warning.page_no == 1 &&
        warning.message.contains("PAGE_WARNING_CODE_GENERATION_TRUNCATED") &&
        warning.message.contains("repetition")) {
      reported = true;
    }
  }
  require(reported, "the repetition stop is reported for its page");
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

}  // namespace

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

// A peer page document whose TableCell has an inverted range (docling-core
// #887) is not merged: the page fails, typed, and the other page stands.
class InvalidTableVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  grpc::Status ConvertPages(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    vlmv1::ConvertPagesRequest request;
    while (stream->Read(&request)) {
    }
    for (const uint32_t page_no : {1u, 2u}) {
      vlmv1::ConvertPagesResponse event;
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* table = page->mutable_document()->add_tables();
      table->set_self_ref("#/tables/0");
      auto* cell = table->mutable_data()->add_table_cells();
      cell->set_text("cell-" + std::to_string(page_no));
      cell->set_start_row_offset_idx(page_no == 2 ? 3 : 0);
      cell->set_end_row_offset_idx(1);
      cell->set_start_col_offset_idx(0);
      cell->set_end_col_offset_idx(1);
      (*page->mutable_document()->mutable_pages())[page_no].set_page_no(page_no);
      stream->Write(event);
    }
    vlmv1::ConvertPagesResponse done;
    // The peer counts both pages ok; this side refuses one.
    done.mutable_complete()->set_pages_started(2);
    done.mutable_complete()->set_pages_ok(2);
    stream->Write(done);
    return grpc::Status::OK;
  }
};

void verify_a_page_with_an_invalid_table_cell_fails_that_page() {
  for (const bool abort_on_error : {false, true}) {
    InvalidTableVlmConvertService peer;
    ServerFixture server(&peer);
    grparse::VlmConvertOptions options;
    options.target = server.target();
    options.timeout = std::chrono::milliseconds(5000);
    options.abort_on_error = abort_on_error;
    docv1::Document document;
    document.mutable_body()->set_self_ref("#/body");
    const auto report = grparse::convert_vlm_pages(server.channel(), options, pages_tiff(2),
                                                   /*pdf=*/false, &document);
    if (abort_on_error) {
      require(!report.success && report.error.contains("invalid TableCell"),
              "abort_on_error fails the leg on the refused page: " + report.error);
      continue;
    }
    require(report.success && report.pages_ok == 1 && report.pages_failed == 1,
            "page 1 converts and page 2 fails: " + report.error);
    require(document.tables_size() == 1 &&
                document.tables(0).data().table_cells(0).text() == "cell-1",
            "only the valid page's table merges");
    require(report.pages.size() == 2 && report.pages[1].status == grparse::VlmPageStatus::kFailed &&
                report.pages[1].error.contains("end_row_offset_idx (1) must be >= "
                                               "start_row_offset_idx (3)"),
            "page 2's outcome names the rule");
    const auto unmapped = warnings_with(report, docv1::WARNING_CODE_PAGE_OUTPUT_UNMAPPED);
    require(unmapped.size() == 1 && unmapped[0].page_no == 2, "one typed warning on page 2");
    require(warnings_with(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH).empty(),
            "the refused page is reconciled with the peer's ok count");
  }
}

// A serial VLM endpoint: it answers each page `delay` after reading it, one
// page at a time, the way Granite Docling V2 on one card does. With
// `own_deadline` it instead fails the stream DEADLINE_EXCEEDED at once, the
// way a peer whose own endpoint timed out does.
class PacedVlmConvertService final : public vlmv1::VlmConvertService::Service {
 public:
  explicit PacedVlmConvertService(std::chrono::milliseconds delay, bool own_deadline = false)
      : delay_(delay), own_deadline_(own_deadline) {}

  grpc::Status ConvertPages(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<vlmv1::ConvertPagesResponse, vlmv1::ConvertPagesRequest>*
          stream) override {
    if (own_deadline_) {
      return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "endpoint took over 1800 s");
    }
    vlmv1::ConvertPagesRequest request;
    uint32_t answered = 0;
    while (stream->Read(&request)) {
      if (!request.has_page_image()) continue;
      const auto until = std::chrono::steady_clock::now() + delay_;
      while (!context->IsCancelled() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      if (context->IsCancelled()) return grpc::Status::CANCELLED;
      const uint32_t page_no = request.page_image().page_no();
      vlmv1::ConvertPagesResponse event;
      auto* page = event.mutable_page_document();
      page->set_page_no(page_no);
      auto* text = page->mutable_document()->add_texts()->mutable_text();
      text->mutable_base()->set_self_ref("#/texts/0");
      text->mutable_base()->set_text("page-" + std::to_string(page_no));
      (*page->mutable_document()->mutable_pages())[page_no].set_page_no(page_no);
      if (!stream->Write(event)) break;
      ++answered;
    }
    vlmv1::ConvertPagesResponse done;
    done.mutable_complete()->set_pages_started(answered);
    done.mutable_complete()->set_pages_ok(answered);
    stream->Write(done);
    return grpc::Status::OK;
  }

 private:
  const std::chrono::milliseconds delay_;
  const bool own_deadline_;
};

grparse::VlmConvertReport convert_paced(PacedVlmConvertService& peer, int pages,
                                        std::chrono::milliseconds page_timeout,
                                        std::chrono::milliseconds timeout,
                                        grparse::CollectorDeadline inbound =
                                            grparse::kNoCollectorDeadline) {
  ServerFixture server(&peer);
  grparse::VlmConvertOptions options;
  options.target = server.target();
  options.page_timeout = page_timeout;
  options.timeout = timeout;
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  return grparse::convert_vlm_pages(server.channel(), options, pages_tiff(pages),
                                    /*pdf=*/false, &document, inbound);
}

// The leg's time is the page budget times the span, never past the ceiling
// (issue #539): with the defaults a page gets 120 s and a document an hour.
void verify_leg_budget_scales_with_the_page_span() {
  using std::chrono::milliseconds;
  const grparse::VlmConvertOptions defaults;
  require(defaults.page_timeout == milliseconds{120000} && defaults.timeout == milliseconds{3600000},
          "a page gets 120 s and a document an hour by default");
  require(grparse::vlm_leg_budget(defaults, 1) == milliseconds{120000},
          "one page keeps the two minutes the whole leg had before");
  require(grparse::vlm_leg_budget(defaults, 4) == milliseconds{480000},
          "four pages get four page budgets");
  require(grparse::vlm_leg_budget(defaults, 30) == milliseconds{3600000},
          "thirty pages reach the ceiling exactly");
  require(grparse::vlm_leg_budget(defaults, 31) == milliseconds{3600000},
          "past the ceiling the ceiling holds");
  require(grparse::vlm_leg_budget(defaults, 2000000000) == milliseconds{3600000},
          "a huge span cannot overflow past the ceiling");
  grparse::VlmConvertOptions small_ceiling;
  small_ceiling.page_timeout = milliseconds{300000};
  small_ceiling.timeout = milliseconds{60000};
  require(grparse::vlm_leg_budget(small_ceiling, 1) == milliseconds{60000},
          "a ceiling below one page budget caps even one page");
}

// Four pages at 150 ms each take 600 ms. A per-page budget of 400 ms gives
// the leg 1.6 s and it finishes; the same 400 ms as the whole-leg limit (the
// rule before issue #539) runs out mid-document and fails, naming the
// ceiling that ended it and how far the leg got. Nothing converted before
// that is handed back as a document.
void verify_a_slow_serial_peer_fits_its_page_budget() {
  using std::chrono::milliseconds;
  PacedVlmConvertService peer(milliseconds{150});
  const grparse::VlmConvertReport fits =
      convert_paced(peer, 4, milliseconds{400}, milliseconds{60000});
  require(fits.success && fits.pages_sent == 4 && fits.pages_ok == 4,
          "four slow pages finish inside four page budgets: " + fits.error);

  const grparse::VlmConvertReport capped =
      convert_paced(peer, 4, milliseconds{400}, milliseconds{400});
  require(!capped.success && capped.code == grpc::StatusCode::DEADLINE_EXCEEDED,
          "a 400 ms leg cannot hold four 150 ms pages: " + capped.error);
  require(capped.error.contains("0.4 s budget for 4 pages") &&
              capped.error.contains("0.4 s for the leg (GRPARSE_VLM_CONVERT_TIMEOUT_MS), "
                                    "which caps 0.4 s a page "
                                    "(GRPARSE_VLM_CONVERT_PAGE_TIMEOUT_MS)") &&
              capped.error.contains("sent pages were answered"),
          "the error names the ceiling that ran out and how far the leg got: " + capped.error);
}

// A page budget shorter than a page fails the leg DEADLINE_EXCEEDED naming the
// page setting; a request deadline sooner than the budget is named as the
// request's; a DEADLINE_EXCEEDED the peer returns with time left is the
// peer's own and keeps its words.
void verify_a_timed_out_leg_names_the_limit_that_ended_it() {
  using std::chrono::milliseconds;
  PacedVlmConvertService slow(milliseconds{2000});
  const auto started = std::chrono::steady_clock::now();
  const grparse::VlmConvertReport per_page =
      convert_paced(slow, 3, milliseconds{100}, milliseconds{60000});
  require(!per_page.success && per_page.code == grpc::StatusCode::DEADLINE_EXCEEDED,
          "three 2 s pages cannot fit 100 ms each: " + per_page.error);
  require(per_page.error.contains("0.3 s budget for 3 pages (0.1 s a page "
                                  "(GRPARSE_VLM_CONVERT_PAGE_TIMEOUT_MS), capped at 60 s for "
                                  "the leg (GRPARSE_VLM_CONVERT_TIMEOUT_MS))"),
          "the error names the page budget: " + per_page.error);
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(2),
          "the leg ends at its budget, not when the peer finishes");

  const grparse::VlmConvertReport inbound =
      convert_paced(slow, 3, milliseconds{60000}, milliseconds{60000},
                    std::chrono::system_clock::now() + milliseconds{300});
  require(!inbound.success && inbound.code == grpc::StatusCode::DEADLINE_EXCEEDED &&
              inbound.error.contains("the request's deadline passed"),
          "a request deadline sooner than the budget is named as the request's: " +
              inbound.error);

  PacedVlmConvertService own(milliseconds{0}, /*own_deadline=*/true);
  const grparse::VlmConvertReport peer =
      convert_paced(own, 1, milliseconds{60000}, milliseconds{60000});
  require(!peer.success && peer.code == grpc::StatusCode::DEADLINE_EXCEEDED &&
              peer.error.contains("endpoint took over 1800 s") &&
              !peer.error.contains("GRPARSE_VLM_CONVERT"),
          "the peer's own timeout keeps the peer's words: " + peer.error);
}

int main() {
  return grparse_test::run_test_main("vlm-convert-test", "all checks passed", {
      verify_page_fragment_is_moved_out_of_its_event,
      verify_apply_maps_granite_docling_and_raw_api_url,
      verify_response_formats_cover_docling_and_reach_the_collector,
      verify_section_header_levels_normalize_like_docling,
      verify_raw_heading_formats_normalize_the_converted_document,
      verify_vlm_stop_reason_classifies_like_docling,
      verify_type_generation_stop_reasons_walks_the_document,
      verify_repetition_stop_reason_is_apart_from_the_streaming_flag,
      verify_no_map_in_document_reaches_a_generation_source,
      verify_convert_rasters_dials_and_merges,
      verify_a_repetition_stop_merges_typed_and_reported,
      verify_missing_target_is_failed_precondition,
      verify_abort_cancels_the_stream,
      verify_cancel_and_deadline_stop_before_rendering,
      verify_cancel_after_upload_ends_the_read,
      verify_answers_are_read_while_pages_go_out,
      verify_a_stream_without_its_trailer_is_not_a_finished_convert,
      verify_sent_pages_without_an_answer_are_reported_by_page,
      verify_trailer_counts_are_reconciled_with_what_arrived,
      verify_raw_page_text_is_kept_and_typed,
      verify_an_oversized_page_fails_alone_and_typed,
      verify_an_answer_for_no_sent_page_is_refused,
      verify_cancel_reaches_a_stalled_render,
      verify_cancel_reaches_a_hung_open,
      verify_endpoints_lazy_channel,
      verify_granite_v2_and_doclang_tasks_reach_the_peer,
      verify_a_page_with_an_invalid_table_cell_fails_that_page,
      verify_leg_budget_scales_with_the_page_span,
      verify_a_slow_serial_peer_fits_its_page_budget,
      verify_a_timed_out_leg_names_the_limit_that_ended_it,
  });
}
