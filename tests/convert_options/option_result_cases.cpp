// What the options resolve to: notices, export options, digests, and the
// status of a parse that throws.

#include "cases.h"
#include "common.h"

#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <new>

#include "grparse/ocr_preset_policy.h"
#include "../../src/parse_support.h"
#include "../../src/source_parse.h"
#include "support/check.h"

namespace convert_options_test {

namespace fs = std::filesystem;

namespace {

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

}  // namespace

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

}  // namespace convert_options_test

