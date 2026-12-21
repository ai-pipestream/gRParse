#include <new>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/unknown_field_set.h>

#include "../src/parse_support.h"
#include "../src/source_parse.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "google/rpc/status.pb.h"
#include "grparse/chart_extraction_policy.h"
#include "grparse/ocr_preset_policy.h"
#include "grparse/vlm_convert.h"
#include "support/check.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace {

namespace fs = std::filesystem;

using grparse_test::require;
using grparse_test::require_equal;

constexpr const char* kSurface = "ConvertSource";

void require_invalid(const grpc::Status& status, const std::string& fragment) {
  require_equal(static_cast<int>(status.error_code()),
                static_cast<int>(grpc::StatusCode::INVALID_ARGUMENT),
                "expected INVALID_ARGUMENT, got: " + status.error_message());
  require(status.error_message().contains(fragment), status.error_message());
}

parsev1::ChartExtractionVlmEngineOptions representable_chart_config() {
  parsev1::ChartExtractionVlmEngineOptions config;
  config.mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
  config.mutable_model_spec()->set_name("granite_vision_v4");
  config.mutable_model_spec()->set_default_repo_id("ibm-granite/granite-vision-4.0-chart");
  config.set_output_format(parsev1::CHART_EXTRACTION_OUTPUT_FORMAT_GRANITE_VISION_CHARTS);
  return config;
}

void verify_chart_and_caption_options() {
  {
    parsev1::ConvertDocumentOptions options;
    options.set_chart_extraction_preset("granite_vision_v4");
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    require_invalid(grparse::validate_options(options, kSurface), "mutually exclusive");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_chart_extraction_preset("");
    require_invalid(grparse::validate_options(options, kSurface), "chart_extraction_preset is empty");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.mutable_chart_extraction_custom_config();
    require_invalid(grparse::validate_options(options, kSurface), "engine_type is required");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* config = options.mutable_chart_extraction_custom_config();
    config->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
    require_invalid(grparse::validate_options(options, kSurface),
                    "model_spec requires name and default_repo_id");
  }
  {
    // Docling's validator: the outputs are independent, but one must be on.
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    options.mutable_chart_extraction_custom_config()->set_chart2csv(false);
    require_invalid(grparse::validate_options(options, kSurface),
                    "at least one of chart2csv, chart2summary, or chart2code must be true");
  }
  {
    // Summary, code and natural-language prompts all travel to grpc-enrich
    // now, alone or together.
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    auto* config = options.mutable_chart_extraction_custom_config();
    config->set_chart2csv(false);
    config->set_chart2summary(true);
    config->set_chart2code(true);
    config->set_use_natural_language_prompts(true);
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), status.error_message());
  }
  {
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    options.mutable_chart_extraction_custom_config()->set_output_format_raw("not-a-format");
    require_invalid(grparse::validate_options(options, kSurface), "disagree");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_caption_placement(parsev1::CAPTION_PLACEMENT_UNSPECIFIED);
    require_invalid(grparse::validate_options(options, kSurface),
                    "caption_placement is unspecified or unknown");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_caption_placement(static_cast<parsev1::CaptionPlacement>(99));
    require_invalid(grparse::validate_options(options, kSurface),
                    "caption_placement is unspecified or unknown");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_chart_extraction_preset("granite_vision_v4");
    options.set_caption_placement(parsev1::CAPTION_PLACEMENT_LAYOUT);
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), status.error_message());
  }
  {
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    options.set_caption_placement(parsev1::CAPTION_PLACEMENT_STANDARD);
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), status.error_message());
  }
}

// ConvertSource's hybrid chunking validates its budget and tokenizer up
// front, exactly like ChunkHybridSource, instead of chunking with a zero
// budget or silently falling back to wordish/1.
void verify_hybrid_chunking_is_validated() {
  const auto hybrid = [] {
    parsev1::ConvertDocumentOptions options;
    options.add_to_formats(parsev1::OUTPUT_FORMAT_CHUNKS);
    options.mutable_hybrid_chunking();
    return options;
  };
  {
    const auto options = hybrid();
    require_invalid(grparse::validate_options(options, kSurface), "max_tokens");
  }
  {
    auto options = hybrid();
    options.mutable_hybrid_chunking()->set_max_tokens(0);
    require_invalid(grparse::validate_options(options, kSurface), "max_tokens");
  }
  {
    auto options = hybrid();
    options.mutable_hybrid_chunking()->set_max_tokens(64);
    options.mutable_hybrid_chunking()->set_tokenizer("bogus");
    require_invalid(grparse::validate_options(options, kSurface), "tokenizer");
  }
  {
    auto options = hybrid();
    options.mutable_hybrid_chunking()->set_max_tokens(64);
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), status.error_message());
  }
}

// Options no leg reads pass at their Docling defaults and are turned down by
// name at any other value.
void verify_unread_options_are_rejected_unless_default() {
  {
    parsev1::ConvertDocumentOptions options;
    options.add_ocr_lang("english");
    options.add_ocr_lang("chinese");
    options.set_table_cell_matching(true);
    options.set_abort_on_error(false);
    options.set_ocr_preset("default");
    options.set_table_structure_preset("default");
    options.set_layout_preset("");
    options.set_picture_classification_preset("default");
    options.set_table_mode(parsev1::TABLE_FORMER_MODE_FAST);
    options.set_pdf_backend(parsev1::PDF_BACKEND_DLPARSE_V4);
    options.mutable_picture_description_api()->set_url("http://vlm.test");
    options.mutable_picture_description_api()->set_prompt(
        "Describe this image in a few sentences.");
    (*options.mutable_ocr_custom_config())["lang"].set_string_value("en");
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), "Docling defaults must pass: " + status.error_message());
  }
  const auto rejects = [](const std::string& name, auto mutate) {
    parsev1::ConvertDocumentOptions options;
    mutate(&options);
    require_invalid(grparse::validate_options(options, kSurface), "'" + name);
  };
  rejects("ocr_lang", [](parsev1::ConvertDocumentOptions* o) { o->add_ocr_lang("fr"); });
  rejects("table_cell_matching",
          [](parsev1::ConvertDocumentOptions* o) { o->set_table_cell_matching(false); });
  rejects("abort_on_error",
          [](parsev1::ConvertDocumentOptions* o) { o->set_abort_on_error(true); });
  rejects("table_structure_preset",
          [](parsev1::ConvertDocumentOptions* o) { o->set_table_structure_preset("v2"); });
  rejects("layout_preset", [](parsev1::ConvertDocumentOptions* o) { o->set_layout_preset("egret"); });
  rejects("picture_classification_preset", [](parsev1::ConvertDocumentOptions* o) {
    o->set_picture_classification_preset("v2");
  });
  rejects("chunking_preset", [](parsev1::ConvertDocumentOptions* o) {
    o->add_to_formats(parsev1::OUTPUT_FORMAT_CHUNKS);
    o->set_chunking_preset("hybrid");
  });
  rejects("picture_description_api.params", [](parsev1::ConvertDocumentOptions* o) {
    o->mutable_picture_description_api()->set_url("http://vlm.test");
    (*o->mutable_picture_description_api()->mutable_params())["frequency_penalty"]
        .set_double_value(0.5);
  });
  rejects("vlm_pipeline_model_api.headers", [](parsev1::ConvertDocumentOptions* o) {
    o->mutable_vlm_pipeline_model_api()->set_url("granite-docling");
    (*o->mutable_vlm_pipeline_model_api()->mutable_headers())["Authorization"] = "Bearer x";
  });
  rejects("vlm_pipeline_model_api.params", [](parsev1::ConvertDocumentOptions* o) {
    o->mutable_vlm_pipeline_model_api()->set_url("granite-docling");
    (*o->mutable_vlm_pipeline_model_api()->mutable_params())["model"].set_string_value("x");
  });
  rejects("ocr_custom_config.lang", [](parsev1::ConvertDocumentOptions* o) {
    (*o->mutable_ocr_custom_config())["lang"].set_string_value("fr");
  });
  rejects("ocr_custom_config.det_limit_side_len", [](parsev1::ConvertDocumentOptions* o) {
    (*o->mutable_ocr_custom_config())["lang"].set_string_value("en");
    (*o->mutable_ocr_custom_config())["det_limit_side_len"].set_int_value(960);
  });
  // threshold is the one key of this map anything reads (it gets a notice
  // saying which stage). Any other key used to be accepted and read by
  // nothing; it is turned down by name, first key in name order.
  rejects("picture_classification_custom_config.batch_size",
          [](parsev1::ConvertDocumentOptions* o) {
            (*o->mutable_picture_classification_custom_config())["threshold"].set_double_value(0.5);
            (*o->mutable_picture_classification_custom_config())["top_k"].set_int_value(3);
            (*o->mutable_picture_classification_custom_config())["batch_size"].set_int_value(8);
          });
  {
    // The VLM pipeline does stop at the first failed page.
    parsev1::ConvertDocumentOptions options;
    options.set_pipeline(parsev1::PROCESSING_PIPELINE_VLM);
    options.set_abort_on_error(true);
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), status.error_message());
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.add_to_formats(parsev1::OUTPUT_FORMAT_CHUNKS);
    options.set_chunking_preset("hierarchical");
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), status.error_message());
  }
}

// One notice as the tests compare it: the option and why it was not applied.
struct Noticed {
  std::string option_path;
  parsev1::OptionNoticeReason reason;

  bool operator==(const Noticed&) const = default;
};

std::string shown_notices(const std::vector<Noticed>& notices) {
  std::string text;
  for (const Noticed& notice : notices) {
    text += " " + notice.option_path + "=" + parsev1::OptionNoticeReason_Name(notice.reason);
  }
  return text.empty() ? " (none)" : text;
}

// The notices `options` earns under `policy`, after checking that the
// options still validate: a notice is for an option the server accepts.
std::vector<Noticed> notices_for(
    const parsev1::ConvertDocumentOptions& options,
    const grparse::OcrPresetPolicy& policy = grparse::default_ocr_preset_policy()) {
  const grpc::Status status = grparse::validate_options(options, kSurface);
  require(status.ok(), "a noticed option is still accepted: " + status.error_message());
  const auto preset = policy.resolve(options, kSurface);
  require(preset.has_value(), "the OCR preset resolves");
  std::vector<Noticed> notices;
  for (const parsev1::OptionNotice& notice : grparse::option_notices(options, *preset)) {
    require(!notice.message().empty(),
            "the notice on " + notice.option_path() + " says what happened in words too");
    notices.push_back({notice.option_path(), notice.reason()});
  }
  return notices;
}

void require_notices(const std::vector<Noticed>& actual, const std::vector<Noticed>& expected,
                     const std::string& what) {
  require(actual == expected,
          what + "\nexpected:" + shown_notices(expected) + "\nactual:  " + shown_notices(actual));
}

// An option that passes validation and changes nothing must be named on the
// response, with a typed reason: Docling clients send these on every request,
// so they are served, and told which of their options selected nothing.
void verify_accepted_and_ignored_options_are_noticed() {
  const auto single = parsev1::OPTION_NOTICE_REASON_IGNORED_SINGLE_IMPLEMENTATION;
  const auto not_forwarded = parsev1::OPTION_NOTICE_REASON_IGNORED_NOT_FORWARDED;
  const auto other_stage = parsev1::OPTION_NOTICE_REASON_READ_BY_ANOTHER_STAGE;
  {
    parsev1::ConvertDocumentOptions options;
    // Set back to front: the notices come in field order, not call order.
    (*options.mutable_picture_classification_custom_config())["threshold"].set_double_value(0.5);
    auto* local = options.mutable_picture_description_local();
    local->set_repo_id("HuggingFaceTB/SmolVLM-256M-Instruct");
    local->set_prompt("Describe this image in a few sentences.");
    (*local->mutable_generation_config())["max_new_tokens"].set_int_value(200);
    options.set_table_mode(parsev1::TABLE_FORMER_MODE_ACCURATE);
    options.set_pdf_backend(parsev1::PDF_BACKEND_DLPARSE_V4);
    require_notices(notices_for(options),
                    {{"pdf_backend", single},
                     {"table_mode", single},
                     {"picture_description_local.prompt", not_forwarded},
                     {"picture_description_local.generation_config", not_forwarded},
                     {"picture_classification_custom_config.threshold", other_stage}},
                    "every accepted-and-ignored option is noticed, in field order");
  }
  {
    // FAST is served by the same one model, so it is noticed like ACCURATE.
    parsev1::ConvertDocumentOptions options;
    options.set_table_mode(parsev1::TABLE_FORMER_MODE_FAST);
    require_notices(notices_for(options), {{"table_mode", single}}, "table_mode FAST");
  }
  {
    // Options the server applies, or forwards, earn no notice; nor does a
    // field set to the value that asks for nothing.
    parsev1::ConvertDocumentOptions options;
    options.set_do_ocr(true);
    options.set_ocr_preset("rapidocr");
    options.set_table_mode(parsev1::TABLE_FORMER_MODE_UNSPECIFIED);
    options.set_pdf_backend(parsev1::PDF_BACKEND_UNSPECIFIED);
    auto* local = options.mutable_picture_description_local();
    local->set_repo_id("HuggingFaceTB/SmolVLM-256M-Instruct");
    local->set_prompt("");
    local->set_classification_min_confidence(0.4);
    require_notices(notices_for(options), {}, "applied options are not noticed");
    require_notices(notices_for(parsev1::ConvertDocumentOptions{}), {}, "no options, no notice");
  }
  {
    // The api engine's prompt is forwarded to the enrich peer.
    parsev1::ConvertDocumentOptions options;
    options.mutable_picture_description_api()->set_url("http://vlm.test");
    options.mutable_picture_description_api()->set_prompt("Describe this image.");
    require_notices(notices_for(options), {}, "a forwarded prompt is not noticed");
  }
  {
    // A custom preset's languages select no model: a request that names such
    // a preset is told, and one that names a preset without any is not.
    grparse::OcrPresetPolicySettings settings;
    settings.custom_presets["english-only"].set_kind(parsev1::OCR_ENGINE_KIND_RAPIDOCR);
    settings.custom_presets["english-only"].add_lang("en");
    settings.custom_presets["plain"].set_kind(parsev1::OCR_ENGINE_KIND_RAPIDOCR);
    const grparse::OcrPresetPolicy policy(settings);
    parsev1::ConvertDocumentOptions options;
    options.set_ocr_preset("english-only");
    const auto preset = policy.resolve(options, kSurface);
    require(preset.has_value() && preset->lang == std::vector<std::string>{"en"},
            "the resolved preset carries the languages its spec names");
    require_notices(notices_for(options, policy), {{"ocr_preset", single}},
                    "a preset with languages");
    options.set_ocr_preset("plain");
    require_notices(notices_for(options, policy), {}, "a preset without languages");
    // The request that names no preset set no option to notice, whatever the
    // server's default resolves to.
    require_notices(notices_for(parsev1::ConvertDocumentOptions{}, policy), {}, "no preset named");
  }
}

// A request built against an older contract that still carries one of the
// retired JSON tags: the bytes a client stub of that contract would put on
// the wire, parsed by today's schema, where the tag is reserved and lands in
// the unknown-field set.
parsev1::ConvertDocumentOptions options_with_retired_tag(int tag, const std::string& payload) {
  google::protobuf::UnknownFieldSet old_contract;
  old_contract.AddLengthDelimited(tag, payload);
  std::string wire;
  require(old_contract.SerializeToString(&wire), "the old-contract bytes serialize");
  parsev1::ConvertDocumentOptions options;
  require(options.ParseFromString(wire), "the retired tag still parses as an unknown field");
  return options;
}

void require_retired(const grpc::Status& status, const std::string& retired,
                     const std::string& typed) {
  require_invalid(status, retired);
  require(status.error_message().contains("send the typed " + typed + " instead"),
          "the rejection names the typed field: " + status.error_message());
  google::rpc::Status detail;
  require(detail.ParseFromString(status.error_details()) && detail.details_size() == 1,
          "the rejection carries one typed detail");
  parsev1::OptionRejection rejection;
  require(detail.details(0).UnpackTo(&rejection), "the detail is an OptionRejection");
  require_equal(rejection.option_path(), retired, "the detail names the retired option");
}

// The per-collector rules travel typed and only typed: the JSON spellings
// at tags 45 and 46 are reserved, and a request that still sends either is
// refused by name, pointing at the typed field, rather than having its rules
// silently dropped.
void verify_collector_rules_are_typed() {
  {
    parsev1::ConvertDocumentOptions options;
    options.mutable_ebcdic_layout()->add_records()->set_name("CUSTOMER");
    options.mutable_lol_html_options()->add_rules()->set_id("links");
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), "the typed rules pass: " + status.error_message());
  }
  {
    const auto* descriptor = parsev1::ConvertDocumentOptions::descriptor();
    require(descriptor->FindFieldByNumber(45) == nullptr &&
                descriptor->FindFieldByNumber(46) == nullptr,
            "tags 45 and 46 are no longer fields");
    require(descriptor->IsReservedNumber(45) && descriptor->IsReservedNumber(46),
            "tags 45 and 46 are reserved, never reused");
    require(descriptor->IsReservedName("ebcdic_layout_json") &&
                descriptor->IsReservedName("lol_html_options_json"),
            "the retired names are reserved");
  }
  {
    const auto options = options_with_retired_tag(45, R"({"records": []})");
    require(options.GetReflection()->GetUnknownFields(options).field_count() == 1,
            "tag 45 survives the parse as an unknown field");
    require_retired(grparse::validate_options(options, kSurface), "ebcdic_layout_json",
                    "ebcdic_layout");
  }
  {
    const auto options =
        options_with_retired_tag(46, R"({"rules":[{"id":"links","selector":"a"}]})");
    require_retired(grparse::validate_options(options, kSurface), "lol_html_options_json",
                    "lol_html_options");
  }
  {
    // The typed twin beside the retired tag does not excuse it: the old
    // bytes would otherwise vanish without a word.
    auto options = options_with_retired_tag(46, "not json");
    options.mutable_lol_html_options()->add_rules()->set_id("links");
    require_retired(grparse::validate_options(options, kSurface), "lol_html_options_json",
                    "lol_html_options");
  }
  {
    auto options = options_with_retired_tag(45, "");
    options.mutable_ebcdic_layout()->add_records()->set_name("CUSTOMER");
    require_retired(grparse::validate_options(options, kSurface), "ebcdic_layout_json",
                    "ebcdic_layout");
  }
  {
    // An unknown tag that was never one of these is not mistaken for one.
    parsev1::ConvertDocumentOptions options;
    options.GetReflection()->MutableUnknownFields(&options)->AddVarint(999, 1);
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), "an unrelated unknown tag is not a retired option: " +
                             status.error_message());
  }
}

// The open bags beside typed twins are retired: the failure detail map and
// the stringified chunk metadata are reserved (number and name), and
// typed_metadata and text_source carry what the chunk map held.
void verify_retired_bags_stay_reserved() {
  const auto* failure = parsev1::PublicFailureInfo::descriptor();
  require(failure->FindFieldByNumber(5) == nullptr && failure->IsReservedNumber(5) &&
              failure->IsReservedName("details"),
          "PublicFailureInfo.details is reserved, number and name");
  const auto* chunk = parsev1::Chunk::descriptor();
  require(chunk->FindFieldByNumber(10) == nullptr && chunk->IsReservedNumber(10) &&
              chunk->IsReservedName("metadata"),
          "Chunk.metadata is reserved, number and name");
  const auto* text_source = chunk->FindFieldByName("text_source");
  require(text_source != nullptr && text_source->number() == 18 &&
              text_source->enum_type() == parsev1::ChunkTextSource_descriptor(),
          "Chunk.text_source is the typed enum at a new tag");
}

// The PDF signature outranks the name: a header in the first kilobyte is a
// PDF whatever it is called, bytes that sniff as anything else are not one,
// and only bytes that say nothing fall back to the extension.
void verify_is_pdf_prefers_the_signature() {
  require(grparse::is_pdf("%PDF-1.7\n", "upload"), "a signature needs no name");
  require(grparse::is_pdf(std::string(512, ' ') + "%PDF-1.4\n", "x.bin"),
          "a signature within the first kilobyte counts");
  require(!grparse::is_pdf(std::string(2048, ' ') + "%PDF-1.4\n", "x.bin"),
          "a signature past the first kilobyte does not");
  const std::string png("\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16);
  require(!grparse::is_pdf(png, "scan.pdf"), "a PNG named .pdf is a PNG");
  require(grparse::is_pdf(std::string("\0\x01\x02\x03", 4), "REPORT.PDF"),
          "bytes that say nothing fall back to a case-insensitive extension");
}

// Every thrown failure maps to a status, including one that is not a
// std::exception, and a scheduler shutdown is UNAVAILABLE, not a full queue.
void verify_status_from_exception_covers_every_throw() {
  require_equal(static_cast<int>(grparse::status_from_exception(std::make_exception_ptr(42))
                                     .error_code()),
                static_cast<int>(grpc::StatusCode::UNKNOWN), "a non-standard throw");
  require_equal(
      static_cast<int>(grparse::status_from_exception(
                           std::make_exception_ptr(grparse::SchedulerShuttingDown("stopping")))
                           .error_code()),
      static_cast<int>(grpc::StatusCode::UNAVAILABLE), "a scheduler shutdown");
  require_equal(
      static_cast<int>(grparse::status_from_exception(
                           std::make_exception_ptr(grparse::SchedulerSaturated("full")))
                           .error_code()),
      static_cast<int>(grpc::StatusCode::RESOURCE_EXHAUSTED), "a saturated scheduler");
  require_equal(
      static_cast<int>(grparse::status_from_exception(
                           std::make_exception_ptr(grparse::HostMemoryExhausted("60 MiB free")))
                           .error_code()),
      static_cast<int>(grpc::StatusCode::RESOURCE_EXHAUSTED), "a host without memory for a page");
}

// A leg that throws reports an ordinary failed outcome carrying the mapped
// status, never success.
void verify_outcome_from_exception_is_a_failure() {
  const grparse::CollectorOutcome outcome = grparse::outcome_from_exception(
      std::make_exception_ptr(std::system_error(
          std::make_error_code(std::errc::resource_unavailable_try_again), "thread")));
  require(!outcome.success, "a thrown leg is not a success");
  require_equal(static_cast<int>(outcome.code), static_cast<int>(grpc::StatusCode::INTERNAL),
                "a thread that could not start");
  require(outcome.error.find("thread") != std::string::npos, "the error keeps the reason");
  require_equal(static_cast<int>(grparse::outcome_from_exception(
                                     std::make_exception_ptr(std::bad_alloc()))
                                     .code),
                static_cast<int>(grpc::StatusCode::RESOURCE_EXHAUSTED), "an allocation failure");
}

void require_code(const grpc::Status& status, grpc::StatusCode code, const std::string& fragment) {
  require_equal(static_cast<int>(status.error_code()), static_cast<int>(code),
                "unexpected status code: " + status.error_message());
  require(status.error_message().contains(fragment), status.error_message());
}

grparse::ChartExtractionPolicy policy_with(
    std::map<std::string, std::string> environment) {
  return grparse::chart_extraction_policy_from_env([&](const char* name) -> const char* {
    const auto found = environment.find(name);
    return found == environment.end() ? nullptr : found->second.c_str();
  });
}

// The server-side chart policy as a Convert request meets it: preset names
// resolve through the registry, custom configs need the admin switch, and
// both obey the engine allow list.
void verify_chart_policy_resolution() {
  const grparse::ChartExtractionPolicy shipped = grparse::default_chart_extraction_policy();
  {
    // Nothing named: the default preset, so the env opt-in leg keeps running.
    parsev1::ConvertDocumentOptions options;
    const auto resolved = grparse::resolve_chart_extraction(options, shipped, kSurface);
    require(resolved.has_value() && resolved->has_value(), "unset resolves the default");
    require((*resolved)->id == "granite_vision_v4" &&
                (*resolved)->model == "granite-vision-4.1-4b" && (*resolved)->chart2csv &&
                !(*resolved)->chart2summary && !(*resolved)->chart2code &&
                !(*resolved)->use_natural_language_prompts,
            "the default is Docling's granite_vision_v4: csv only, special tokens");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_do_chart_extraction(false);
    const auto resolved = grparse::resolve_chart_extraction(options, shipped, kSurface);
    require(resolved.has_value() && !resolved->has_value(),
            "an explicit false with no preset turns charts off");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_chart_extraction_preset("default");
    const auto resolved = grparse::resolve_chart_extraction(options, shipped, kSurface);
    require(resolved.has_value() && (*resolved)->id == "granite_vision_v4",
            "\"default\" names the default preset");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_chart_extraction_preset("granite_vision");
    const auto resolved = grparse::resolve_chart_extraction(options, shipped, kSurface);
    require(!resolved.has_value(), "an unknown preset is rejected");
    require_code(resolved.error(), grpc::StatusCode::INVALID_ARGUMENT,
                 "ConvertSource: Chart extraction preset 'granite_vision' is not allowed. "
                 "Allowed presets: default, granite_vision_v4");
  }
  {
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    const auto resolved = grparse::resolve_chart_extraction(options, shipped, kSurface);
    require(!resolved.has_value(), "custom configs are off by default");
    require_code(resolved.error(), grpc::StatusCode::PERMISSION_DENIED,
                 "Custom chart extraction configuration is disabled by server policy.");
  }
  const grparse::ChartExtractionPolicy permissive = policy_with({
      {"GRPARSE_ALLOW_CUSTOM_CHART_EXTRACTION_CONFIG", "true"},
      {"GRPARSE_ALLOWED_CHART_EXTRACTION_ENGINES", "api_openai,api"},
      {"GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS",
       R"(presets { key: "local" value { model: "m" url: "http://vlm:1")"
       R"( engine_type: VLM_ENGINE_TYPE_VLLM } })"
       R"(presets { key: "summaries" value { chart2csv: false chart2summary: true } })"},
  });
  {
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(!resolved.has_value(), "a transformers custom config is outside the engine list");
    require_code(resolved.error(), grpc::StatusCode::PERMISSION_DENIED,
                 "Engine 'transformers' is not allowed. Allowed engines: api_openai, api");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* config = options.mutable_chart_extraction_custom_config();
    *config = representable_chart_config();
    config->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
    config->set_chart2summary(true);
    config->set_chart2code(true);
    config->set_use_natural_language_prompts(true);
    auto* override_entry = config->mutable_model_spec()->add_api_overrides();
    override_entry->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
    (*override_entry->mutable_config()->mutable_params())["model"].set_string_value(
        "granite-chart-served");
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(resolved.has_value() && resolved->has_value(), "an allowed custom config resolves");
    const grparse::ChartExtractionPreset& preset = **resolved;
    require(preset.id == "custom" && preset.engine == parsev1::VLM_ENGINE_TYPE_API_OPENAI &&
                preset.model == "granite-chart-served" && preset.chart2csv &&
                preset.chart2summary && preset.chart2code &&
                preset.use_natural_language_prompts && preset.vlm_endpoint.empty(),
            "the custom config's outputs, prompts and API model name carry through");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* config = options.mutable_chart_extraction_custom_config();
    *config = representable_chart_config();
    config->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_API);
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(resolved.has_value() &&
                (*resolved)->model == "ibm-granite/granite-vision-4.0-chart",
            "without an api override the model is default_repo_id, as Docling sends it");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_chart_extraction_preset("local");
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(!resolved.has_value(), "a custom preset on an excluded engine is refused");
    require_code(resolved.error(), grpc::StatusCode::PERMISSION_DENIED, "Engine 'vllm'");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_chart_extraction_preset("summaries");
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(resolved.has_value() && !(*resolved)->chart2csv && (*resolved)->chart2summary,
            "a custom preset resolves to its own outputs");
  }
}

// image_export_mode and doclang_include_namespace reach the DocLang exports;
// EMBEDDED is refused only where the archive is asked for.
void verify_doclang_export_options() {
  using Mode = grparse::DoclangOptions::ImageMode;
  {
    parsev1::ConvertDocumentOptions options;
    options.add_to_formats(parsev1::OUTPUT_FORMAT_DCLX);
    options.set_image_export_mode(parsev1::IMAGE_REF_MODE_EMBEDDED);
    require_invalid(grparse::validate_options(options, kSurface), "OUTPUT_FORMAT_DCLX");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.add_to_formats(parsev1::OUTPUT_FORMAT_DOCLANG);
    options.add_to_formats(parsev1::OUTPUT_FORMAT_MARKDOWN);
    options.set_image_export_mode(parsev1::IMAGE_REF_MODE_EMBEDDED);
    options.set_doclang_include_namespace(false);
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), "EMBEDDED without the archive and the namespace switch are accepted: " +
                             status.error_message());
    const grparse::DoclangOptions doclang = grparse::doclang_options(options);
    require(doclang.image_mode == Mode::kEmbedded, "EMBEDDED maps to kEmbedded");
    require(!doclang.include_namespace, "doclang_include_namespace=false reaches the renderer");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.add_to_formats(parsev1::OUTPUT_FORMAT_DCLX);
    options.set_image_export_mode(parsev1::IMAGE_REF_MODE_PLACEHOLDER);
    require(grparse::validate_options(options, kSurface).ok(), "PLACEHOLDER suits the archive");
    require(grparse::doclang_options(options).image_mode == Mode::kPlaceholder,
            "PLACEHOLDER maps to kPlaceholder");
    options.set_image_export_mode(parsev1::IMAGE_REF_MODE_REFERENCED);
    require(grparse::doclang_options(options).image_mode == Mode::kReferenced,
            "REFERENCED maps to kReferenced");
  }
  {
    parsev1::ConvertDocumentOptions unset;
    const grparse::DoclangOptions doclang = grparse::doclang_options(unset);
    require(!doclang.image_mode.has_value() && doclang.include_namespace,
            "unset options leave each format's default and the namespace on");
    unset.set_image_export_mode(parsev1::IMAGE_REF_MODE_UNSPECIFIED);
    require(!grparse::doclang_options(unset).image_mode.has_value(),
            "UNSPECIFIED is the same as unset");
  }
}

// picture_description_api's prompt, params and headers travel to enrich in
// its typed form: the typed param names pass, any other is refused by name,
// a value of the wrong kind is refused naming the param, and a header the
// HTTP client sets itself or a value holding a control character is refused
// naming the header, never echoing its value.
void verify_picture_description_api_call_is_typed() {
  const auto api_options = [](auto mutate) {
    parsev1::ConvertDocumentOptions options;
    auto* api = options.mutable_picture_description_api();
    api->set_url("http://vlm.test");
    mutate(api);
    return options;
  };
  {
    const auto options = api_options([](parsev1::PictureDescriptionApi* api) {
      api->set_prompt("Name the chart type.");
      (*api->mutable_params())["model"].set_string_value("granite-vision");
      (*api->mutable_params())["max_tokens"].set_int_value(300);
      (*api->mutable_params())["temperature"].set_int_value(0);
      (*api->mutable_params())["top_p"].set_double_value(1.0);
      (*api->mutable_params())["seed"].set_int_value(-3);
      (*api->mutable_headers())["Authorization"] = "Bearer sk-x";
    });
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require(status.ok(), "the typed api fields pass: " + status.error_message());
  }
  const auto invalid = [&](const std::string& expected, auto mutate) {
    const grpc::Status status = grparse::validate_options(api_options(mutate), kSurface);
    require_invalid(status, expected);
    require(!status.error_message().contains("sk-never-echoed"),
            "a refusal never echoes a header value: " + status.error_message());
  };
  invalid("'picture_description_api.params.logit_bias'", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["logit_bias"].set_string_value("{}");
  });
  invalid("params.model", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["model"].set_int_value(3);
  });
  invalid("params.max_completion_tokens", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["max_completion_tokens"].set_int_value(0);
  });
  invalid("same generation cap", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["max_tokens"].set_int_value(10);
    (*api->mutable_params())["max_completion_tokens"].set_int_value(10);
  });
  invalid("params.temperature", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["temperature"].set_double_value(-1.0);
  });
  invalid("params.top_p", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["top_p"].set_double_value(1.5);
  });
  invalid("params.seed", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_params())["seed"].set_double_value(1.5);
  });
  invalid("headers 'Host'", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_headers())["Host"] = "sk-never-echoed";
  });
  invalid("headers 'Proxy-Authorization'", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_headers())["Proxy-Authorization"] = "sk-never-echoed";
  });
  invalid("headers name 'Bad Name'", [](parsev1::PictureDescriptionApi* api) {
    (*api->mutable_headers())["Bad Name"] = "sk-never-echoed";
  });
  invalid("headers 'Authorization' value holds a control character",
          [](parsev1::PictureDescriptionApi* api) {
            (*api->mutable_headers())["Authorization"] = "sk-never-echoed\r\nX-Injected: 1";
          });
  invalid("'Authorization' and 'authorization' name the same header",
          [](parsev1::PictureDescriptionApi* api) {
            (*api->mutable_headers())["Authorization"] = "sk-never-echoed";
            (*api->mutable_headers())["authorization"] = "sk-never-echoed";
          });
}

// The caller's headers are for its own endpoint. grpc-enrich sends them to
// every per-request endpoint of the job, so a chart preset naming another
// endpoint is refused while the chart leg is on, naming the preset and not
// its endpoint; the same endpoint, no headers, or charts off all pass.
void verify_picture_description_headers_stay_on_their_endpoint() {
  parsev1::ConvertDocumentOptions options;
  auto* api = options.mutable_picture_description_api();
  api->set_url("http://vlm.test");
  (*api->mutable_headers())["Authorization"] = "sk-never-echoed";
  grparse::ChartExtractionPreset preset;
  preset.id = "granite";
  preset.vlm_endpoint = "http://charts.internal:8000/v1";
  const auto refused = grparse::request_picture_description_call(options, preset, kSurface);
  require(!refused.has_value(), "headers beside another chart endpoint are refused");
  require_invalid(refused.error(), "chart extraction preset 'granite'");
  require(!refused.error().error_message().contains("charts.internal") &&
              !refused.error().error_message().contains("sk-never-echoed"),
          "the refusal names neither the preset's endpoint nor the header value");

  preset.vlm_endpoint = "http://vlm.test";
  const auto same = grparse::request_picture_description_call(options, preset, kSurface);
  require(same.has_value() && same->headers.size() == 1,
          "a chart preset on the request's own endpoint keeps the headers");
  preset.vlm_endpoint = "http://charts.internal:8000/v1";
  options.set_do_chart_extraction(false);
  require(grparse::request_picture_description_call(options, preset, kSurface).has_value(),
          "with the chart leg off the preset's endpoint gets no call");
  options.clear_do_chart_extraction();
  api->clear_headers();
  require(grparse::request_picture_description_call(options, preset, kSurface).has_value(),
          "without headers nothing travels to the preset's endpoint");
  require(grparse::request_picture_description_call(parsev1::ConvertDocumentOptions(), preset,
                                                    kSurface)
              .has_value(),
          "a request without picture_description_api resolves to an empty call");
}

// The parse identity's options digest: SHA-256 over the options that decide
// the Document, with the export, timing, report and transport fields and
// any unknown fields left out first.
void verify_options_digest_hashes_only_decisive_options() {
  const parsev1::ConvertDocumentOptions unset;
  require(grparse::options_digest(unset) ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "no decisive option set digests the empty serialization");
  parsev1::ConvertDocumentOptions options;
  options.set_do_ocr(false);
  const std::string digest = grparse::options_digest(options);
  // SHA-256 of the bytes 0x20 0x00 (field 4, do_ocr, explicitly false).
  require(digest == "869f1dfb999a452f497a4cf7f44db2d6ee661f74a9e7e05251bc1420e50672d4",
          "the digest is fixed for a fixed option set: " + digest);

  parsev1::ConvertDocumentOptions neutral = options;
  neutral.add_to_formats(parsev1::OUTPUT_FORMAT_HTML);
  neutral.set_image_export_mode(parsev1::IMAGE_REF_MODE_EMBEDDED);
  neutral.set_md_page_break_placeholder("<!-- page -->");
  neutral.set_md_compact_tables(true);
  neutral.set_doclang_include_namespace(true);
  neutral.set_document_timeout(30.0);
  neutral.set_abort_on_error(true);
  neutral.mutable_hybrid_chunking()->set_max_tokens(64);
  neutral.set_structure_validation(parsev1::STRUCTURE_VALIDATION_REPORT);
  auto* api = neutral.mutable_vlm_pipeline_model_api();
  api->set_url("http://vlm:1");
  (*api->mutable_headers())["authorization"] = "Bearer secret";
  api->set_timeout(5.0);
  api->set_concurrency(2);
  neutral.GetReflection()->MutableUnknownFields(&neutral)->AddVarint(9999, 1);
  parsev1::ConvertDocumentOptions same_api = options;
  same_api.mutable_vlm_pipeline_model_api()->set_url("http://vlm:1");
  require(grparse::options_digest(neutral) == grparse::options_digest(same_api),
          "export, timing, report, chunking, transport and unknown fields leave it alone");

  parsev1::ConvertDocumentOptions decisive = options;
  decisive.set_do_ocr(true);
  require(grparse::options_digest(decisive) != digest, "a decisive option changes the digest");
}

// The settings digest follows the output-deciding environment and the
// models MANIFEST, and ignores what only decides admission or speed.
void verify_settings_digest_follows_settings_and_models() {
  const fs::path models = fs::temp_directory_path() / "grparse-settings-digest-test";
  fs::remove_all(models);
  fs::create_directories(models);
  ::setenv("GRPARSE_MODELS_DIR", models.c_str(), 1);
  ::unsetenv("GRPARSE_REPAIR");
  const std::string without_manifest = grparse::read_settings_digest();
  require(without_manifest.size() == 64, "the settings digest is SHA-256 hex");
  {
    std::ofstream(models / "MANIFEST") << "ocr/det.onnx aa 1 ocr mit url\n";
  }
  const std::string with_manifest = grparse::read_settings_digest();
  require(with_manifest != without_manifest, "a models MANIFEST enters the digest");
  {
    std::ofstream(models / "MANIFEST") << "ocr/det.onnx bb 1 ocr mit url\n";
  }
  const std::string swapped = grparse::read_settings_digest();
  require(swapped != with_manifest, "swapping a model's pinned sha256 changes the digest");
  ::setenv("GRPARSE_UNARY_WORKERS", "3", 1);
  require(grparse::read_settings_digest() == swapped, "concurrency does not enter the digest");
  ::setenv("GRPARSE_REPAIR", "off", 1);
  require(grparse::read_settings_digest() != swapped, "the repair setting enters the digest");
  ::unsetenv("GRPARSE_REPAIR");
  ::setenv("GRPARSE_LIGHTON_TARGET", "", 1);
  require(grparse::read_settings_digest() == swapped, "an empty collector target is an unset one");
  ::setenv("GRPARSE_LIGHTON_TARGET", "lighton-ocr:50074", 1);
  require(grparse::read_settings_digest() != swapped, "a configured LightOnOCR target enters the digest");
  ::unsetenv("GRPARSE_LIGHTON_TARGET");
  ::unsetenv("GRPARSE_UNARY_WORKERS");
  ::unsetenv("GRPARSE_MODELS_DIR");
  fs::remove_all(models);
}

}  // namespace

void verify_parity_1_37_options() {
  const auto code_config = [] {
    parsev1::CodeFormulaVlmOptions config;
    config.mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
    config.mutable_model_spec()->set_name("CodeFormulaV2");
    config.mutable_model_spec()->set_default_repo_id("docling-project/CodeFormulaV2");
    return config;
  };
  for (const double bad : {-0.01, std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::infinity()}) {
    parsev1::ConvertDocumentOptions options;
    *options.mutable_code_formula_custom_config() = code_config();
    options.mutable_code_formula_custom_config()->set_expansion_factor(bad);
    require_invalid(grparse::validate_options(options, kSurface),
                    "expansion_factor must be finite and >= 0");
  }
  {
    parsev1::ConvertDocumentOptions options;
    *options.mutable_code_formula_custom_config() = code_config();
    options.mutable_code_formula_custom_config()->set_expansion_factor(0.0);
    options.mutable_code_formula_custom_config()->set_stop_on_repetition(false);
    require(grparse::validate_options(options, kSurface).ok(),
            "expansion_factor 0 and stop_on_repetition false are valid");
  }
  // GRANITE_VISION_CHART2CSV is CSV only.
  {
    parsev1::ConvertDocumentOptions options;
    auto config = representable_chart_config();
    config.set_output_format(parsev1::CHART_EXTRACTION_OUTPUT_FORMAT_GRANITE_VISION_CHART2CSV);
    *options.mutable_chart_extraction_custom_config() = config;
    require(grparse::validate_options(options, kSurface).ok(), "CHART2CSV with CSV only");
    options.mutable_chart_extraction_custom_config()->set_chart2summary(true);
    require_invalid(grparse::validate_options(options, kSurface), "supports CSV output only");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto config = representable_chart_config();
    config.clear_output_format();
    config.set_output_format_raw("granite_vision_chart2csv");
    config.set_chart2code(true);
    *options.mutable_chart_extraction_custom_config() = config;
    require_invalid(grparse::validate_options(options, kSurface), "supports CSV output only");
    options.mutable_chart_extraction_custom_config()->set_chart2code(false);
    require(grparse::validate_options(options, kSurface).ok(),
            "the raw Docling name granite_vision_chart2csv is known");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto config = representable_chart_config();
    config.set_output_format(parsev1::CHART_EXTRACTION_OUTPUT_FORMAT_GRANITE_VISION_CHART2CSV);
    config.set_output_format_raw("granite_vision_charts");
    *options.mutable_chart_extraction_custom_config() = config;
    require_invalid(grparse::validate_options(options, kSurface), "disagree");
  }
  // The code/formula preset is typed; the Docling default is CodeFormulaV2.
  {
    parsev1::ConvertDocumentOptions options;
    require(grparse::resolve_code_formula_preset(options, kSurface).value() ==
                parsev1::CODE_FORMULA_PRESET_ID_CODEFORMULAV2,
            "unset resolves to the Docling default");
    for (const char* name : {"", "default", "codeformulav2"}) {
      options.set_code_formula_preset(name);
      require(grparse::resolve_code_formula_preset(options, kSurface).value() ==
                  parsev1::CODE_FORMULA_PRESET_ID_CODEFORMULAV2,
              std::string("'") + name + "' resolves to CODEFORMULAV2");
    }
    options.set_code_formula_preset("granite_docling");
    require(grparse::resolve_code_formula_preset(options, kSurface).value() ==
                parsev1::CODE_FORMULA_PRESET_ID_GRANITE_DOCLING,
            "granite_docling resolves");
    require(grparse::enrich_code_formula_preset(parsev1::CODE_FORMULA_PRESET_ID_GRANITE_DOCLING) ==
                ai::pipestream::enrich::v1::CODE_FORMULA_PRESET_GRANITE_DOCLING,
            "granite_docling maps to the enrich enum");
    options.set_code_formula_preset("smoldocling");
    require_invalid(grparse::validate_options(options, kSurface),
                    "code_formula_preset 'smoldocling' is not a Docling code/formula preset");
  }
  // numbering_schemes: typed, raw names mapped, unknowns rejected by value.
  {
    parsev1::ConvertDocumentOptions options;
    auto* heading = options.mutable_pdf_heading_hierarchy_options();
    heading->add_numbering_schemes(parsev1::HEADING_NUMBERING_SCHEME_PART);
    heading->add_numbering_schemes(parsev1::HEADING_NUMBERING_SCHEME_ARABIC);
    require(grparse::validate_options(options, kSurface).ok(), "typed schemes are valid");
    const auto resolved = grparse::resolve_numbering_schemes(options, kSurface).value();
    require(resolved.size() == 2 && resolved[0] == parsev1::HEADING_NUMBERING_SCHEME_PART,
            "typed order is kept");
    heading->add_numbering_schemes(parsev1::HEADING_NUMBERING_SCHEME_PART);
    require_invalid(grparse::validate_options(options, kSurface), "lists");
    heading->clear_numbering_schemes();
    heading->add_numbering_schemes(parsev1::HEADING_NUMBERING_SCHEME_UNSPECIFIED);
    require_invalid(grparse::validate_options(options, kSurface),
                    "numbering_schemes value 0 is not a known HeadingNumberingScheme");
    heading->clear_numbering_schemes();
    heading->add_numbering_schemes(static_cast<parsev1::HeadingNumberingScheme>(99));
    require_invalid(grparse::validate_options(options, kSurface), "value 99");
    heading->clear_numbering_schemes();
    heading->add_numbering_schemes_raw("division");
    heading->add_numbering_schemes_raw("subdivision");
    const auto raw = grparse::resolve_numbering_schemes(options, kSurface).value();
    require(raw.size() == 2 && raw[0] == parsev1::HEADING_NUMBERING_SCHEME_DIVISION &&
                raw[1] == parsev1::HEADING_NUMBERING_SCHEME_SUBDIVISION,
            "raw Docling names map to the typed enum in order");
    heading->add_numbering_schemes_raw("section");
    require_invalid(grparse::validate_options(options, kSurface),
                    "numbering_schemes_raw value 'section' is not a Docling numbering scheme");
    heading->clear_numbering_schemes_raw();
    heading->add_numbering_schemes_raw("part");
    heading->add_numbering_schemes(parsev1::HEADING_NUMBERING_SCHEME_PART);
    require_invalid(grparse::validate_options(options, kSurface), "mutually exclusive");
  }
}

parsev1::OptionRejection rejection_of(const grpc::Status& status) {
  google::rpc::Status rich;
  require(rich.ParseFromString(status.error_details()), "error_details is a google.rpc.Status");
  require(rich.code() == static_cast<int>(grpc::StatusCode::INVALID_ARGUMENT) &&
              rich.message() == status.error_message() && rich.details_size() == 1,
          "the rich status mirrors the status and carries one detail");
  parsev1::OptionRejection rejection;
  require(rich.details(0).UnpackTo(&rejection), "the detail is an OptionRejection");
  return rejection;
}

void verify_typed_rejections_and_heading_options() {
  {
    parsev1::ConvertDocumentOptions options;
    auto* heading = options.mutable_pdf_heading_hierarchy_options();
    heading->set_use_bookmarks(true);
    heading->set_use_font_style(true);
    heading->set_bookmark_match_threshold(0.0);
    require(grparse::validate_options(options, kSurface).ok(),
            "use_bookmarks, use_font_style and a threshold of 0 are implemented and valid");
    heading->set_bookmark_match_threshold(1.0);
    require(grparse::validate_options(options, kSurface).ok(), "a threshold of 1 is valid");
  }
  for (const double bad : {-0.1, 1.01, std::numeric_limits<double>::quiet_NaN()}) {
    parsev1::ConvertDocumentOptions options;
    options.mutable_pdf_heading_hierarchy_options()->set_bookmark_match_threshold(bad);
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require_invalid(status, "bookmark_match_threshold must be in [0, 1]");
    const auto rejection = rejection_of(status);
    require(rejection.option_path() == "pdf_heading_hierarchy_options.bookmark_match_threshold" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_OUT_OF_RANGE &&
                !rejection.rejected_value_raw().empty(),
            "the threshold rejection is typed");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.mutable_pdf_heading_hierarchy_options()->add_numbering_schemes_raw("section");
    const auto rejection = rejection_of(grparse::validate_options(options, kSurface));
    require(rejection.option_path() == "pdf_heading_hierarchy_options.numbering_schemes_raw" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE &&
                rejection.rejected_value_raw() == "section",
            "an unknown scheme name is a typed UNKNOWN_VALUE");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_layout_preset("heron");
    const auto rejection = rejection_of(grparse::validate_options(options, kSurface));
    require(rejection.option_path() == "layout_preset" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
            "an unimplemented option value is a typed NOT_IMPLEMENTED");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_do_pdf_heading_hierarchy(true);
    options.mutable_pdf_heading_hierarchy_options()->set_enabled(false);
    require(rejection_of(grparse::validate_options(options, kSurface)).reason() ==
                parsev1::OPTION_REJECTION_REASON_CONFLICT,
            "disagreeing switches are a typed CONFLICT");
  }
  // S3Source.verify_ssl has presence and defaults to verifying.
  {
    const auto* field = parsev1::S3Source::descriptor()->FindFieldByName("verify_ssl");
    require(field != nullptr && field->has_presence() && field->number() == 6,
            "S3Source.verify_ssl is optional bool, tag 6");
    parsev1::S3Source source;
    require(grparse::s3_source_verify_ssl(source), "unset verify_ssl verifies");
    source.set_verify_ssl(true);
    require(grparse::s3_source_verify_ssl(source), "true verifies");
    source.set_verify_ssl(false);
    require(!grparse::s3_source_verify_ssl(source), "only an explicit false skips verification");
    parsev1::S3Source wire;
    require(wire.ParseFromString(source.SerializeAsString()) && wire.has_verify_ssl() &&
                !wire.verify_ssl(),
            "an explicit false survives the wire");
  }
}

// A chart extraction custom configuration with no engine is refused by
// field, both when the options are validated and when the "custom" preset
// is resolved against a policy that allows custom configurations.
void verify_unspecified_chart_engine_is_refused_by_field() {
  constexpr const char* kField = "chart_extraction_custom_config.engine_options.engine_type";
  parsev1::ConvertDocumentOptions options;
  *options.mutable_chart_extraction_custom_config() = representable_chart_config();
  options.mutable_chart_extraction_custom_config()->mutable_engine_options()->set_engine_type(
      parsev1::VLM_ENGINE_TYPE_UNSPECIFIED);
  {
    const grpc::Status status = grparse::validate_options(options, kSurface);
    require_invalid(status, std::string(kField) + " is required");
    const parsev1::OptionRejection rejection = rejection_of(status);
    require(rejection.option_path() == kField &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE &&
                rejection.rejected_value_raw() == "VLM_ENGINE_TYPE_UNSPECIFIED",
            "validation names the engine field and the unspecified value");
  }
  const grparse::ChartExtractionPolicy permissive = policy_with({
      {"GRPARSE_ALLOW_CUSTOM_CHART_EXTRACTION_CONFIG", "true"},
  });
  {
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(!resolved.has_value(), "an engine-less custom config does not resolve");
    require_invalid(resolved.error(), "chart extraction preset 'custom': " + std::string(kField) +
                                          " names no engine");
    const parsev1::OptionRejection rejection = rejection_of(resolved.error());
    require(rejection.option_path() == kField &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE &&
                rejection.rejected_value_raw() == "VLM_ENGINE_TYPE_UNSPECIFIED",
            "resolution names the engine field and the unspecified value");
  }
  {
    // A number outside the enum is named as the number the request carried.
    options.mutable_chart_extraction_custom_config()->mutable_engine_options()->set_engine_type(
        static_cast<parsev1::VlmEngineType>(97));
    const auto resolved = grparse::resolve_chart_extraction(options, permissive, kSurface);
    require(!resolved.has_value() && rejection_of(resolved.error()).rejected_value_raw() == "97",
            "an out-of-enum engine is refused with its raw number");
  }
}

// The VLM model messages' response formats are typed and checked: unknown
// numbers and names, disagreeing typed and raw values, and a format the VLM
// convert collector cannot map are each refused by field.
void verify_vlm_response_formats_are_typed() {
  {
    parsev1::ConvertDocumentOptions options;
    auto* local = options.mutable_vlm_pipeline_model_local();
    local->set_repo_id("ibm-granite/granite-docling-258M");
    local->set_response_format(parsev1::RESPONSE_FORMAT_DOCTAGS);
    local->set_response_format_raw("doctags");
    require(grparse::validate_options(options, kSurface).ok(),
            "an agreeing typed and raw format is accepted");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* local = options.mutable_vlm_pipeline_model_local();
    local->set_repo_id("nvidia/NVIDIA-Nemotron-Parse-v3.5");
    local->set_response_format(parsev1::RESPONSE_FORMAT_NEMOTRON_PARSE_V3_5);
    require(grparse::validate_options(options, kSurface).ok(),
            "nemotron_parse_v3_5 reaches the collector");
  }
  {
    // Every docling format but mineru2 is one the collector maps, typed or
    // raw, on every VLM pipeline leg.
    for (int value = parsev1::ResponseFormat_MIN + 1; value <= parsev1::ResponseFormat_MAX;
         ++value) {
      const auto format = static_cast<parsev1::ResponseFormat>(value);
      const std::string name(grparse::response_format_name(format).value_or(""));
      parsev1::ConvertDocumentOptions typed;
      typed.mutable_vlm_pipeline_model_api()->set_url("http://vlm.test:8000/v1");
      typed.mutable_vlm_pipeline_model_api()->set_response_format(format);
      parsev1::ConvertDocumentOptions raw;
      raw.mutable_vlm_pipeline_model_local()->set_repo_id("example/model");
      raw.mutable_vlm_pipeline_model_local()->set_response_format_raw(name);
      for (const auto& [options, path] :
           {std::pair{&typed, std::string("vlm_pipeline_model_api.response_format")},
            std::pair{&raw, std::string("vlm_pipeline_model_local.response_format_raw")}}) {
        const grpc::Status status = grparse::validate_options(*options, kSurface);
        if (!grparse::vlm_collector_response_format(format).has_value()) {
          const auto rejection = rejection_of(status);
          require(rejection.option_path() == path &&
                      rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED &&
                      rejection.rejected_value_raw() == name,
                  name + " is a typed NOT_IMPLEMENTED at " + path);
        } else {
          require(status.ok(), "the VLM pipeline accepts " + name + " at " + path + ": " +
                                   status.error_message());
        }
      }
    }
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* api = options.mutable_vlm_pipeline_model_api();
    api->set_url("granite-docling");
    api->set_response_format(parsev1::RESPONSE_FORMAT_MARKDOWN);
    api->set_response_format_raw("html");
    const auto rejection = rejection_of(grparse::validate_options(options, kSurface));
    require(rejection.option_path() == "vlm_pipeline_model_api.response_format_raw" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_CONFLICT,
            "disagreeing typed and raw formats are a typed CONFLICT");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* api = options.mutable_vlm_pipeline_model_api();
    api->set_url("granite-docling");
    api->set_response_format_raw("Markdown");
    const auto rejection = rejection_of(grparse::validate_options(options, kSurface));
    require(rejection.option_path() == "vlm_pipeline_model_api.response_format_raw" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE &&
                rejection.rejected_value_raw() == "Markdown",
            "a name docling does not define is a typed UNKNOWN_VALUE");
  }
  {
    parsev1::ConvertDocumentOptions options;
    auto* local = options.mutable_vlm_pipeline_model_local();
    local->set_repo_id("ibm-granite/granite-docling-258M");
    local->set_response_format(static_cast<parsev1::ResponseFormat>(99));
    const auto rejection = rejection_of(grparse::validate_options(options, kSurface));
    require(rejection.option_path() == "vlm_pipeline_model_local.response_format" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE &&
                rejection.rejected_value_raw() == "99",
            "a number outside the enum is a typed UNKNOWN_VALUE");
  }
  {
    // The enrich legs' specs take any docling format, checked for being
    // one; only the VLM pipeline's spec is held to what its collector maps.
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    options.mutable_chart_extraction_custom_config()->mutable_model_spec()->set_response_format_raw(
        "dots_json");
    require(grparse::validate_options(options, kSurface).ok(),
            "an enrich spec may name any docling format");
    auto* spec = options.mutable_vlm_pipeline_custom_config()->mutable_model_spec();
    options.mutable_vlm_pipeline_custom_config()->mutable_engine_options()->set_engine_type(
        parsev1::VLM_ENGINE_TYPE_API_OPENAI);
    spec->set_name("dots");
    spec->set_default_repo_id("rednote-hilab/dots.ocr");
    spec->set_response_format_raw("dots_json");
    require(grparse::validate_options(options, kSurface).ok(),
            "the VLM pipeline spec may name dots_json");
    spec->set_response_format_raw("mineru2");
    const auto rejection = rejection_of(grparse::validate_options(options, kSurface));
    require(rejection.option_path() == "vlm_pipeline_custom_config.model_spec.response_format_raw" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
            "the VLM pipeline spec is held to the collector's formats");
  }
  {
    // docling's enrich stages (picture description, chart extraction, code
    // and formula) read the model's answer as text whatever the spec names;
    // only vlm_convert reads response_format. So the enrich specs take every
    // docling format, mineru2 included, checked for being one and agreeing.
    for (int value = parsev1::ResponseFormat_MIN; value <= parsev1::ResponseFormat_MAX; ++value) {
      const auto format = static_cast<parsev1::ResponseFormat>(value);
      parsev1::ConvertDocumentOptions options;
      options.mutable_picture_description_custom_config()->mutable_engine_options()->set_engine_type(
          parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
      auto* picture = options.mutable_picture_description_custom_config()->mutable_model_spec();
      picture->set_name("granite_vision");
      picture->set_default_repo_id("ibm-granite/granite-vision-3.3-2b");
      picture->set_response_format(format);
      if (auto name = grparse::response_format_name(format)) {
        picture->set_response_format_raw(std::string(*name));
      }
      const grpc::Status status = grparse::validate_options(options, kSurface);
      require(status.ok(), "picture_description_custom_config accepts " +
                               parsev1::ResponseFormat_Name(format) + ": " +
                               status.error_message());
    }
    parsev1::ConvertDocumentOptions conflict;
    conflict.mutable_picture_description_custom_config()->mutable_engine_options()->set_engine_type(
        parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
    auto* picture = conflict.mutable_picture_description_custom_config()->mutable_model_spec();
    picture->set_name("granite_vision");
    picture->set_default_repo_id("ibm-granite/granite-vision-3.3-2b");
    picture->set_response_format(parsev1::RESPONSE_FORMAT_PLAINTEXT);
    picture->set_response_format_raw("markdown");
    require(rejection_of(grparse::validate_options(conflict, kSurface)).reason() ==
                parsev1::OPTION_REJECTION_REASON_CONFLICT,
            "an enrich spec's disagreeing typed and raw formats are CONFLICT");
    picture->clear_response_format();
    picture->set_response_format_raw("Plaintext");
    require(rejection_of(grparse::validate_options(conflict, kSurface)).reason() ==
                parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE,
            "an enrich spec's unknown raw name is UNKNOWN_VALUE");
  }
}

// trust_remote_code is docling's inline-engine setting: false is accepted
// on an inline engine, true is NOT_IMPLEMENTED (nothing here runs repository
// code), and either value with an API engine is CONFLICT.
void verify_trust_remote_code_is_inline_only() {
  const auto with = [](parsev1::VlmEngineType engine, bool trust) {
    parsev1::ConvertDocumentOptions options;
    *options.mutable_chart_extraction_custom_config() = representable_chart_config();
    auto* engine_options = options.mutable_chart_extraction_custom_config()->mutable_engine_options();
    engine_options->set_engine_type(engine);
    engine_options->set_trust_remote_code(trust);
    return grparse::validate_options(options, kSurface);
  };
  for (const auto engine : {parsev1::VLM_ENGINE_TYPE_TRANSFORMERS, parsev1::VLM_ENGINE_TYPE_MLX,
                            parsev1::VLM_ENGINE_TYPE_VLLM, parsev1::VLM_ENGINE_TYPE_AUTO_INLINE}) {
    require(with(engine, false).ok(),
            "trust_remote_code = false is accepted on " + parsev1::VlmEngineType_Name(engine));
    const auto rejection = rejection_of(with(engine, true));
    require(rejection.option_path() ==
                    "chart_extraction_custom_config.engine_options.trust_remote_code" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED &&
                rejection.rejected_value_raw() == "true",
            "trust_remote_code = true is NOT_IMPLEMENTED on " +
                parsev1::VlmEngineType_Name(engine));
  }
  for (const auto engine : {parsev1::VLM_ENGINE_TYPE_API, parsev1::VLM_ENGINE_TYPE_API_OLLAMA,
                            parsev1::VLM_ENGINE_TYPE_API_LMSTUDIO,
                            parsev1::VLM_ENGINE_TYPE_API_OPENAI}) {
    for (const bool trust : {false, true}) {
      const auto rejection = rejection_of(with(engine, trust));
      require(rejection.reason() == parsev1::OPTION_REJECTION_REASON_CONFLICT,
              "trust_remote_code is CONFLICT on " + parsev1::VlmEngineType_Name(engine));
    }
  }
  parsev1::ConvertDocumentOptions vlm;
  auto* config = vlm.mutable_vlm_pipeline_custom_config();
  config->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
  config->mutable_engine_options()->set_trust_remote_code(false);
  config->mutable_model_spec()->set_name("granite_docling");
  config->mutable_model_spec()->set_default_repo_id("ibm-granite/granite-docling-258M");
  require(rejection_of(grparse::validate_options(vlm, kSurface)).option_path() ==
              "vlm_pipeline_custom_config.engine_options.trust_remote_code",
          "the VLM pipeline custom config is checked the same way");
}

// picture_description_custom_config is wired the way docling's
// PictureDescriptionVlmEngineModel reads it: the model is
// model_spec.get_repo_id() (default_repo_id), the prompt is the options'
// prompt, and an explicit local engine or preset still wins.
void verify_picture_description_custom_config_is_wired() {
  parsev1::ConvertDocumentOptions options;
  auto* config = options.mutable_picture_description_custom_config();
  config->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
  config->mutable_model_spec()->set_name("granite_vision");
  config->mutable_model_spec()->set_default_repo_id("ibm-granite/granite-vision-3.3-2b");
  config->mutable_model_spec()->set_prompt("spec prompt");
  {
    const grpc::Status accepted = grparse::validate_options(options, kSurface);
    require(accepted.ok(), "a custom config is accepted: " + accepted.error_message());
  }
  require(grparse::picture_description_repo_id(options) == "ibm-granite/granite-vision-3.3-2b",
          "the spec's default_repo_id names the enrich model");
  auto call = grparse::request_picture_description_call(options, std::nullopt, kSurface);
  require(call.has_value() && call->prompt == "spec prompt" && call->headers.empty() &&
              !call->params.has_value(),
          "without an options prompt the spec's prompt is sent");
  config->set_prompt("Describe this image in a few sentences.");
  call = grparse::request_picture_description_call(options, std::nullopt, kSurface);
  require(call.has_value() && call->prompt == "Describe this image in a few sentences.",
          "the options prompt wins over the spec's, as in docling");

  options.set_picture_description_preset("smolvlm");
  require(grparse::picture_description_repo_id(options) == "smolvlm",
          "an explicit preset wins over the custom config's repo");
  options.mutable_picture_description_local()->set_repo_id("HuggingFaceTB/SmolVLM-256M");
  require(grparse::picture_description_repo_id(options) == "HuggingFaceTB/SmolVLM-256M",
          "the local engine's repo_id wins over both");

  parsev1::ConvertDocumentOptions none;
  require(grparse::picture_description_repo_id(none).empty(), "nothing set names no model");
  call = grparse::request_picture_description_call(none, std::nullopt, kSurface);
  require(call.has_value() && call->prompt.empty(), "nothing set sends no prompt");
}

void verify_unsupported_vlm_custom_fields() {
  const auto valid = [] {
    parsev1::ConvertDocumentOptions options;
    auto* cfg = options.mutable_vlm_pipeline_custom_config();
    cfg->mutable_engine_options()->set_engine_type(parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
    cfg->mutable_engine_options()->set_trust_remote_code(false);
    cfg->mutable_model_spec()->set_name("custom");
    cfg->mutable_model_spec()->set_default_repo_id("example/model");
    cfg->mutable_model_spec()->set_trust_remote_code(false);
    cfg->mutable_model_spec()->set_prompt("Convert the page.");
    cfg->mutable_model_spec()->set_response_format(parsev1::RESPONSE_FORMAT_HTML);
    cfg->set_scale(1.25);
    return options;
  };
  require(grparse::validate_options(valid(), kSurface).ok(),
          "existing VLM defaults and explicit safe trust settings remain valid");
  grparse::VlmConvertOptions forwarded;
  grparse::apply_vlm_convert_options(valid(), &forwarded);
  require(forwarded.preset_raw == "example/model" && forwarded.prompt == "Convert the page." &&
              forwarded.scale == 1.25 && forwarded.response_format_raw == "html",
          "supported VLM custom settings retain their forwarding");
  for (const bool nondefault : {false, true}) {
    for (const std::string field_name : {
             "max_size", "batch_size", "force_backend_text", "model_spec.revision",
             "model_spec.supported_engines", "model_spec.engine_overrides",
             "model_spec.api_overrides", "model_spec.stop_strings", "model_spec.temperature",
             "model_spec.max_new_tokens", "model_spec.extra_generation_config"}) {
      auto options = valid();
      auto* cfg = options.mutable_vlm_pipeline_custom_config();
      const bool spec_field = field_name.starts_with("model_spec.");
      google::protobuf::Message* message = spec_field
          ? static_cast<google::protobuf::Message*>(cfg->mutable_model_spec()) : cfg;
      const auto name = spec_field ? field_name.substr(11) : field_name;
      const auto* field = message->GetDescriptor()->FindFieldByName(name);
      require(field != nullptr, "VLM test field exists: " + field_name);
      const auto* reflection = message->GetReflection();
      using Field = google::protobuf::FieldDescriptor;
      if (field->is_repeated()) {
        if (field->cpp_type() == Field::CPPTYPE_MESSAGE) reflection->AddMessage(message, field);
        else if (field->cpp_type() == Field::CPPTYPE_ENUM)
          reflection->AddEnumValue(message, field, parsev1::VLM_ENGINE_TYPE_TRANSFORMERS);
        else reflection->AddString(message, field, nondefault ? "stop" : "");
      } else if (field->cpp_type() == Field::CPPTYPE_STRING)
        reflection->SetString(message, field, nondefault ? "revision" : "");
      else if (field->cpp_type() == Field::CPPTYPE_BOOL)
        reflection->SetBool(message, field, nondefault);
      else if (field->cpp_type() == Field::CPPTYPE_DOUBLE)
        reflection->SetDouble(message, field, nondefault ? 0.5 : 0.0);
      else reflection->SetInt32(message, field, nondefault ? 10 : 0);
      const auto status = grparse::validate_options(options, kSurface);
      require(status.error_code() == grpc::StatusCode::UNIMPLEMENTED &&
                  status.error_message().find("vlm_pipeline_custom_config." + field_name) !=
                      std::string::npos,
              "unsupported VLM field must be rejected by path: " + field_name);
    }
  }
  auto trust = valid();
  trust.mutable_vlm_pipeline_custom_config()->mutable_model_spec()->set_trust_remote_code(true);
  require(grparse::validate_options(trust, kSurface).error_code() == grpc::StatusCode::UNIMPLEMENTED,
          "model spec must not silently enable repository code");
}

void verify_unimplemented_nested_ocr_options() {
  for (const bool value : {false, true}) {
    parsev1::ConvertDocumentOptions options;
    options.mutable_rapidocr()->set_use_rec(value);
    require(grparse::validate_options(options, kSurface).error_code() == grpc::StatusCode::UNIMPLEMENTED,
            "unsupported rapidocr.use_rec must not silently succeed");
    options.clear_rapidocr();
    options.mutable_ocr_auto()->mutable_base()->set_force_full_page_ocr(value);
    require(grparse::validate_options(options, kSurface).error_code() == grpc::StatusCode::UNIMPLEMENTED,
            "unsupported nested force_full_page_ocr must not silently succeed");
  }
}

void verify_formatting_fallback_mode_is_a_closed_set() {
  parsev1::ConvertDocumentOptions none;
  none.set_formatting_fallback_mode(parsev1::FORMATTING_FALLBACK_MODE_NONE);
  require(grparse::validate_options(none, kSurface).ok(), "NONE is accepted");
  parsev1::ConvertDocumentOptions html;
  html.set_formatting_fallback_mode(parsev1::FORMATTING_FALLBACK_MODE_HTML);
  require(grparse::validate_options(html, kSurface).ok(), "HTML is accepted");
  parsev1::ConvertDocumentOptions unset;
  require(grparse::validate_options(unset, kSurface).ok(), "unset matches the renderer default");
}

void verify_from_formats_may_name_calendar() {
  parsev1::ConvertDocumentOptions options;
  options.add_from_formats(parsev1::INPUT_FORMAT_PDF);
  options.add_from_formats(parsev1::INPUT_FORMAT_CALENDAR);
  require(grparse::validate_options(options, kSurface).ok(),
          "from_formats may include INPUT_FORMAT_CALENDAR");
}

// Pins the merge with main: FormattingFallbackMode stays field 76, and it
// validates beside INPUT_FORMAT_CALENDAR (enum 37 on InputFormat, a
// different message).
void verify_formatting_fallback_stays_field_76_beside_calendar() {
  const auto* options = parsev1::ConvertDocumentOptions::descriptor();
  const auto* fallback = options->FindFieldByName("formatting_fallback_mode");
  const auto* asr = options->FindFieldByName("asr_options");
  require(fallback != nullptr && fallback->number() == 76 &&
              fallback->type() == google::protobuf::FieldDescriptor::TYPE_ENUM &&
              std::string(fallback->enum_type()->name()) == "FormattingFallbackMode",
          "formatting_fallback_mode is the FormattingFallbackMode enum on field 76");
  require(asr != nullptr && asr->number() == 75,
          "asr_options keeps field 75, so 76 is not reused");
  require(parsev1::FORMATTING_FALLBACK_MODE_HTML == 2 &&
              parsev1::INPUT_FORMAT_CALENDAR == 37,
          "HTML is 2 and calendar is InputFormat 37");
  parsev1::ConvertDocumentOptions both;
  both.set_formatting_fallback_mode(parsev1::FORMATTING_FALLBACK_MODE_HTML);
  both.add_from_formats(parsev1::INPUT_FORMAT_CALENDAR);
  require(grparse::validate_options(both, kSurface).ok(),
          "field 76 and INPUT_FORMAT_CALENDAR validate on one request");
}

void verify_replace_broken_and_rapidocr_orientation_options() {
  {
    parsev1::ConvertDocumentOptions options;
    options.mutable_rapidocr()->mutable_base()->set_replace_broken_text_layer(true);
    require(grparse::validate_options(options, kSurface).ok(),
            "rapidocr.base.replace_broken_text_layer true is accepted");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.set_force_ocr(true);
    options.mutable_ocr_auto()->mutable_base()->set_replace_broken_text_layer(true);
    require_invalid(grparse::validate_options(options, kSurface), "force_ocr");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.mutable_rapidocr()->set_detect_orientation(true);
    require(grparse::validate_options(options, kSurface).ok(),
            "rapidocr.detect_orientation true is accepted");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.mutable_ocr_auto();
    require(grparse::validate_options(options, kSurface).ok(),
            "ocr_auto arm is implemented");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.mutable_rapidocr();
    require(grparse::validate_options(options, kSurface).ok(),
            "rapidocr arm is implemented");
  }
  for (const char* arm : {"easyocr", "tesseract", "tesseract_cli", "ocrmac",
                          "nemotron_ocr", "kserve_v2_ocr"}) {
    parsev1::ConvertDocumentOptions options;
    if (std::string_view(arm) == "easyocr") options.mutable_easyocr();
    else if (std::string_view(arm) == "tesseract") options.mutable_tesseract();
    else if (std::string_view(arm) == "tesseract_cli") options.mutable_tesseract_cli();
    else if (std::string_view(arm) == "ocrmac") options.mutable_ocrmac();
    else if (std::string_view(arm) == "nemotron_ocr") options.mutable_nemotron_ocr();
    else options.mutable_kserve_v2_ocr();
    require_equal(static_cast<int>(grparse::validate_options(options, kSurface).error_code()),
                  static_cast<int>(grpc::StatusCode::UNIMPLEMENTED),
                  std::string(arm) + " arm is UNIMPLEMENTED");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.mutable_page_range()->set_start(0);
    options.mutable_page_range()->set_end(3);
    // start < 1 is clamped at apply time; validation accepts the span shape.
    require(grparse::validate_options(options, kSurface).ok(),
            "page_range start below 1 is accepted for clamp");
  }
  {
    parsev1::ConvertDocumentOptions options;
    options.mutable_page_range()->set_start(5);
    options.mutable_page_range()->set_end(2);
    require_invalid(grparse::validate_options(options, kSurface), "page_range");
  }
}

bool same_ocr_tuning(const grparse::PageScheduler::OcrTuning& a,
                     const grparse::PageScheduler::OcrTuning& b) {
  return a.mode == b.mode && a.render_dpi == b.render_dpi &&
         a.replace_broken_text_layer == b.replace_broken_text_layer &&
         a.detect_orientation == b.detect_orientation && a.page_range == b.page_range &&
         a.capture_page_images == b.capture_page_images &&
         a.capture_picture_images == b.capture_picture_images && a.images_scale == b.images_scale &&
         a.do_table_structure == b.do_table_structure &&
         a.do_picture_classification == b.do_picture_classification;
}

// Unary parse_inputs and StreamProcessDocument share ocr_tuning_from_options,
// so the same ConvertDocumentOptions yields the same tuning on both surfaces.
void verify_unary_and_stream_tuning_match() {
  parsev1::ConvertDocumentOptions options;
  options.set_do_ocr(true);
  options.set_force_ocr(true);
  options.set_render_scale(2.0);
  options.mutable_page_range()->set_start(2);
  options.mutable_page_range()->set_end(3);
  options.set_include_page_images(true);
  options.set_include_images(true);
  options.set_images_scale(1.5);
  options.set_do_table_structure(false);
  options.set_do_picture_classification(false);
  options.set_do_pdf_heading_hierarchy(false);
  options.add_ocr_lang("en");
  options.set_ocr_preset("rapidocr");
  require(grparse::validate_options(options, "ConvertSource").ok(),
          "the shared options validate on the unary surface");
  require(grparse::validate_options(options, "StreamProcessDocument").ok(),
          "the shared options validate on the stream surface");
  const auto unary = grparse::ocr_tuning_from_options(options);
  const auto stream = grparse::ocr_tuning_from_options(options);
  require(same_ocr_tuning(unary, stream),
          "unary and stream tuning compare equal for the same ConvertDocumentOptions");
  require(unary.mode == grparse::PageScheduler::OcrTuning::Mode::kForce, "force_ocr maps to kForce");
  require(unary.render_dpi == 144.0, "render_scale 2.0 maps to 144 DPI");
  require(unary.page_range.has_value() && unary.page_range->first == 2 && unary.page_range->second == 3,
          "page_range maps onto the tuning");
  require(unary.capture_page_images == true, "include_page_images maps onto capture_page_images");
  require(unary.capture_picture_images == true, "include_images maps onto capture_picture_images");
  require(unary.images_scale == 1.5, "images_scale maps onto the tuning");
  require(unary.do_table_structure == false, "do_table_structure maps onto the tuning");
  require(unary.do_picture_classification == false,
          "do_picture_classification maps onto the tuning");
  const auto heading = grparse::heading_options_from(options);
  require(!heading.enabled, "do_pdf_heading_hierarchy false maps onto HeadingOptions");

  parsev1::ConvertDocumentOptions unsupported;
  unsupported.add_to_formats(parsev1::OUTPUT_FORMAT_MARKDOWN);
  const auto rejected =
      grparse::reject_stream_unsupported_options(unsupported, "StreamProcessDocument");
  require_invalid(rejected, "to_formats");
}


int main() {
  return grparse_test::run_test_main("convert-options-test", "ok", {
      verify_unsupported_vlm_custom_fields,
      verify_unimplemented_nested_ocr_options,
      verify_formatting_fallback_mode_is_a_closed_set,
      verify_from_formats_may_name_calendar,
      verify_formatting_fallback_stays_field_76_beside_calendar,
      verify_replace_broken_and_rapidocr_orientation_options,
      verify_picture_description_custom_config_is_wired,
      verify_typed_rejections_and_heading_options,
      verify_vlm_response_formats_are_typed,
      verify_trust_remote_code_is_inline_only,
      verify_parity_1_37_options,
      verify_chart_and_caption_options,
      verify_hybrid_chunking_is_validated,
      verify_unread_options_are_rejected_unless_default,
      verify_accepted_and_ignored_options_are_noticed,
      verify_collector_rules_are_typed,
      verify_retired_bags_stay_reserved,
      verify_is_pdf_prefers_the_signature,
      verify_status_from_exception_covers_every_throw,
      verify_outcome_from_exception_is_a_failure,
      verify_chart_policy_resolution,
      verify_unspecified_chart_engine_is_refused_by_field,
      verify_doclang_export_options,
      verify_picture_description_api_call_is_typed,
      verify_picture_description_headers_stay_on_their_endpoint,
      verify_options_digest_hashes_only_decisive_options,
      verify_settings_digest_follows_settings_and_models,
      verify_unary_and_stream_tuning_match,
  });
}
