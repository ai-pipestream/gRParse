// The identity stamped on every parse (ParseIdentity in document.proto): the
// build, the server settings and the request options that decide the result.

#include "../source_parse.h"

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>

#include "grparse/service_version.h"
#include "../targets/sha256.h"

namespace fs = std::filesystem;
namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

// The server settings that change what a parse produces: which collectors
// and remote models are configured, the CV models and their tuning, the
// picture and page image policy, and the repair pass. Concurrency, queues,
// limits on admission, metrics, listening and credentials stay out: they
// decide whether and how fast a parse runs, not what it returns.
constexpr std::string_view kIdentitySettings[] = {
    "GRPARSE_ASR_DIARIZE",
    "GRPARSE_ASR_MODEL",
    "GRPARSE_ASR_TARGET",
    "GRPARSE_BARCODES",
    "GRPARSE_CALAMINE_TARGET",
    "GRPARSE_CHART_EXTRACTION",
    "GRPARSE_CUSTOM_CHART_EXTRACTION_PRESETS",
    "GRPARSE_DEFAULT_CHART_EXTRACTION_PRESET",
    "GRPARSE_EBCDIC_TARGET",
    "GRPARSE_EMAIL_TARGET",
    "GRPARSE_ENRICH_TARGET",
    "GRPARSE_ENRICH_VLM_ENDPOINT",
    "GRPARSE_EPUB_TARGET",
    "GRPARSE_FASTWARC_TARGET",
    "GRPARSE_FIGURE_CLASSES",
    "GRPARSE_FORM_KEYING_MAX_PAGE_PAIRS",
    "GRPARSE_FORM_KEYING_MAX_PAGE_SEGMENTS",
    "GRPARSE_FORM_KEYING_MAX_PAGE_WIDGETS",
    "GRPARSE_FORM_KEYING_MAX_PAGE_WORDS",
    "GRPARSE_LAYOUT",
    "GRPARSE_LAYOUT_MODEL",
    "GRPARSE_LIBREOFFICE_TARGET",
    "GRPARSE_LIGHTON_MODEL",
    "GRPARSE_LIGHTON_TARGET",
    "GRPARSE_LOL_HTML_TARGET",
    "GRPARSE_MARKUP_TARGET",
    "GRPARSE_MAX_IMAGE_PIXELS",
    "GRPARSE_MODELS_DIR",
    "GRPARSE_OCR_BOX_SCORE",
    "GRPARSE_OCR_BOX_THRESH",
    "GRPARSE_OCR_MAX_SIDE",
    "GRPARSE_OCR_PADDING",
    "GRPARSE_OCR_RESCUE_BOX_SCORE",
    "GRPARSE_OCR_RESCUE_CONFIDENCE",
    "GRPARSE_OCR_ROTATION",
    "GRPARSE_OCR_UNCLIP",
    "GRPARSE_OPENVINO_DEVICE",
    "GRPARSE_ORT_EP",
    "GRPARSE_PAGE_IMAGES",
    "GRPARSE_PDF_BACKEND",
    "GRPARSE_PDF_TARGET",
    "GRPARSE_PICTURE_IMAGES",
    "GRPARSE_POI_TARGET",
    "GRPARSE_REPAIR",
    "GRPARSE_TABLE_STRUCTURE",
    "GRPARSE_UNLIMITED_OCR_TARGET",
    "GRPARSE_UNMAPPED_MIN_CONFIDENCE",
    "GRPARSE_UNMAPPED_PAGE_OCR_SHARE",
    "GRPARSE_VLM_CONVERT_ENDPOINT",
    "GRPARSE_VLM_CONVERT_TARGET",
    "GRPARSE_XML_TARGET",
};

// The model files' own identity: the SHA-256 of the models directory's
// MANIFEST, which pins every model file by its sha256 (models/MANIFEST,
// shipped in the models image). Swapping the models image changes it even
// when every variable above stays the same. "absent" when there is none.
std::string models_manifest_digest() {
  const char* dir = std::getenv("GRPARSE_MODELS_DIR");
  const fs::path path = fs::path(dir == nullptr ? "/models" : dir) / "MANIFEST";
  std::ifstream in(path, std::ios::binary);
  if (!in) return "absent";
  std::ostringstream contents;
  contents << in.rdbuf();
  if (in.bad()) throw std::runtime_error("models MANIFEST could not be read: " + path.string());
  return targets::sha256_hex(contents.str());
}

}  // namespace

std::string read_settings_digest() {
  std::string manifest;
  for (const std::string_view name : kIdentitySettings) {
    const char* value = std::getenv(std::string(name).c_str());
    if (value == nullptr) continue;
    // An empty target is an unconfigured collector, the same as an unset
    // one, so a compose file that passes one through empty by default
    // (GRPARSE_LIGHTON_TARGET) leaves the digest where it was.
    if (*value == '\0' && name.ends_with("_TARGET")) continue;
    manifest += std::format("{}={}\n", name, value);
  }
  manifest += std::format("models/MANIFEST={}\n", models_manifest_digest());
  return targets::sha256_hex(manifest);
}

std::string options_digest(const pipestream::parse::v1::ConvertDocumentOptions& options) {
  pipestream::parse::v1::ConvertDocumentOptions decisive = options;
  decisive.DiscardUnknownFields();
  decisive.clear_to_formats();
  decisive.clear_image_export_mode();
  decisive.clear_md_page_break_placeholder();
  decisive.clear_md_compact_tables();
  decisive.clear_formatting_fallback_mode();
  decisive.clear_doclang_include_namespace();
  decisive.clear_document_timeout();
  decisive.clear_abort_on_error();
  decisive.clear_chunking_preset();
  decisive.clear_chunking_preset_enum();
  decisive.clear_chunking_options();
  decisive.clear_structure_validation();
  decisive.clear_structure_validation_rules();
  decisive.clear_structure_table_cell_limits();
  if (decisive.has_picture_description_api()) {
    auto* api = decisive.mutable_picture_description_api();
    api->clear_headers();
    api->clear_timeout();
    api->clear_concurrency();
  }
  if (decisive.has_vlm_pipeline_model_api()) {
    auto* api = decisive.mutable_vlm_pipeline_model_api();
    api->clear_headers();
    api->clear_timeout();
    api->clear_concurrency();
  }
  std::string bytes;
  {
    google::protobuf::io::StringOutputStream stream(&bytes);
    google::protobuf::io::CodedOutputStream coded(&stream);
    coded.SetSerializationDeterministic(true);
    if (!decisive.SerializeToCodedStream(&coded)) {
      throw std::runtime_error("conversion options did not serialize for the parse identity");
    }
  }
  return targets::sha256_hex(bytes);
}

const std::string& settings_digest() {
  static const std::string digest = read_settings_digest();
  return digest;
}

ai::pipestream::document::v1::ParseIdentity parse_identity(
    const pipestream::parse::v1::ConvertDocumentOptions& options) {
  ai::pipestream::document::v1::ParseIdentity identity;
  identity.set_producer(std::string(kServiceVersion));
  identity.set_options_digest(options_digest(options));
  identity.set_settings_digest(settings_digest());
  identity.set_build(std::string(source_digest()));
  return identity;
}

}  // namespace grparse
