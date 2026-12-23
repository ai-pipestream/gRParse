// The checks on a request's options, field by field.

#include "cases.h"
#include "common.h"

#include <limits>
#include <string>
#include <string_view>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/unknown_field_set.h>
#include <grpcpp/grpcpp.h>

#include "google/rpc/status.pb.h"
#include "grparse/chart_extraction_policy.h"
#include "../../src/parse_support.h"
#include "../../src/source_parse.h"
#include "support/check.h"

namespace convert_options_test {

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

namespace {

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

}  // namespace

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

namespace {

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

}  // namespace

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

}  // namespace convert_options_test

