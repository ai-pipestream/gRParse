#include "grparse/vlm_convert.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>
#include <opencv2/imgcodecs.hpp>

#include "ai/pipestream/vlm/v1/vlm_convert.grpc.pb.h"
#include "collectors/collector_support.h"
#include "grparse/document_merge.h"
#include "grparse/in_memory_document.h"
#include "grparse/in_page_order.h"
#include "grparse/page_previews.h"
#include "grparse/page_source_watch.h"
#include "grparse/table_cell_offsets.h"
#include "grparse/track_validation.h"
#include "vlm_custom_options.h"

namespace grparse {
namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace vlmv1 = ai::pipestream::vlm::v1;
namespace parsev1 = ai::pipestream::parse::v1;

void type_stop_reasons_in(google::protobuf::Message* message) {
  if (auto* generation = dynamic_cast<docv1::GenerationSource*>(message)) {
    if (generation->stop_reason() == docv1::VLM_STOP_REASON_UNSPECIFIED &&
        generation->has_finish_reason()) {
      generation->set_stop_reason(vlm_stop_reason(generation->finish_reason()));
    }
    return;
  }
  const google::protobuf::Descriptor* descriptor = message->GetDescriptor();
  const google::protobuf::Reflection* reflection = message->GetReflection();
  for (int index = 0; index < descriptor->field_count(); ++index) {
    const google::protobuf::FieldDescriptor* field = descriptor->field(index);
    if (field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE || field->is_map()) {
      continue;
    }
    if (field->is_repeated()) {
      const int size = reflection->FieldSize(*message, field);
      for (int item = 0; item < size; ++item) {
        type_stop_reasons_in(reflection->MutableRepeatedMessage(message, field, item));
      }
    } else if (reflection->HasField(*message, field)) {
      type_stop_reasons_in(reflection->MutableMessage(message, field));
    }
  }
}

vlmv1::VlmPreset preset_for(parsev1::VlmModelType model) {
  switch (model) {
    case parsev1::VLM_MODEL_TYPE_SMOLDOCLING:
      return vlmv1::VLM_PRESET_SMOLDOCLING;
    case parsev1::VLM_MODEL_TYPE_GRANITEDOCLING:
      return vlmv1::VLM_PRESET_GRANITE_DOCLING;
    case parsev1::VLM_MODEL_TYPE_GOT_OCR_2:
      return vlmv1::VLM_PRESET_GOT_OCR_2;
    case parsev1::VLM_MODEL_TYPE_GRANITE_VISION:
      return vlmv1::VLM_PRESET_GRANITE_VISION;
    case parsev1::VLM_MODEL_TYPE_DEEPSEEKOCR_OLLAMA:
      return vlmv1::VLM_PRESET_DEEPSEEK_OCR;
    case parsev1::VLM_MODEL_TYPE_NANONETS_OCR2:
      return vlmv1::VLM_PRESET_NANONETS_OCR2;
    case parsev1::VLM_MODEL_TYPE_GLMOCR:
      return vlmv1::VLM_PRESET_GLM_OCR;
    case parsev1::VLM_MODEL_TYPE_LIGHTONOCR:
      return vlmv1::VLM_PRESET_LIGHTON_OCR;
    case parsev1::VLM_MODEL_TYPE_UNSPECIFIED:
      return vlmv1::VLM_PRESET_UNSPECIFIED;
    default:
      // vLLM / Ollama / LM Studio variants and anything else: open vocabulary.
      return vlmv1::VLM_PRESET_RAW;
  }
}

std::string raw_name_for(parsev1::VlmModelType model) {
  const std::string name = parsev1::VlmModelType_Name(model);
  return name.empty() ? std::to_string(static_cast<int>(model)) : name;
}

// "vlm convert: page 3: PAGE_WARNING_CODE_TABLE_TRUNCATED: <detail> (#/tables/0)".
// A code this build does not know yet prints as its number. The ref is in
// the page fragment's ref space, before the merge renumbers it.
std::string page_warning_text(uint32_t page_no, const vlmv1::PageWarning& warning) {
  std::string code = vlmv1::PageWarningCode_Name(warning.code());
  if (code.empty()) code = "page warning " + std::to_string(static_cast<int>(warning.code()));
  std::string text = "vlm convert: page " + std::to_string(page_no) + ": " + code;
  if (!warning.message().empty()) text += ": " + warning.message();
  if (!warning.ref().empty()) text += " (" + warning.ref() + ")";
  return text;
}

// What a consumer can rely on for each of the peer's own page warning codes.
// A table cut to the peer's row and cell caps keeps its leading rows and
// nothing after them: that is the collector-limit code, not the
// table-structure model's cut-off, whose remaining cells come from line
// geometry. A code this build does not know keeps the peer's words alone.
docv1::WarningCode warning_code_for(vlmv1::PageWarningCode code) {
  switch (code) {
    case vlmv1::PAGE_WARNING_CODE_TABLE_TRUNCATED:
      return docv1::WARNING_CODE_SOURCE_CONTENT_TRUNCATED;
    case vlmv1::PAGE_WARNING_CODE_TABLE_GRID_OMITTED:
      return docv1::WARNING_CODE_TABLE_GRID_OMITTED;
    case vlmv1::PAGE_WARNING_CODE_PICTURE_IMAGES_SKIPPED:
      return docv1::WARNING_CODE_PICTURE_IMAGES_SKIPPED;
    case vlmv1::PAGE_WARNING_CODE_NEMOTRON_PASS_INCOMPLETE:
      return docv1::WARNING_CODE_PAGE_PASS_INCOMPLETE;
    default:
      return docv1::WARNING_CODE_UNSPECIFIED;
  }
}

// What a page the peer answered with PageRaw is reported as. A page the peer
// refused for its size was never sent to the model: no model call failed,
// and the caller is told so by a code of its own. Every other PageRaw is
// told apart by what it carries: the model's output that could not be
// mapped, or no output at all.
docv1::WarningCode warning_code_for(const vlmv1::PageRaw& raw) {
  switch (raw.error_code()) {
    case vlmv1::PAGE_ERROR_CODE_PAGE_TOO_LARGE:
      return docv1::WARNING_CODE_PAGE_TOO_LARGE;
    default:
      return raw.text().empty() ? docv1::WARNING_CODE_PAGE_MODEL_CALL_FAILED
                                : docv1::WARNING_CODE_PAGE_OUTPUT_UNMAPPED;
  }
}

docv1::CollectorSource vlm_claimant() {
  docv1::CollectorSource source;
  source.set_collector("vlm-convert");
  return source;
}

}  // namespace

docv1::VlmStopReason vlm_stop_reason(std::string_view finish_reason) {
  if (finish_reason == "length") return docv1::VLM_STOP_REASON_LENGTH;
  if (finish_reason == "stop_sequence") return docv1::VLM_STOP_REASON_STOP_SEQUENCE;
  if (finish_reason == "end_of_sequence" || finish_reason == "stop" ||
      finish_reason == "tool_calls") {
    return docv1::VLM_STOP_REASON_END_OF_SEQUENCE;
  }
  if (finish_reason == "content_filter") return docv1::VLM_STOP_REASON_CONTENT_FILTERED;
  // vLLM's repetition detection (docling #5621); a partial conversion.
  if (finish_reason == "repetition") return docv1::VLM_STOP_REASON_REPETITION;
  if (finish_reason == "inference_error") return docv1::VLM_STOP_REASON_INFERENCE_ERROR;
  return docv1::VLM_STOP_REASON_UNSPECIFIED;
}

void type_generation_stop_reasons(docv1::Document* document) { type_stop_reasons_in(document); }

docv1::Document take_page_fragment(vlmv1::PageDocument* page) {
  return std::move(*page->mutable_document());
}

namespace {

struct ResponseFormatName {
  parsev1::ResponseFormat format;
  std::string_view name;
};

// docling's ResponseFormat values (docling 2.142.1), in its declaration order.
constexpr ResponseFormatName kResponseFormatNames[] = {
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

}  // namespace

std::optional<std::string_view> response_format_name(parsev1::ResponseFormat format) {
  for (const ResponseFormatName& entry : kResponseFormatNames) {
    if (entry.format == format) return entry.name;
  }
  return std::nullopt;
}

std::optional<parsev1::ResponseFormat> response_format_from_name(std::string_view name) {
  for (const ResponseFormatName& entry : kResponseFormatNames) {
    if (entry.name == name) return entry.format;
  }
  return std::nullopt;
}

std::optional<vlmv1::ResponseFormat> vlm_collector_response_format(
    parsev1::ResponseFormat format) {
  switch (format) {
    case parsev1::RESPONSE_FORMAT_DOCTAGS: return vlmv1::RESPONSE_FORMAT_DOCTAGS;
    case parsev1::RESPONSE_FORMAT_MARKDOWN: return vlmv1::RESPONSE_FORMAT_MARKDOWN;
    case parsev1::RESPONSE_FORMAT_HTML: return vlmv1::RESPONSE_FORMAT_HTML;
    case parsev1::RESPONSE_FORMAT_OTSL: return vlmv1::RESPONSE_FORMAT_OTSL;
    case parsev1::RESPONSE_FORMAT_PLAINTEXT: return vlmv1::RESPONSE_FORMAT_PLAINTEXT;
    case parsev1::RESPONSE_FORMAT_DOCLANG: return vlmv1::RESPONSE_FORMAT_DOCLANG;
    case parsev1::RESPONSE_FORMAT_DEEPSEEKOCR_MARKDOWN:
      return vlmv1::RESPONSE_FORMAT_DEEPSEEKOCR_MARKDOWN;
    case parsev1::RESPONSE_FORMAT_UNLIMITED_OCR_MARKDOWN:
      return vlmv1::RESPONSE_FORMAT_UNLIMITED_OCR_MARKDOWN;
    case parsev1::RESPONSE_FORMAT_CHANDRA_HTML: return vlmv1::RESPONSE_FORMAT_CHANDRA_HTML;
    case parsev1::RESPONSE_FORMAT_DOTS_JSON: return vlmv1::RESPONSE_FORMAT_DOTS_JSON;
    case parsev1::RESPONSE_FORMAT_NEMOTRON_PARSE_V2:
      return vlmv1::RESPONSE_FORMAT_NEMOTRON_PARSE_V2;
    case parsev1::RESPONSE_FORMAT_NEMOTRON_PARSE_V3_5:
      return vlmv1::RESPONSE_FORMAT_NEMOTRON_PARSE_V3_5;
    // MinerU2 is a two-pass protocol the collector does not drive; the
    // option is refused NOT_IMPLEMENTED by field before any page is sent.
    default: return std::nullopt;
  }
}

void apply_vlm_convert_options(const parsev1::ConvertDocumentOptions& convert,
                               VlmConvertOptions* options) {
  if (options == nullptr) return;
  // docling's VlmConvertOptions as a custom config: the spec's repo is the
  // model (VlmModelSpec.get_repo_id with no engine override), its prompt the
  // prompt, and scale the image scale. Any explicit selection below (model,
  // local, api, preset) still wins.
  if (convert.has_vlm_pipeline_custom_config()) {
    const auto& custom = convert.vlm_pipeline_custom_config();
    if (!custom.model_spec().default_repo_id().empty()) {
      options->preset = vlmv1::VLM_PRESET_RAW;
      options->preset_raw = custom.model_spec().default_repo_id();
    }
    if (custom.model_spec().has_prompt() && !custom.model_spec().prompt().empty()) {
      options->prompt = custom.model_spec().prompt();
    }
    if (custom.has_scale() && custom.scale() > 0.0) options->scale = custom.scale();
    if (custom.has_nemotron_parse()) {
      options->nemotron_parse = collector_nemotron_parse(custom.nemotron_parse());
    }
    // docling VlmConvertOptions.page_prompt: a task list replaces the model
    // spec's prompt with "<doclang> [<task>, ...]"; None keeps the spec's.
    // The typed DocLangOptions message also rides ConvertOptions.doclang.
    if (custom.has_doclang()) {
      options->doclang = collector_doclang(custom.doclang());
      if (const auto tasks = doclang_tasks(custom.doclang()); tasks.has_value()) {
        options->prompt = doclang_prompt(*tasks);
      }
    }
  }
  if (convert.has_vlm_pipeline_model() &&
      convert.vlm_pipeline_model() != parsev1::VLM_MODEL_TYPE_UNSPECIFIED) {
    options->preset = preset_for(convert.vlm_pipeline_model());
    if (options->preset == vlmv1::VLM_PRESET_RAW) {
      options->preset_raw = raw_name_for(convert.vlm_pipeline_model());
    }
  }
  if (convert.has_vlm_pipeline_model_local()) {
    const auto& local = convert.vlm_pipeline_model_local();
    if (local.has_repo_id() && !local.repo_id().empty()) {
      options->preset = vlmv1::VLM_PRESET_RAW;
      options->preset_raw = local.repo_id();
    }
    if (local.has_scale() && local.scale() > 0.0) {
      options->scale = local.scale();
    }
  }
  if (convert.has_vlm_pipeline_model_api()) {
    const auto& api = convert.vlm_pipeline_model_api();
    if (api.has_url() && !api.url().empty()) {
      if (api.url().starts_with("http://") || api.url().starts_with("https://")) {
        options->endpoint = api.url();
      } else {
        options->preset = vlmv1::VLM_PRESET_RAW;
        options->preset_raw = api.url();
      }
    }
    if (api.has_scale() && api.scale() > 0.0 && options->scale <= 0.0) {
      options->scale = api.scale();
    }
  }
  std::optional<parsev1::ResponseFormat> format;
  if (convert.has_vlm_pipeline_model_local()) {
    format = named_response_format(convert.vlm_pipeline_model_local());
  } else if (convert.has_vlm_pipeline_model_api()) {
    format = named_response_format(convert.vlm_pipeline_model_api());
  }
  if (!format.has_value() && convert.has_vlm_pipeline_custom_config()) {
    format = named_response_format(convert.vlm_pipeline_custom_config().model_spec());
  }
  if (format.has_value()) {
    if (const auto collector = vlm_collector_response_format(*format); collector.has_value()) {
      options->response_format = *collector;
      // docling's spelling rides along for the collector to check against
      // the typed value (ConvertOptions.response_format_raw).
      options->response_format_raw = std::string(response_format_name(*format).value_or(""));
    }
  }
  // A preset (typed at field 77, or a docling id at field 30) is forwarded
  // by its docling id, except the presets docling serves from a model
  // repository the collector has no preset for (Granite Docling v2): those
  // go as the repo id with the preset's response format and page prompt. A
  // prompt already set (a doclang task list) is kept. An id the enum does
  // not have is forwarded verbatim as the model name. When no VLM model,
  // preset, local/api override, or custom config is set (or when
  // vlm_pipeline_preset is "default"), match docling#5693 / docling-serve#802
  // by defaulting to Granite-Docling v2 500m.
  std::optional<parsev1::VlmPipelinePreset> preset = selected_vlm_pipeline_preset(convert);
  const bool explicit_preset_string =
      convert.has_vlm_pipeline_preset() && !convert.vlm_pipeline_preset().empty();
  const bool default_alias =
      !preset.has_value() && explicit_preset_string && convert.vlm_pipeline_preset() == "default";
  const bool no_vlm_selection =
      !preset.has_value() && !explicit_preset_string &&
      options->preset == vlmv1::VLM_PRESET_UNSPECIFIED && options->preset_raw.empty() &&
      (!convert.has_vlm_pipeline_model() ||
       convert.vlm_pipeline_model() == parsev1::VLM_MODEL_TYPE_UNSPECIFIED) &&
      !convert.has_vlm_pipeline_model_local() && !convert.has_vlm_pipeline_model_api() &&
      !convert.has_vlm_pipeline_custom_config();
  if (default_alias || no_vlm_selection) {
    preset = parsev1::VLM_PIPELINE_PRESET_GRANITE_DOCLING_V2_500M;
  }
  if (const auto model = preset ? vlm_preset_model(*preset) : std::nullopt; model.has_value()) {
    options->preset = model->collector_preset;
    options->preset_raw = std::string(model->repo_id);
    if (const auto collector = vlm_collector_response_format(model->response_format);
        collector.has_value()) {
      options->response_format = *collector;
      options->response_format_raw =
          std::string(response_format_name(model->response_format).value_or(""));
    }
    if (options->prompt.empty()) options->prompt = std::string(model->prompt);
  } else if (preset.has_value()) {
    options->preset = vlmv1::VLM_PRESET_RAW;
    options->preset_raw = std::string(vlm_pipeline_preset_id(*preset).value_or(""));
  } else if (explicit_preset_string) {
    options->preset = vlmv1::VLM_PRESET_RAW;
    options->preset_raw = convert.vlm_pipeline_preset();
  }
  if (convert.has_images_scale() && convert.images_scale() > 0.0) {
    options->scale = convert.images_scale();
  }
  if (convert.has_render_scale() && convert.render_scale() > 0.0) {
    options->render_dpi = convert.render_scale() * 72.0;
    if (options->scale <= 0.0) options->scale = convert.render_scale();
  }
  if (convert.has_abort_on_error()) options->abort_on_error = convert.abort_on_error();
  if (convert.has_page_range()) {
    options->page_range =
        std::make_pair(convert.page_range().start(), convert.page_range().end());
  }
}

std::chrono::milliseconds vlm_leg_budget(const VlmConvertOptions& options, int pages) {
  const std::chrono::milliseconds ceiling = options.timeout;
  if (pages <= 0 || options.page_timeout.count() <= 0) return ceiling;
  // Compared by division first, so a long span cannot overflow the product.
  if (options.page_timeout.count() > ceiling.count() / pages) return ceiling;
  return std::min(ceiling, options.page_timeout * pages);
}

namespace {

// A millisecond length as seconds for an error message: "360 s", "0.25 s".
std::string seconds_text(std::chrono::milliseconds length) {
  const long long ms = length.count();
  std::string text = std::to_string(ms / 1000);
  if (const long long rest = ms % 1000; rest != 0) {
    std::string fraction = std::to_string(1000 + rest).substr(1);
    while (fraction.back() == '0') fraction.pop_back();
    text += "." + fraction;
  }
  return text + " s";
}

// Why the leg's stream ran out of time, naming the limit that ended it.
std::string leg_timeout_error(const VlmConvertOptions& options, int span_pages,
                              std::chrono::milliseconds budget, bool leg_budget_binds) {
  if (!leg_budget_binds) {
    return "vlm convert: the request's deadline passed before the leg finished";
  }
  const std::string per_page = seconds_text(options.page_timeout) +
                               " a page (GRPARSE_VLM_CONVERT_PAGE_TIMEOUT_MS)";
  const std::string ceiling =
      seconds_text(options.timeout) + " for the leg (GRPARSE_VLM_CONVERT_TIMEOUT_MS)";
  // page_timeout * span_pages > timeout, without forming the product.
  const bool ceiling_binds = span_pages > 0 &&
                             options.page_timeout.count() > options.timeout.count() / span_pages;
  return "vlm convert: the leg ran out of its " + seconds_text(budget) + " budget for " +
         std::to_string(span_pages) + (span_pages == 1 ? " page" : " pages") + " (" +
         (ceiling_binds ? ceiling + ", which caps " + per_page
                        : per_page + ", capped at " + ceiling) +
         ")";
}

}  // namespace

VlmConvertReport convert_vlm_pages(const std::shared_ptr<grpc::Channel>& channel,
                                   const VlmConvertOptions& options,
                                   std::shared_ptr<const std::string> bytes, bool pdf,
                                   docv1::Document* document,
                                   CollectorDeadline inbound_deadline,
                                   const std::function<bool()>& cancelled) {
  VlmConvertReport report;
  if (document == nullptr || bytes == nullptr) {
    report.error = "vlm convert: missing document or bytes";
    report.code = grpc::StatusCode::INVALID_ARGUMENT;
    return report;
  }
  if (channel == nullptr || !options.enabled()) {
    report.error = "vlm convert: grpc-vlm-convert is not configured "
                   "(GRPARSE_VLM_CONVERT_TARGET)";
    report.code = grpc::StatusCode::FAILED_PRECONDITION;
    return report;
  }

  const double dpi = options.render_dpi > 0.0 ? options.render_dpi : kDefaultRenderDpi;
  std::shared_ptr<PageSource> source;
  try {
    // A PDF makes its opening backend call on first use, after the watch
    // below has tied the source to this request.
    source = open_in_memory_document(std::move(bytes), pdf, dpi, SourceOpening::kOnFirstUse);
  } catch (const PdfBackendNotConfigured& ex) {
    report.error = std::string("vlm convert: ") + ex.what();
    report.code = grpc::StatusCode::FAILED_PRECONDITION;
    return report;
  } catch (const std::exception& ex) {
    report.error = std::string("vlm convert: could not open document: ") + ex.what();
    report.code = grpc::StatusCode::INVALID_ARGUMENT;
    return report;
  }
  if (!source) {
    report.error = "vlm convert: document has no pages";
    report.code = grpc::StatusCode::INVALID_ARGUMENT;
    return report;
  }

  // The source's backend calls end with the request: they run no later than
  // its deadline, and a call in flight (the opening Probe included) is
  // cancelled once the caller goes.
  const PageSourceWatch source_watch(source, inbound_deadline, [&cancelled, inbound_deadline] {
    return (cancelled && cancelled()) || std::chrono::system_clock::now() >= inbound_deadline;
  });

  int page_count = 0;
  try {
    page_count = source->page_count();
  } catch (const std::exception& ex) {
    if (cancelled && cancelled()) {
      report.error = "vlm convert: request cancelled";
      report.code = grpc::StatusCode::CANCELLED;
    } else if (std::chrono::system_clock::now() >= inbound_deadline) {
      report.error = "vlm convert: deadline exceeded while opening the document";
      report.code = grpc::StatusCode::DEADLINE_EXCEEDED;
    } else {
      report.error = std::string("vlm convert: could not open document: ") + ex.what();
      report.code = grpc::StatusCode::INVALID_ARGUMENT;
    }
    return report;
  }
  if (page_count <= 0) {
    report.error = "vlm convert: document has no pages";
    report.code = grpc::StatusCode::INVALID_ARGUMENT;
    return report;
  }

  int first = 1;
  int last = page_count;
  if (options.page_range.has_value()) {
    first = options.page_range->first;
    last = options.page_range->second;
    if (first < 1 || last < first) {
      report.error = "vlm convert: page_range must be a 1-indexed inclusive span";
      report.code = grpc::StatusCode::INVALID_ARGUMENT;
      return report;
    }
    if (first > page_count) {
      report.error = "vlm convert: page_range start is past the end of the document";
      report.code = grpc::StatusCode::INVALID_ARGUMENT;
      return report;
    }
    if (last > page_count) last = page_count;
  }
  // The leg's time is set by the span it will send: page_timeout for each
  // page, up to the ceiling. It starts when the stream opens.
  const int span_pages = last - first + 1;
  const std::chrono::milliseconds budget = vlm_leg_budget(options, span_pages);
  // The instant the open stream must end by, and whether the budget rather
  // than the request's deadline set it. Until the stream opens the request's
  // deadline is the only one.
  CollectorDeadline stream_deadline = inbound_deadline;
  bool leg_budget_binds = false;
  const auto timeout_error = [&] {
    return leg_timeout_error(options, span_pages, budget, leg_budget_binds);
  };

  // Pages render, encode and go out one at a time, so memory holds one page's
  // raster and PNG, not the whole document's. The stream opens on the first
  // page that encodes: a document with nothing to send never dials the peer.
  auto stub = vlmv1::VlmConvertService::NewStub(channel);
  grpc::ClientContext context;
  std::unique_ptr<grpc::ClientReaderWriter<vlmv1::ConvertPagesRequest,
                                           vlmv1::ConvertPagesResponse>>
      stream;
  // Cancels the open stream once the caller is gone, through the write
  // phase and the read loop alike, like every other collector's call.
  std::optional<CancelWatch> watch;
  // The responses are read on their own thread while pages still go out: a
  // peer that answers as it converts stops reading once its response channel
  // and this client's receive window are full, and an upload that sent every
  // page before reading would stall against it until the deadline. Only the
  // reader touches `document` and `answers` until it is joined.
  struct Answers {
    int pages_ok = 0;
    int pages_failed = 0;
    // Page documents the peer sent as answers and this side refused (an
    // invalid TableCell); counted in pages_failed, and in the peer's ok count.
    int pages_rejected = 0;
    // The outcome of every page the peer answered, by page number.
    std::map<int, VlmPageOutcome> outcomes;
    std::vector<Warning> warnings;
    // The trailer, once it has arrived.
    std::optional<vlmv1::ConvertComplete> complete;
    std::optional<std::string> abort_error;
    // An answer the contract does not allow; it ends the leg.
    std::optional<std::string> protocol_error;
  } answers;
  // What an answered page adds to the document: its fragment, or, for a page
  // the peer could not map, the model's output as a generation trace. A peer
  // that converts several pages at once answers them as they finish, so the
  // pages go through `page_order` and reach the document in page order, not
  // in the order they completed. The reader settles pages as they arrive;
  // join_reader hands out what is still held behind a page that never was
  // answered.
  using PageYield = std::variant<docv1::Document, docv1::GenerationTrace>;
  InPageOrder<PageYield> page_order(first);
  const docv1::CollectorSource claimant = vlm_claimant();
  const auto add_to_document = [&](int, PageYield yield) {
    if (auto* fragment = std::get_if<docv1::Document>(&yield)) {
      merge_documents(std::move(*fragment), document, claimant);
    } else {
      *document->add_generation_traces() = std::move(std::get<docv1::GenerationTrace>(yield));
    }
  };
  std::atomic<bool> reader_aborted{false};
  std::thread reader;
  const auto join_reader = [&] {
    if (reader.joinable()) reader.join();
    page_order.flush(add_to_document);
  };
  // A return that leaves the reader running cancels the call first, so the
  // reader cannot stay blocked.
  struct ReaderGuard {
    grpc::ClientContext& context;
    std::thread& reader;
    ~ReaderGuard() {
      if (!reader.joinable()) return;
      context.TryCancel();
      reader.join();
    }
  } reader_guard{context, reader};
  const auto start_reader = [&] {
    reader = std::thread([&] {
      // Each sent page is answered once. A second answer would merge the
      // page twice, and an answer for a page outside the span sent belongs
      // to no page of this document, so either ends the call.
      const auto claim_page = [&](uint32_t page_no) {
        std::string why;
        if (page_no < static_cast<uint32_t>(first) || page_no > static_cast<uint32_t>(last)) {
          why = " was not sent";
        } else if (answers.outcomes.contains(static_cast<int>(page_no))) {
          why = " was answered twice";
        } else {
          return true;
        }
        answers.protocol_error = "vlm convert: page " + std::to_string(page_no) + why;
        reader_aborted.store(true);
        context.TryCancel();
        return false;
      };
      const auto on_event = [&](vlmv1::ConvertPagesResponse& event) {
        if (event.has_page_document()) {
          const vlmv1::PageDocument& page = event.page_document();
          if (!claim_page(page.page_no())) return;
          const int page_no = static_cast<int>(page.page_no());
          // A fragment cut to a server cap still merges; the cut is
          // reported beside it, typed and by page. The fragment's own ref
          // stays in the words: the merge below renumbers it, so it is not
          // a self_ref of the merged document.
          for (const vlmv1::PageWarning& warning : page.warnings()) {
            answers.warnings.push_back(Warning(warning_code_for(warning.code()),
                                               page_warning_text(page.page_no(), warning))
                                           .on_page(page_no));
          }
          // A fragment with a negative or inverted TableCell offset is not
          // a document docling-core accepts (#887): the page fails, typed,
          // and nothing of it merges.
          if (auto invalid = table_cell_offset_error(page.document())) {
            ++answers.pages_failed;
            ++answers.pages_rejected;
            answers.warnings.push_back(
                Warning(docv1::WARNING_CODE_PAGE_OUTPUT_UNMAPPED,
                        "vlm convert: page " + std::to_string(page_no) +
                            ": invalid TableCell: " + *invalid)
                    .on_page(page_no));
            answers.outcomes[page_no] = {.page_no = page_no,
                                         .status = VlmPageStatus::kFailed,
                                         .error = "invalid TableCell: " + *invalid,
                                         .raw_text = {},
                                         .error_code = vlmv1::PAGE_ERROR_CODE_UNSPECIFIED};
            page_order.settle(page_no, std::nullopt, add_to_document);
            if (options.abort_on_error && !answers.abort_error.has_value()) {
              answers.abort_error = answers.warnings.back().message;
              reader_aborted.store(true);
              context.TryCancel();
            }
            return;
          }
          if (auto invalid = track_validation_error(page.document())) {
            ++answers.pages_failed;
            ++answers.pages_rejected;
            answers.warnings.push_back(
                Warning(docv1::WARNING_CODE_PAGE_OUTPUT_UNMAPPED,
                        "vlm convert: page " + std::to_string(page_no) +
                            ": invalid track: " + *invalid)
                    .on_page(page_no));
            answers.outcomes[page_no] = {.page_no = page_no,
                                         .status = VlmPageStatus::kFailed,
                                         .error = "invalid track: " + *invalid,
                                         .raw_text = {},
                                         .error_code = vlmv1::PAGE_ERROR_CODE_UNSPECIFIED};
            page_order.settle(page_no, std::nullopt, add_to_document);
            if (options.abort_on_error && !answers.abort_error.has_value()) {
              answers.abort_error = answers.warnings.back().message;
              reader_aborted.store(true);
              context.TryCancel();
            }
            return;
          }
          docv1::Document fragment = take_page_fragment(event.mutable_page_document());
          type_generation_stop_reasons(&fragment);
          page_order.settle(page_no, PageYield(std::move(fragment)), add_to_document);
          ++answers.pages_ok;
          answers.outcomes[page_no] = {.page_no = page_no,
                                       .status = VlmPageStatus::kOk,
                                       .error = {},
                                       .raw_text = {},
                                       .error_code = vlmv1::PAGE_ERROR_CODE_UNSPECIFIED};
        } else if (event.has_page_raw()) {
          vlmv1::PageRaw* raw = event.mutable_page_raw();
          if (!claim_page(raw->page_no())) return;
          const int page_no = static_cast<int>(raw->page_no());
          ++answers.pages_failed;
          const vlmv1::PageErrorCode error_code = raw->error_code();
          std::string detail = "vlm convert: page " + std::to_string(page_no) +
                               (error_code == vlmv1::PAGE_ERROR_CODE_PAGE_TOO_LARGE
                                    ? " is over the peer's page size cap and was not read"
                                    : " raw");
          if (!raw->error().empty()) detail += ": " + raw->error();
          else if (!raw->text().empty()) detail += " (unmapped text)";
          // The peer's typed reason picks the code: an oversized page is
          // one the model never saw, any other failure is a model call that
          // failed or an answer that could not be mapped.
          answers.warnings.push_back(
              Warning(warning_code_for(*raw), std::move(detail)).on_page(page_no));
          if (raw->text().empty()) {
            // There is no model output for the page, and the peer's own
            // words are all there is to pass on.
            page_order.settle(page_no, std::nullopt, add_to_document);
          } else {
            // The model answered and the peer could not map it. Its output
            // is still the model's reading of the page, so it is kept
            // whole as the page's generation trace instead of dropped.
            docv1::GenerationTrace trace;
            trace.set_page_no(page_no);
            trace.set_text(raw->text());
            *trace.mutable_source() = claimant;
            page_order.settle(page_no, PageYield(std::move(trace)), add_to_document);
          }
          answers.outcomes[page_no] = {.page_no = page_no,
                                       .status = VlmPageStatus::kFailed,
                                       .error = std::move(*raw->mutable_error()),
                                       .raw_text = std::move(*raw->mutable_text()),
                                       .error_code = error_code};
          if (options.abort_on_error && !answers.abort_error.has_value()) {
            answers.abort_error = answers.warnings.back().message;
            reader_aborted.store(true);
            context.TryCancel();
          }
        } else if (event.has_complete()) {
          answers.complete = event.complete();
        }
      };
      vlmv1::ConvertPagesResponse event;
      while (stream->Read(&event)) {
        // Once an answer has been refused the call is cancelled; events
        // already in flight are read off and dropped.
        if (!answers.protocol_error.has_value()) on_event(event);
        event.Clear();
      }
    });
  };
  vlmv1::ConvertPagesRequest frame;
  bool written = true;
  // The pages the peer was sent, in order: what its answers are held to.
  std::vector<int> sent_pages;
  // Ends the dial early: the peer is told to stop before Finish, which would
  // otherwise wait for it to finish streaming.
  const auto abandon = [&](grpc::StatusCode code, std::string error) {
    report.error = std::move(error);
    report.code = code;
    if (stream) {
      context.TryCancel();
      join_reader();
      const grpc::Status ignored = stream->Finish();
      (void)ignored;
    }
    return report;
  };
  for (int page_no = first; page_no <= last && written && !reader_aborted.load(); ++page_no) {
    if (cancelled && cancelled()) {
      return abandon(grpc::StatusCode::CANCELLED, "vlm convert: request cancelled");
    }
    if (std::chrono::system_clock::now() >= stream_deadline) {
      return abandon(grpc::StatusCode::DEADLINE_EXCEEDED,
                     stream ? timeout_error() + "; page " + std::to_string(page_no) +
                                  " was not sent"
                            : "vlm convert: deadline exceeded before page " +
                                  std::to_string(page_no));
    }
    cv::Mat raster;
    try {
      raster = source->render_page(page_no);
    } catch (const std::exception& ex) {
      report.warnings.push_back("vlm convert: page " + std::to_string(page_no) +
                                " render failed: " + ex.what());
      if (options.abort_on_error) {
        return abandon(grpc::StatusCode::INTERNAL, report.warnings.back().message);
      }
      continue;
    }
    if (raster.empty()) {
      report.warnings.push_back("vlm convert: page " + std::to_string(page_no) +
                                " rendered empty");
      if (options.abort_on_error) {
        return abandon(grpc::StatusCode::INTERNAL, report.warnings.back().message);
      }
      continue;
    }
    std::vector<unsigned char> png;
    if (!cv::imencode(".png", raster, png, kPngEncodeParams)) {
      report.warnings.push_back("vlm convert: page " + std::to_string(page_no) +
                                " PNG encode failed");
      if (options.abort_on_error) {
        return abandon(grpc::StatusCode::INTERNAL, report.warnings.back().message);
      }
      continue;
    }
    if (!stream) {
      stream_deadline = capped_collector_deadline(inbound_deadline, budget);
      leg_budget_binds = stream_deadline < inbound_deadline;
      context.set_deadline(stream_deadline);
      context.set_wait_for_ready(false);
      stream = stub->ConvertPages(&context);
      watch.emplace(context, cancelled);
      vlmv1::ConvertOptions* request_options = frame.mutable_options();
      request_options->set_preset(options.preset);
      if (!options.preset_raw.empty()) request_options->set_preset_raw(options.preset_raw);
      request_options->set_response_format(options.response_format);
      if (!options.response_format_raw.empty()) {
        request_options->set_response_format_raw(options.response_format_raw);
      }
      if (!options.prompt.empty()) request_options->set_prompt(options.prompt);
      if (options.nemotron_parse) {
        *request_options->mutable_nemotron_parse() = *options.nemotron_parse;
      }
      if (options.doclang) {
        *request_options->mutable_doclang() = *options.doclang;
      }
      if (options.scale > 0.0) request_options->set_scale(options.scale);
      if (!options.endpoint.empty()) request_options->set_endpoint(options.endpoint);
      if (options.concurrency != 0) request_options->set_concurrency(options.concurrency);
      request_options->set_abort_on_error(options.abort_on_error);
      written = stream->Write(frame);
      if (!written) break;
      start_reader();
    }
    frame.Clear();
    vlmv1::PageImage* image = frame.mutable_page_image();
    image->set_png(reinterpret_cast<const char*>(png.data()), png.size());
    image->set_page_no(static_cast<uint32_t>(page_no));
    image->set_width(static_cast<uint32_t>(raster.cols));
    image->set_height(static_cast<uint32_t>(raster.rows));
    written = stream->Write(frame);
    if (written) {
      ++report.pages_sent;
      sent_pages.push_back(page_no);
    }
  }
  if (!stream) {
    report.error = "vlm convert: no pages could be rasterized";
    report.code = grpc::StatusCode::INTERNAL;
    return report;
  }
  stream->WritesDone();
  join_reader();
  const grpc::Status status = stream->Finish();
  report.pages_ok = answers.pages_ok;
  report.pages_failed = answers.pages_failed;
  // The reader raised its warnings as the answers arrived; like the pages,
  // they are reported by page, not by the order the peer finished in.
  std::ranges::stable_sort(answers.warnings, {},
                           [](const Warning& warning) { return warning.page_no.value_or(0); });
  for (Warning& warning : answers.warnings) report.warnings.push_back(std::move(warning));
  // Every sent page gets its outcome. What is left in answers.outcomes
  // afterwards was answered without having been sent.
  for (const int page_no : sent_pages) {
    if (auto answered = answers.outcomes.extract(page_no); !answered.empty()) {
      report.pages.push_back(std::move(answered.mapped()));
    } else {
      report.pages.push_back({.page_no = page_no,
                              .status = VlmPageStatus::kUnanswered,
                              .error = {},
                              .raw_text = {},
                              .error_code = vlmv1::PAGE_ERROR_CODE_UNSPECIFIED});
    }
  }
  const auto fail = [&report](grpc::StatusCode code, std::string error) {
    report.error = std::move(error);
    report.code = code;
    return report;
  };
  if (answers.abort_error.has_value()) {
    return fail(grpc::StatusCode::INTERNAL, std::move(*answers.abort_error));
  }
  if (answers.protocol_error.has_value()) {
    return fail(grpc::StatusCode::INTERNAL, std::move(*answers.protocol_error));
  }
  // This side's deadline ended the stream: the error names the limit that
  // ran out, not gRPC's bare "Deadline Exceeded". A DEADLINE_EXCEEDED the
  // peer returns while time is left is the peer's own and keeps its words.
  const bool out_of_time = status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED &&
                           std::chrono::system_clock::now() >= stream_deadline;
  if (out_of_time) {
    report.error = timeout_error() + "; " + std::to_string(report.pages_ok + report.pages_failed) +
                   " of " + std::to_string(report.pages_sent) + " sent pages were answered";
    report.code = grpc::StatusCode::DEADLINE_EXCEEDED;
    return report;
  }
  if (!written) {
    report.error = "vlm convert: failed to write ConvertPages stream: " + status.error_message();
    report.code = status.error_code() == grpc::StatusCode::OK ? grpc::StatusCode::UNAVAILABLE
                                                              : status.error_code();
    return report;
  }
  if (!status.ok()) {
    report.error = "vlm convert: ConvertPages failed: " + status.error_message();
    report.code = status.error_code();
    return report;
  }
  // gRPC calls a stream OK when the peer closed it cleanly, whatever it sent
  // first. Only the trailer says the peer finished what it was sent, so a
  // stream without one is not a conversion; the lighton leg holds its peer
  // to the same.
  if (!answers.complete.has_value()) {
    return fail(grpc::StatusCode::INTERNAL,
                "vlm convert: ConvertPages ended without its ConvertComplete trailer");
  }
  // A page inside the span whose render failed here never went out.
  if (!answers.outcomes.empty()) {
    return fail(grpc::StatusCode::INTERNAL,
                "vlm convert: page " + std::to_string(answers.outcomes.begin()->first) +
                    " was not sent");
  }
  // A sent page the finished stream never answered is missing from the
  // document: it is named by page, and under abort_on_error it fails the leg
  // the way a page the peer reported failed does.
  for (const VlmPageOutcome& page : report.pages) {
    if (page.status != VlmPageStatus::kUnanswered) continue;
    report.warnings.push_back(
        Warning(docv1::WARNING_CODE_PAGE_UNANSWERED,
                "vlm convert: page " + std::to_string(page.page_no) + ": not answered")
            .on_page(page.page_no));
    if (options.abort_on_error) {
      return fail(grpc::StatusCode::INTERNAL, report.warnings.back().message);
    }
  }
  // The trailer's own counts are held to the stream they close.
  const vlmv1::ConvertComplete& complete = *answers.complete;
  // A page document refused here is one the peer counted ok.
  if (complete.pages_started() != static_cast<uint32_t>(report.pages_sent) ||
      complete.pages_ok() != static_cast<uint32_t>(report.pages_ok + answers.pages_rejected) ||
      complete.pages_failed() !=
          static_cast<uint32_t>(report.pages_failed - answers.pages_rejected)) {
    report.warnings.push_back(Warning(
        docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH,
        "vlm convert: ConvertComplete counts " + std::to_string(complete.pages_started()) +
            " pages started, " + std::to_string(complete.pages_ok()) + " ok and " +
            std::to_string(complete.pages_failed()) + " failed; " +
            std::to_string(report.pages_sent) + " were sent, and " +
            std::to_string(report.pages_ok) + " page documents and " +
            std::to_string(report.pages_failed) + " page failures arrived"));
  }
  if (report.pages_ok == 0) {
    return fail(grpc::StatusCode::INTERNAL,
                report.warnings.empty() ? "vlm convert: peer returned no page documents"
                                        : report.warnings.front().message);
  }
  if (raw_heading_depth_format(options.response_format)) {
    normalize_section_header_levels(document);
  }
  report.success = true;
  return report;
}

bool raw_heading_depth_format(vlmv1::ResponseFormat format) {
  switch (format) {
    case vlmv1::RESPONSE_FORMAT_CHANDRA_HTML:
    case vlmv1::RESPONSE_FORMAT_DEEPSEEKOCR_MARKDOWN:
    case vlmv1::RESPONSE_FORMAT_DOTS_JSON:
    case vlmv1::RESPONSE_FORMAT_NEMOTRON_PARSE_V2:
    case vlmv1::RESPONSE_FORMAT_NEMOTRON_PARSE_V3_5:
    case vlmv1::RESPONSE_FORMAT_UNLIMITED_OCR_MARKDOWN:
      return true;
    default:
      return false;
  }
}

void normalize_section_header_levels(docv1::Document* document) {
  if (document == nullptr) return;
  for (const auto& item : document->texts()) {
    if (item.has_section_header() && item.section_header().level() <= 1) return;
  }
  for (auto& item : *document->mutable_texts()) {
    if (item.has_section_header()) {
      auto* header = item.mutable_section_header();
      header->set_level(header->level() - 1);
    }
  }
}

}  // namespace grparse
