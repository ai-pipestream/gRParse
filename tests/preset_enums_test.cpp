// Proves typed ConvertDocumentOptions preset enums (#324): descriptors
// (tags 77-85 alongside published raw strings 30, 31, 32, 38, 40, 41, 42, 52,
// 56), wire round-trips, typed-vs-raw CONFLICT / UNKNOWN_VALUE validation,
// stage resolution, and loopback gRPC ConvertSource requests.

#include <chrono>
#include <cmath>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <google/protobuf/descriptor.h>
#include <grpcpp/grpcpp.h>
#include <opencv2/core/mat.hpp>

#include "../src/parse_support.h"
#include "../src/preset_options.h"
#include "../src/source_parse.h"
#include "../src/vlm_custom_options.h"
#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "google/rpc/status.pb.h"
#include "grparse/base64.h"
#include "grparse/chart_extraction_policy.h"
#include "grparse/document_parser_service.h"
#include "grparse/ocr_preset_policy.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"

namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using namespace std::chrono_literals;
using grparse_test::require;
using grparse_test::require_equal;

constexpr char kSurface[] = "ConvertSource";

parsev1::ConvertDocumentOptions round_trip(const parsev1::ConvertDocumentOptions& in) {
  std::string wire;
  require(in.SerializeToString(&wire), "ConvertDocumentOptions serializes");
  parsev1::ConvertDocumentOptions out;
  require(out.ParseFromString(wire), "ConvertDocumentOptions parses");
  return out;
}

void require_rejected(const grpc::Status& status, parsev1::OptionRejectionReason expected_reason,
                      std::string_view expected_path, std::string_view context) {
  require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          std::string(context) + ": expected INVALID_ARGUMENT, got " + status.error_message());
  google::rpc::Status rpc_status;
  require(!status.error_details().empty() && rpc_status.ParseFromString(status.error_details()),
          std::string(context) + ": missing packed google.rpc.Status");
  bool matched = false;
  for (const auto& detail : rpc_status.details()) {
    parsev1::OptionRejection rejection;
    if (detail.UnpackTo(&rejection) && rejection.option_path() == expected_path &&
        rejection.reason() == expected_reason) {
      matched = true;
      break;
    }
  }
  require(matched, std::string(context) + ": expected OptionRejection on " +
                       std::string(expected_path) + ", got: " + status.error_message());
}

void check_descriptor_pair(const char* raw_name, int raw_tag, const char* enum_name, int enum_tag,
                           const google::protobuf::EnumDescriptor* enum_desc) {
  const auto* msg = parsev1::ConvertDocumentOptions::descriptor();
  const auto* raw_field = msg->FindFieldByName(raw_name);
  require(raw_field != nullptr && raw_field->number() == raw_tag && raw_field->has_presence() &&
              raw_field->type() == google::protobuf::FieldDescriptor::TYPE_STRING,
          std::string(raw_name) + " is optional string at expected tag");
  const auto* enum_field = msg->FindFieldByName(enum_name);
  require(enum_field != nullptr && enum_field->number() == enum_tag &&
              enum_field->has_presence() && enum_field->enum_type() == enum_desc,
          std::string(enum_name) + " is optional enum at expected tag");
}

template <typename Enum, typename IdFn, typename NamedFn>
void verify_enum_roundtrip(const google::protobuf::EnumDescriptor* desc, int expected_count,
                           IdFn id_fn, NamedFn named_fn) {
  require_equal(desc->value_count(), expected_count,
                std::string(desc->name()) + " value count matches serve");
  for (int i = 1; i < desc->value_count(); ++i) {
    const auto member = static_cast<Enum>(desc->value(i)->number());
    const auto id = id_fn(member);
    require(id.has_value(), std::string(desc->value(i)->name()) + " has preset id");
    require(named_fn(*id) == member,
            std::string(desc->name()) + " maps id " + std::string(*id) + " back to member");
  }
  require(!named_fn("default").has_value(),
          std::string(desc->name()) + " keeps serve alias 'default' out of enum");
}

void verify_descriptors_and_bijection() {
  check_descriptor_pair("vlm_pipeline_preset", 30, "vlm_pipeline_preset_enum", 77,
                        parsev1::VlmPipelinePreset_descriptor());
  check_descriptor_pair("picture_description_preset", 31, "picture_description_preset_enum", 78,
                        parsev1::PictureDescriptionPreset_descriptor());
  check_descriptor_pair("code_formula_preset", 32, "code_formula_preset_enum", 79,
                        parsev1::CodeFormulaPreset_descriptor());
  check_descriptor_pair("ocr_preset", 38, "ocr_preset_enum", 80, parsev1::OcrPreset_descriptor());
  check_descriptor_pair("table_structure_preset", 40, "table_structure_preset_enum", 81,
                        parsev1::TableStructurePreset_descriptor());
  check_descriptor_pair("layout_preset", 41, "layout_preset_enum", 82,
                        parsev1::LayoutPreset_descriptor());
  check_descriptor_pair("picture_classification_preset", 42,
                        "picture_classification_preset_enum", 83,
                        parsev1::PictureClassificationPreset_descriptor());
  check_descriptor_pair("chunking_preset", 52, "chunking_preset_enum", 84,
                        parsev1::ChunkingPreset_descriptor());
  check_descriptor_pair("chart_extraction_preset", 56, "chart_extraction_preset_enum", 85,
                        parsev1::ChartExtractionPreset_descriptor());

  verify_enum_roundtrip<parsev1::PictureDescriptionPreset>(
      parsev1::PictureDescriptionPreset_descriptor(), 5, grparse::picture_description_preset_id,
      grparse::picture_description_preset_named);
  verify_enum_roundtrip<parsev1::CodeFormulaPreset>(
      parsev1::CodeFormulaPreset_descriptor(), 3, grparse::code_formula_preset_id,
      grparse::code_formula_preset_named);
  verify_enum_roundtrip<parsev1::OcrPreset>(
      parsev1::OcrPreset_descriptor(), 9, grparse::ocr_preset_id, grparse::ocr_preset_named);
  verify_enum_roundtrip<parsev1::TableStructurePreset>(
      parsev1::TableStructurePreset_descriptor(), 4, grparse::table_structure_preset_id,
      grparse::table_structure_preset_named);
  verify_enum_roundtrip<parsev1::LayoutPreset>(
      parsev1::LayoutPreset_descriptor(), 6, grparse::layout_preset_id, grparse::layout_preset_named);
  verify_enum_roundtrip<parsev1::PictureClassificationPreset>(
      parsev1::PictureClassificationPreset_descriptor(), 2,
      grparse::picture_classification_preset_id, grparse::picture_classification_preset_named);
  verify_enum_roundtrip<parsev1::ChunkingPreset>(
      parsev1::ChunkingPreset_descriptor(), 5, grparse::chunking_preset_id,
      grparse::chunking_preset_named);
  verify_enum_roundtrip<parsev1::ChartExtractionPreset>(
      parsev1::ChartExtractionPreset_descriptor(), 4, grparse::chart_extraction_preset_id,
      grparse::chart_extraction_preset_named);
}

void verify_wire_goldens() {
  parsev1::ConvertDocumentOptions typed;
  typed.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_SURYA_OCR2_5);
  typed.set_picture_description_preset_enum(parsev1::PICTURE_DESCRIPTION_PRESET_GRANITE_VISION);
  typed.set_code_formula_preset_enum(parsev1::CODE_FORMULA_PRESET_GRANITE_DOCLING);
  typed.set_ocr_preset_enum(parsev1::OCR_PRESET_RAPIDOCR);
  typed.set_table_structure_preset_enum(parsev1::TABLE_STRUCTURE_PRESET_TABLEFORMER_V2);
  typed.set_layout_preset_enum(parsev1::LAYOUT_PRESET_LAYOUT_HERON_101);
  typed.set_picture_classification_preset_enum(
      parsev1::PICTURE_CLASSIFICATION_PRESET_DOCUMENT_FIGURE_CLASSIFIER_V2);
  typed.set_chunking_preset_enum(parsev1::CHUNKING_PRESET_HIERARCHICAL);
  typed.set_chart_extraction_preset_enum(parsev1::CHART_EXTRACTION_PRESET_GRANITE_VISION_V4);

  const auto decoded = round_trip(typed);
  require(decoded.vlm_pipeline_preset_enum() == parsev1::VLM_PIPELINE_PRESET_SURYA_OCR2_5 &&
              !decoded.has_vlm_pipeline_preset(),
          "surya_ocr2_5 round-trips typed with raw unset");
  require(decoded.picture_description_preset_enum() ==
              parsev1::PICTURE_DESCRIPTION_PRESET_GRANITE_VISION,
          "picture_description_preset_enum round-trips");
  require(decoded.code_formula_preset_enum() == parsev1::CODE_FORMULA_PRESET_GRANITE_DOCLING,
          "code_formula_preset_enum round-trips");
  require(decoded.ocr_preset_enum() == parsev1::OCR_PRESET_RAPIDOCR, "ocr_preset_enum round-trips");
  require(decoded.table_structure_preset_enum() == parsev1::TABLE_STRUCTURE_PRESET_TABLEFORMER_V2,
          "table_structure_preset_enum round-trips");
  require(decoded.layout_preset_enum() == parsev1::LAYOUT_PRESET_LAYOUT_HERON_101,
          "layout_preset_enum round-trips");
  require(decoded.picture_classification_preset_enum() ==
              parsev1::PICTURE_CLASSIFICATION_PRESET_DOCUMENT_FIGURE_CLASSIFIER_V2,
          "picture_classification_preset_enum round-trips");
  require(decoded.chunking_preset_enum() == parsev1::CHUNKING_PRESET_HIERARCHICAL,
          "chunking_preset_enum round-trips");
  require(decoded.chart_extraction_preset_enum() ==
              parsev1::CHART_EXTRACTION_PRESET_GRANITE_VISION_V4,
          "chart_extraction_preset_enum round-trips");

  // unlimited_ocr2 / unlimited_ocr2_mlx / minicpm_ocr round-trip as typed enums;
  // made-up ids keep enums unset on raw only.
  parsev1::ConvertDocumentOptions unlimited2;
  unlimited2.set_vlm_pipeline_preset_enum(parsev1::VLM_PIPELINE_PRESET_UNLIMITED_OCR2);
  require(round_trip(unlimited2).vlm_pipeline_preset_enum() ==
              parsev1::VLM_PIPELINE_PRESET_UNLIMITED_OCR2,
          "unlimited_ocr2 round-trips typed");

  parsev1::ConvertDocumentOptions made_up;
  made_up.set_vlm_pipeline_preset("custom/made-up-preset");
  made_up.set_picture_description_preset("custom/pic-desc");
  made_up.set_ocr_preset("custom_ocr_profile");
  const auto made_up_rt = round_trip(made_up);
  require(!made_up_rt.has_vlm_pipeline_preset_enum() &&
              made_up_rt.vlm_pipeline_preset() == "custom/made-up-preset",
          "made-up raw vlm id leaves enum unset");
  require(!made_up_rt.has_picture_description_preset_enum() &&
              made_up_rt.picture_description_preset() == "custom/pic-desc",
          "made-up raw picture description id leaves enum unset");
  require(!made_up_rt.has_ocr_preset_enum() && made_up_rt.ocr_preset() == "custom_ocr_profile",
          "made-up raw ocr id leaves enum unset");
}

template <typename Enum>
struct PairSpec {
  const char* enum_field;
  const char* raw_field;
  Enum primary_enum;
  const char* primary_id;
  const char* other_id;
  bool with_chunks = false;
};

template <typename Enum>
void verify_pair_validation(const PairSpec<Enum>& spec) {
  auto base = [&spec]() {
    parsev1::ConvertDocumentOptions opts;
    if (spec.with_chunks) opts.add_to_formats(parsev1::OUTPUT_FORMAT_CHUNKS);
    return opts;
  };
  const auto* msg = parsev1::ConvertDocumentOptions::descriptor();
  const auto* enum_desc = msg->FindFieldByName(spec.enum_field);
  const auto* raw_desc = msg->FindFieldByName(spec.raw_field);
  require(enum_desc != nullptr && raw_desc != nullptr, "pair fields exist");

  // Agreeing enum + raw is accepted by preset validation (and validate_options
  // for stages whose selected id runs or is default-equivalent).
  {
    auto opts = base();
    opts.GetReflection()->SetEnumValue(&opts, enum_desc, static_cast<int>(spec.primary_enum));
    opts.GetReflection()->SetString(&opts, raw_desc, spec.primary_id);
    require(grparse::validate_convert_preset_enums(opts, kSurface).ok(),
            std::string(spec.enum_field) + " + matching raw passes preset validation");
  }

  // Disagreeing raw beside enum is CONFLICT.
  {
    auto opts = base();
    opts.GetReflection()->SetEnumValue(&opts, enum_desc, static_cast<int>(spec.primary_enum));
    opts.GetReflection()->SetString(&opts, raw_desc, spec.other_id);
    require_rejected(grparse::validate_options(opts, kSurface),
                     parsev1::OPTION_REJECTION_REASON_CONFLICT, spec.raw_field,
                     std::string(spec.enum_field) + " disagreeing raw");
  }

  // Unknown raw (or "default") beside set enum is CONFLICT.
  {
    auto opts = base();
    opts.GetReflection()->SetEnumValue(&opts, enum_desc, static_cast<int>(spec.primary_enum));
    opts.GetReflection()->SetString(&opts, raw_desc, "default");
    require_rejected(grparse::validate_options(opts, kSurface),
                     parsev1::OPTION_REJECTION_REASON_CONFLICT, spec.raw_field,
                     std::string(spec.enum_field) + " 'default' raw beside set enum");
  }

  // Explicit UNSPECIFIED is UNKNOWN_VALUE.
  {
    auto opts = base();
    opts.GetReflection()->SetEnumValue(&opts, enum_desc, 0);
    require_rejected(grparse::validate_options(opts, kSurface),
                     parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE, spec.enum_field,
                     std::string(spec.enum_field) + " UNSPECIFIED");
  }

  // Out-of-range wire integer is UNKNOWN_VALUE.
  {
    auto opts = base();
    opts.GetReflection()->SetEnumValue(&opts, enum_desc, 99);
    require_rejected(grparse::validate_options(opts, kSurface),
                     parsev1::OPTION_REJECTION_REASON_UNKNOWN_VALUE, spec.enum_field,
                     std::string(spec.enum_field) + " unknown wire tag 99");
  }
}

void verify_all_pair_validations_and_resolutions() {
  verify_pair_validation(PairSpec<parsev1::PictureDescriptionPreset>{
      "picture_description_preset_enum", "picture_description_preset",
      parsev1::PICTURE_DESCRIPTION_PRESET_GRANITE_VISION, "granite_vision", "smolvlm"});
  verify_pair_validation(PairSpec<parsev1::CodeFormulaPreset>{
      "code_formula_preset_enum", "code_formula_preset",
      parsev1::CODE_FORMULA_PRESET_GRANITE_DOCLING, "granite_docling", "codeformulav2"});
  verify_pair_validation(PairSpec<parsev1::OcrPreset>{
      "ocr_preset_enum", "ocr_preset", parsev1::OCR_PRESET_RAPIDOCR, "rapidocr", "auto"});
  verify_pair_validation(PairSpec<parsev1::TableStructurePreset>{
      "table_structure_preset_enum", "table_structure_preset",
      parsev1::TABLE_STRUCTURE_PRESET_TABLEFORMER_V2, "tableformer_v2", "tableformer_v1_fast"});
  verify_pair_validation(PairSpec<parsev1::LayoutPreset>{
      "layout_preset_enum", "layout_preset", parsev1::LAYOUT_PRESET_LAYOUT_HERON_101,
      "layout_heron_101", "layout_heron_default"});
  verify_pair_validation(PairSpec<parsev1::PictureClassificationPreset>{
      "picture_classification_preset_enum", "picture_classification_preset",
      parsev1::PICTURE_CLASSIFICATION_PRESET_DOCUMENT_FIGURE_CLASSIFIER_V2,
      "document_figure_classifier_v2", "made_up_cls"});
  verify_pair_validation(PairSpec<parsev1::ChunkingPreset>{
      "chunking_preset_enum", "chunking_preset", parsev1::CHUNKING_PRESET_HIERARCHICAL,
      "hierarchical", "minilm_l6", true});
  verify_pair_validation(PairSpec<parsev1::ChartExtractionPreset>{
      "chart_extraction_preset_enum", "chart_extraction_preset",
      parsev1::CHART_EXTRACTION_PRESET_GRANITE_VISION_V4, "granite_vision_v4",
      "granite_vision_v3_3"});

  // PictureDescriptionPreset resolves to raw repo/preset id cleanly.
  {
    parsev1::ConvertDocumentOptions opts;
    opts.set_picture_description_preset_enum(parsev1::PICTURE_DESCRIPTION_PRESET_QWEN);
    require(grparse::validate_options(opts, kSurface).ok(),
            "picture_description_preset_enum passes validate_options");
    require_equal(grparse::picture_description_repo_id(opts), std::string("qwen"),
                  "picture_description_repo_id resolves typed QWEN");
  }

  // CodeFormulaPreset resolves enum -> CodeFormulaPresetId.
  {
    parsev1::ConvertDocumentOptions opts;
    opts.set_code_formula_preset_enum(parsev1::CODE_FORMULA_PRESET_GRANITE_DOCLING);
    require(grparse::validate_options(opts, kSurface).ok(),
            "code_formula_preset_enum passes validate_options");
    const auto resolved = grparse::resolve_code_formula_preset(opts, kSurface);
    require(resolved.has_value() && *resolved == parsev1::CODE_FORMULA_PRESET_ID_GRANITE_DOCLING,
            "resolve_code_formula_preset maps GRANITE_DOCLING enum");
  }

  // OcrPresetPolicy resolves OCR_PRESET_RAPIDOCR, rejects OCR_PRESET_EASYOCR
  // as NOT_ALLOWED under default policy, and rejects it as NOT_IMPLEMENTED
  // when explicitly allowed.
  {
    const auto& policy = grparse::default_ocr_preset_policy();
    parsev1::ConvertDocumentOptions rapid;
    rapid.set_ocr_preset_enum(parsev1::OCR_PRESET_RAPIDOCR);
    const auto resolved = policy.resolve(rapid, kSurface);
    require(resolved.has_value() && resolved->id == "rapidocr" &&
                resolved->kind == parsev1::OCR_ENGINE_KIND_RAPIDOCR,
            "OcrPresetPolicy accepts OCR_PRESET_RAPIDOCR");

    parsev1::ConvertDocumentOptions easy;
    easy.set_ocr_preset_enum(parsev1::OCR_PRESET_EASYOCR);
    const auto disallowed = policy.resolve(easy, kSurface);
    require(!disallowed.has_value(), "OcrPresetPolicy rejects disallowed OCR_PRESET_EASYOCR");
    require_rejected(disallowed.error(), parsev1::OPTION_REJECTION_REASON_NOT_ALLOWED,
                     "ocr_preset_enum", "OCR_PRESET_EASYOCR disallowed on enum path");

    grparse::OcrPresetPolicySettings wide_settings;
    wide_settings.custom_presets["easyocr"].set_kind(parsev1::OCR_ENGINE_KIND_EASYOCR);
    grparse::OcrPresetPolicy widened(std::move(wide_settings));
    const auto unserved = widened.resolve(easy, kSurface);
    require(!unserved.has_value(), "OcrPresetPolicy rejects unserved OCR_PRESET_EASYOCR");
    require_rejected(unserved.error(), parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
                     "ocr_preset_enum", "OCR_PRESET_EASYOCR unserved on enum path");
  }

  // Unread stages reject typed enums by enum_path with NOT_IMPLEMENTED.
  {
    parsev1::ConvertDocumentOptions opts;
    opts.set_table_structure_preset_enum(parsev1::TABLE_STRUCTURE_PRESET_TABLEFORMER_V2);
    require_rejected(grparse::validate_options(opts, kSurface),
                     parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
                     "table_structure_preset_enum", "non-default table_structure_preset_enum");
  }
  {
    parsev1::ConvertDocumentOptions opts;
    opts.set_layout_preset_enum(parsev1::LAYOUT_PRESET_LAYOUT_EGRET_LARGE);
    require_rejected(grparse::validate_options(opts, kSurface),
                     parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED, "layout_preset_enum",
                     "non-default layout_preset_enum");
  }
  {
    parsev1::ConvertDocumentOptions opts;
    opts.set_picture_classification_preset_enum(
        parsev1::PICTURE_CLASSIFICATION_PRESET_DOCUMENT_FIGURE_CLASSIFIER_V2);
    require_rejected(grparse::validate_options(opts, kSurface),
                     parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
                     "picture_classification_preset_enum",
                     "non-default picture_classification_preset_enum");
  }

  // ChunkingPreset: HIERARCHICAL + OUTPUT_FORMAT_CHUNKS is accepted and ignored by options_digest;
  // without OUTPUT_FORMAT_CHUNKS it is rejected; MINILM_L6 is NOT_IMPLEMENTED.
  {
    parsev1::ConvertDocumentOptions ok_opts;
    ok_opts.add_to_formats(parsev1::OUTPUT_FORMAT_CHUNKS);
    ok_opts.set_chunking_preset_enum(parsev1::CHUNKING_PRESET_HIERARCHICAL);
    require(grparse::validate_options(ok_opts, kSurface).ok(),
            "chunking_preset_enum HIERARCHICAL with CHUNKS accepted");

    parsev1::ConvertDocumentOptions base_opts;
    base_opts.add_to_formats(parsev1::OUTPUT_FORMAT_MARKDOWN);
    require_equal(grparse::options_digest(ok_opts), grparse::options_digest(base_opts),
                  "chunking_preset_enum does not change parse options_digest");

    parsev1::ConvertDocumentOptions missing_chunks;
    missing_chunks.set_chunking_preset_enum(parsev1::CHUNKING_PRESET_HIERARCHICAL);
    require(!grparse::validate_options(missing_chunks, kSurface).ok(),
            "chunking_preset_enum without OUTPUT_FORMAT_CHUNKS rejected");

    parsev1::ConvertDocumentOptions unimpl;
    unimpl.add_to_formats(parsev1::OUTPUT_FORMAT_CHUNKS);
    unimpl.set_chunking_preset_enum(parsev1::CHUNKING_PRESET_MINILM_L6);
    require_rejected(grparse::validate_options(unimpl, kSurface),
                     parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED, "chunking_preset_enum",
                     "non-hierarchical chunking_preset_enum");
  }

  // ChartExtractionPreset resolves policy preset and rejects custom-config exclusivity.
  {
    const grparse::ChartExtractionPolicy policy = grparse::default_chart_extraction_policy();
    parsev1::ConvertDocumentOptions v4;
    v4.set_chart_extraction_preset_enum(parsev1::CHART_EXTRACTION_PRESET_GRANITE_VISION_V4);
    const auto resolved = grparse::resolve_chart_extraction(v4, policy, kSurface);
    require(resolved.has_value() && resolved->has_value() &&
                (*resolved)->id == "granite_vision_v4" &&
                std::abs((*resolved)->scale - 4.0) < 1e-9,
            "CHART_EXTRACTION_PRESET_GRANITE_VISION_V4 resolves scale 4.0");

    parsev1::ConvertDocumentOptions conflict;
    conflict.set_chart_extraction_preset_enum(parsev1::CHART_EXTRACTION_PRESET_GRANITE_VISION_V3_3);
    conflict.mutable_chart_extraction_custom_config()
        ->mutable_engine_options()
        ->set_engine_type(parsev1::VLM_ENGINE_TYPE_API_OPENAI);
    conflict.mutable_chart_extraction_custom_config()->mutable_model_spec()->set_name("m");
    conflict.mutable_chart_extraction_custom_config()
        ->mutable_model_spec()
        ->set_default_repo_id("repo");
    require(grparse::validate_options(conflict, kSurface).error_code() ==
                grpc::StatusCode::INVALID_ARGUMENT,
            "chart_extraction_preset_enum is mutually exclusive with custom config");
  }
}

class FakePageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  std::optional<grparse::OcrPage> extract_digital_page(int) const override {
    grparse::OcrPage page{
        100, 200, {{"preset ok", {{1, 2}, {20, 2}, {20, 12}, {1, 12}}, std::nullopt,
                    grparse::TextOrigin::kDigitalPdf}}};
    page.source = grparse::OcrPage::Source::kDigitalPdf;
    page.skip_ocr = true;
    return page;
  }
  cv::Mat render_page(int) const override { return cv::Mat(1, 1, CV_8UC1, cv::Scalar(0)); }
};

class NoopRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override { return {100, 200, {}}; }
};

class ServiceHarness final {
 public:
  ServiceHarness()
      : scheduler_(recognizer_, {1, 1, 1, 1, 1, 1, 1},
                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                     return std::make_shared<FakePageSource>();
                   }),
        service_(scheduler_,
                 std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{})) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(&service_);
    server_ = builder.BuildAndStart();
    if (!server_ || port_ == 0) throw std::runtime_error("test server failed to start");
  }
  ~ServiceHarness() {
    server_->Shutdown(std::chrono::system_clock::now() + 2s);
    server_->Wait();
  }

  std::unique_ptr<parsev1::ParseService::Stub> stub() const {
    return parsev1::ParseService::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(port_),
                            grpc::InsecureChannelCredentials()));
  }

 private:
  NoopRecognizer recognizer_;
  grparse::PageScheduler scheduler_;
  grparse::DocumentParserService service_;
  std::unique_ptr<grpc::Server> server_;
  int port_ = 0;
};

void verify_loopback_convert_source() {
  ServiceHarness harness;
  auto client = harness.stub();

  // Positive loopback RPC with typed preset enums (matching raw on OCR).
  {
    parsev1::ConvertSourceRequest req;
    auto* file = req.mutable_request()->add_sources()->mutable_file();
    file->set_filename("sample.pdf");
    const std::string pdf_bytes = "%PDF-1.4\n";
    file->set_base64_string(grparse::encode_base64(pdf_bytes.data(), pdf_bytes.size()));
    auto* opts = req.mutable_request()->mutable_options();
    opts->set_ocr_preset_enum(parsev1::OCR_PRESET_RAPIDOCR);
    opts->set_ocr_preset("rapidocr");
    opts->set_picture_description_preset_enum(parsev1::PICTURE_DESCRIPTION_PRESET_GRANITE_VISION);
    opts->set_code_formula_preset_enum(parsev1::CODE_FORMULA_PRESET_GRANITE_DOCLING);
    opts->set_chunking_preset_enum(parsev1::CHUNKING_PRESET_HIERARCHICAL);
    opts->add_to_formats(parsev1::OUTPUT_FORMAT_CHUNKS);
    opts->set_do_chart_extraction(false);

    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + 5s);
    parsev1::ConvertSourceResponse resp;
    const grpc::Status status = client->ConvertSource(&ctx, req, &resp);
    require(status.ok(), "loopback ConvertSource with typed presets succeeds: " +
                             status.error_message());
    require(resp.response().chunks_size() >= 1, "chunks output produced");
  }

  // Negative loopback RPC: conflicting raw beside typed enum is rejected with OptionRejection.
  {
    parsev1::ConvertSourceRequest req;
    auto* file = req.mutable_request()->add_sources()->mutable_file();
    file->set_filename("sample.pdf");
    const std::string pdf_bytes = "%PDF-1.4\n";
    file->set_base64_string(grparse::encode_base64(pdf_bytes.data(), pdf_bytes.size()));
    auto* opts = req.mutable_request()->mutable_options();
    opts->set_code_formula_preset_enum(parsev1::CODE_FORMULA_PRESET_GRANITE_DOCLING);
    opts->set_code_formula_preset("codeformulav2");

    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + 5s);
    parsev1::ConvertSourceResponse resp;
    const grpc::Status status = client->ConvertSource(&ctx, req, &resp);
    require_rejected(status, parsev1::OPTION_REJECTION_REASON_CONFLICT, "code_formula_preset",
                     "loopback ConvertSource conflict");
  }
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "preset-enums-test", "ok",
      {
          verify_descriptors_and_bijection,
          verify_wire_goldens,
          verify_all_pair_validations_and_resolutions,
          verify_loopback_convert_source,
      });
}
