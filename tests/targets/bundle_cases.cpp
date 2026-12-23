// The archive: its files, its manifests, its images.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <google/protobuf/util/json_util.h>
#include <google/protobuf/util/message_differencer.h>

#include "grparse/document_render.h"
#include "../../src/targets/bundle.h"
#include "../../src/targets/sha256.h"
#include "../../src/targets/target_step.h"
#include "../../src/targets/zip_writer.h"
#include "support/check.h"

namespace targets_test {

// The same document twice must produce the same archive, byte for byte, and a
// different document must not. Determinism is the whole contract of the
// bundle: without it an archive's digest says nothing about its contents.
void verify_bundles_are_reproducible() {
  const docv1::Document document = sample_document("the same document");
  const std::string first = targets::write_zip(sample_bundle(document));
  const std::string second = targets::write_zip(sample_bundle(document));
  require(first == second, "two bundles of one document must be byte-identical");
  require(targets::sha256_hex(first) == targets::sha256_hex(second),
          "two bundles of one document must hash equal");
  require(!first.empty() && first.starts_with("PK\x03\x04"),
          "the archive must start with a ZIP local file header");

  const docv1::Document changed = sample_document("a different document");
  const std::string other = targets::write_zip(sample_bundle(changed));
  require(targets::sha256_hex(other) != targets::sha256_hex(first),
          "a changed document must change the archive");
}

// The members the bundle is defined to carry, in the order every target
// writes them.
void verify_bundle_carries_the_canonical_file_set() {
  const docv1::Document document = sample_document("members");
  const auto files = sample_bundle(document);
  for (const auto& path : {"document.pb", "exports/markdown.md", "exports/text.txt",
                           "manifest.json", "manifest.pb", "pages/page_0001.png",
                           "pages/page_0002.png", "pictures/pic_0001.png", "response.pb"}) {
    member(files, path);
  }
  require(files.size() == 9, "the bundle carries exactly its own members, not more");
  require(std::ranges::is_sorted(files, {}, &targets::BundleFile::path),
          "bundle members must be sorted by path");
  require(member(files, "pages/page_0001.png").bytes == fake_image(1),
          "page one must carry the bytes behind its own data URI");
  require(member(files, "pictures/pic_0001.png").bytes == fake_image(9),
          "the picture must carry the bytes behind its own data URI");
  require(member(files, "exports/text.txt").bytes == "members",
          "the text export must land verbatim");
  // An unrequested export contributes nothing rather than an empty file.
  require(std::ranges::none_of(files,
                               [](const targets::BundleFile& file) {
                                 return file.path == "exports/html.html";
                               }),
          "an export the request never asked for must not appear");
}

namespace {

// Whether `path` is one of the manifest's own two forms, which no manifest
// describes.
bool is_manifest(const std::string& path) {
  return path == "manifest.json" || path == "manifest.pb";
}

// The bundle's typed index, read back the way a program reads it.
parsev1::BundleManifest bundled_manifest(const std::vector<targets::BundleFile>& files) {
  parsev1::BundleManifest manifest;
  require(manifest.ParseFromString(member(files, "manifest.pb").bytes),
          "manifest.pb must parse as a BundleManifest");
  return manifest;
}

}  // namespace

// The index of a bundle is a typed message, manifest.pb: a reader gets every
// member's path, digest and size from fields, with no JSON to parse.
void verify_the_manifest_is_a_typed_message() {
  const docv1::Document document = sample_document("typed manifest");
  const auto files = sample_bundle(document);
  const parsev1::BundleManifest manifest = bundled_manifest(files);

  require(manifest.generator().starts_with("grparse/"),
          "the manifest names its generator: " + manifest.generator());
  require_equal(manifest.schema_version(), static_cast<uint32_t>(targets::kManifestSchemaVersion),
                "the manifest names its schema version");
  int described = 0;
  for (const auto& file : files) {
    if (is_manifest(file.path)) continue;
    require(described < manifest.files_size(), "the manifest leaves out '" + file.path + "'");
    const parsev1::BundleMember& listed = manifest.files(described++);
    require_equal(listed.path(), file.path, "the manifest lists members in bundle order");
    require_equal(listed.sha256(), targets::sha256_hex(file.bytes),
                  "the manifest's digest for '" + file.path + "' must be the member's own");
    require_equal(listed.size_bytes(), uint64_t{file.bytes.size()},
                  "the manifest's size for '" + file.path + "' must be the member's own");
  }
  require_equal(manifest.files_size(), described,
                "the manifest describes the other members and neither of its own forms");
  require_equal(static_cast<size_t>(described) + 2, files.size(),
                "the bundle holds the manifest's two forms beside what it describes");
}

// manifest.json is for people and is the typed manifest, rendered: read back
// through protobuf's JSON mapping it is the message manifest.pb holds, so
// the two can never state different things.  A member of no bytes still
// states its size, as the JSON manifest always has.
void verify_the_json_manifest_says_what_the_typed_manifest_says() {
  const docv1::Document document = sample_document("two forms");
  parsev1::ConvertDocumentResponse converted = sample_conversion(document);
  converted.mutable_document()->mutable_exports()->set_html("");
  parsev1::TargetResult result;
  const auto files = targets::build_bundle(converted, &result);
  require(member(files, "exports/html.html").bytes.empty(),
          "the requested export that rendered nothing is an empty member");

  const std::string& json = member(files, "manifest.json").bytes;
  parsev1::BundleManifest from_json;
  const auto parsed = google::protobuf::util::JsonStringToMessage(json, &from_json);
  require(parsed.ok(), "manifest.json must be the JSON form of a BundleManifest: " +
                           std::string(parsed.message()));
  require(google::protobuf::util::MessageDifferencer::Equals(from_json, bundled_manifest(files)),
          "manifest.json and manifest.pb must state the same manifest");
  require(json.contains("{\"path\":\"exports/html.html\",\"sha256\":\"" +
                        targets::sha256_hex("") + "\",\"size_bytes\":0}"),
          "an empty member keeps its size in manifest.json: " + json);
}

namespace {

// A very small scanner over manifest.json.  It reads the one fixed shape the
// JSON manifest has had since before it was rendered from a message (keys in
// this order, no whitespace, sizes as bare numbers), so it also holds that
// shape still for whoever reads the file without a schema.
std::string field_after(std::string_view text, size_t* cursor, std::string_view key,
                        bool quoted) {
  const size_t start = text.find(key, *cursor);
  require(start != std::string_view::npos, "the manifest is missing a '" + std::string(key) + "'");
  const size_t value = start + key.size();
  const size_t end = quoted ? text.find('"', value) : text.find_first_of(",}", value);
  require(end != std::string_view::npos, "the manifest ends inside a value");
  *cursor = end;
  return std::string(text.substr(value, end - value));
}

}  // namespace

// Every member's digest and size, as the manifest states them, must be the
// member's own.
void verify_manifest_describes_every_member() {
  const docv1::Document document = sample_document("manifest");
  const auto files = sample_bundle(document);
  const std::string manifest = member(files, "manifest.json").bytes;

  require(manifest.contains("\"generator\":\"grparse/"),
          "the manifest names its generator: " + manifest);
  require(manifest.contains("\"schema_version\":1"), "the manifest names its schema version");
  require(!manifest.contains("manifest.json") && !manifest.contains("manifest.pb"),
          "the manifest must not describe either of its own forms");

  size_t cursor = 0;
  size_t described = 0;
  for (const auto& file : files) {
    if (is_manifest(file.path)) continue;
    const std::string path = field_after(manifest, &cursor, "\"path\":\"", true);
    const std::string digest = field_after(manifest, &cursor, "\"sha256\":\"", true);
    const std::string size = field_after(manifest, &cursor, "\"size_bytes\":", false);
    require(path == file.path, "the manifest lists members in bundle order: " + path);
    require(digest == targets::sha256_hex(file.bytes),
            "the manifest's digest for '" + path + "' must be the member's own");
    require(size == std::to_string(file.bytes.size()),
            "the manifest's size for '" + path + "' must be the member's own");
    ++described;
  }
  require(described + 2 == files.size(), "the manifest describes every other member");

  // The whole text, byte for byte, as the hand-built manifest spelled it:
  // whoever reads manifest.json without a schema sees no change.
  std::string expected = "{\"files\":[";
  for (const auto& file : files) {
    if (is_manifest(file.path)) continue;
    if (expected.back() == '}') expected += ',';
    expected += "{\"path\":\"" + file.path + "\",\"sha256\":\"" +
                targets::sha256_hex(file.bytes) + "\",\"size_bytes\":" +
                std::to_string(file.bytes.size()) + "}";
  }
  expected += "],\"generator\":\"" + bundled_manifest(files).generator() +
              "\",\"schema_version\":1}";
  require_equal(manifest, expected, "manifest.json keeps its exact shape");
}

namespace {

// A picture of the document carrying `uri`, with `mimetype` as the ImageRef's
// own declaration.
void add_picture(docv1::Document* document, const std::string& mimetype, const std::string& uri) {
  auto* picture = document->add_pictures();
  picture->set_self_ref("#/pictures/" + std::to_string(document->pictures_size() - 1));
  picture->mutable_parent()->set_ref("#/body");
  picture->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  picture->set_content_layer(docv1::CONTENT_LAYER_BODY);
  picture->mutable_image()->set_mimetype(mimetype);
  picture->mutable_image()->set_uri(uri);
}

bool has_member(const std::vector<targets::BundleFile>& files, const std::string& path) {
  return std::ranges::find(files, path, &targets::BundleFile::path) != files.end();
}

}  // namespace

// document.pb is the document. Its JSON rendering is an output format like
// any other, so the bundle holds it only when the request asked for it: a
// request that named no JSON output gets no document.json, and pays for no
// second walk over the document and no second copy of it in the store.
void verify_document_json_is_written_only_on_request() {
  const docv1::Document document = sample_document("json on request");

  const auto unasked = sample_bundle(document);
  require(!has_member(unasked, "document.json"),
          "a request that asked for no canonical JSON gets no document.json");
  require(!has_member(unasked, "exports/canonical_json.json"),
          "a request that asked for no canonical JSON gets no canonical JSON export");
  require(has_member(unasked, "document.pb"), "document.pb is always a member");
  for (const auto& entry : bundled_manifest(unasked).files()) {
    require(entry.path() != "document.json", "the manifest lists no member the bundle lacks");
  }

  parsev1::ConvertDocumentResponse asked = sample_conversion(document);
  const std::string rendered = grparse::render_canonical_json(document);
  asked.mutable_document()->mutable_exports()->set_canonical_json(rendered);
  parsev1::TargetResult result;
  const auto files = targets::build_bundle(asked, &result);
  require_equal(member(files, "document.json").bytes, rendered,
                "document.json is the canonical JSON the request asked for");
  require_equal(member(files, "exports/canonical_json.json").bytes, rendered,
                "the canonical JSON export is the same rendering");
  require(files.size() == unasked.size() + 2,
          "asking for canonical JSON adds exactly its two members");
  bool listed = false;
  for (const auto& entry : bundled_manifest(files).files()) {
    listed = listed || entry.path() == "document.json";
  }
  require(listed, "the manifest lists document.json when the bundle holds it");
}

namespace {

// The bundle's own account of the conversion, read back the way a reader of
// the bucket reads it.
parsev1::ConvertDocumentResponse bundled_response(const std::vector<targets::BundleFile>& files) {
  parsev1::ConvertDocumentResponse response;
  require(response.ParseFromString(member(files, "response.pb").bytes),
          "response.pb must parse as a ConvertDocumentResponse");
  return response;
}

}  // namespace

// A reader of the bucket has only the bundle. A conversion that lost a leg
// must look partial there too, and the chunks, findings, read quality and
// offset table the request paid for must be in it, as typed messages.
void verify_the_bundle_carries_the_conversions_status_and_outputs() {
  const docv1::Document document = sample_document("partial");
  parsev1::ConvertDocumentResponse converted = sample_conversion(document);
  converted.set_status(parsev1::CONVERSION_STATUS_PARTIAL_SUCCESS);
  auto* error = converted.add_errors();
  error->set_component_type(parsev1::COMPONENT_TYPE_PIPELINE);
  error->set_module_name("enrich");
  error->set_error_message("the enrich leg was unavailable");
  error->set_category(parsev1::FAILURE_CATEGORY_TIMEOUT);
  auto* chunk = converted.add_chunks();
  chunk->set_filename("sample.pdf");
  chunk->set_text("partial");
  chunk->add_doc_items("#/texts/0");
  auto* finding = converted.add_structure_findings();
  finding->set_rule(parsev1::STRUCTURE_RULE_DEPRECATED_FURNITURE_TREE);
  finding->set_self_ref("#/furniture");
  converted.mutable_confidence()->set_mean_score(0.5);
  auto* offset = converted.add_text_offsets();
  offset->set_self_ref("#/texts/0");
  offset->set_utf_end(7);
  auto* notice = converted.add_option_notices();
  notice->set_option_path("table_mode");
  notice->set_reason(parsev1::OPTION_NOTICE_REASON_IGNORED_SINGLE_IMPLEMENTATION);
  notice->set_message("one table-structure model serves every table_mode");
  converted.set_processing_time(1.25);
  (*converted.mutable_timings())["total"] = 1.25;
  (*converted.mutable_profiling())["total"].set_count(1);

  parsev1::TargetResult result;
  const auto files = targets::build_bundle(converted, &result);
  const parsev1::ConvertDocumentResponse response = bundled_response(files);
  require_equal(static_cast<int>(response.status()),
                static_cast<int>(parsev1::CONVERSION_STATUS_PARTIAL_SUCCESS),
                "the bundle states the conversion's status");
  require_equal(response.errors_size(), 1, "the bundle carries the conversion's errors");
  require_equal(response.errors(0).module_name(), "enrich", "the error names its module");
  require_equal(static_cast<int>(response.errors(0).category()),
                static_cast<int>(parsev1::FAILURE_CATEGORY_TIMEOUT),
                "the error keeps its typed category");
  require_equal(response.document().filename(), "sample.pdf", "the bundle names its source");
  require_equal(response.chunks_size(), 1, "the bundle carries the requested chunks");
  require_equal(response.chunks(0).text(), "partial", "a chunk keeps its text");
  require_equal(response.structure_findings_size(), 1, "the bundle carries the findings");
  require_equal(response.structure_findings(0).self_ref(), "#/furniture",
                "a finding keeps the item it is about");
  require(response.has_confidence() && response.confidence().mean_score() == 0.5,
          "the bundle carries the read quality");
  require_equal(response.text_offsets_size(), 1, "the bundle carries the offset table");
  require_equal(response.text_offsets(0).utf_end(), uint64_t{7}, "an offset row keeps its span");
  require_equal(response.option_notices_size(), 1,
                "the bundle carries the options the conversion did not apply");
  require(response.option_notices(0).option_path() == "table_mode" &&
              response.option_notices(0).reason() ==
                  parsev1::OPTION_NOTICE_REASON_IGNORED_SINGLE_IMPLEMENTATION,
          "a notice keeps its option and its typed reason");

  // What other members already hold is not repeated, and the clock stays
  // out: a timing in the bundle would make two runs over one document
  // disagree byte for byte.
  require(!response.document().has_doc(), "the document is document.pb, not a second copy");
  require(!response.document().has_exports(), "the exports are their own members");
  require(response.processing_time() == 0 && response.timings().empty() &&
              response.profiling().empty(),
          "the bundle carries no timing");
  converted.set_processing_time(7.5);
  (*converted.mutable_timings())["total"] = 7.5;
  parsev1::TargetResult again;
  require(targets::write_zip(targets::build_bundle(converted, &again)) ==
              targets::write_zip(files),
          "a slower run of the same conversion must produce the same archive");
  require(member(files, "manifest.json").bytes.contains("\"path\":\"response.pb\""),
          "the manifest describes response.pb like every other member");
}

// An image the document only refers to, or whose payload does not decode,
// has no bytes to write. The bundle must say which images it left out, in
// the target result the caller reads and in the bundle itself.
void verify_an_image_the_bundle_cannot_write_is_reported() {
  docv1::Document document = sample_document("left out");
  (*document.mutable_pages())[2].mutable_image()->set_uri("https://example.test/pages/2.png");
  add_picture(&document, "image/png", "/OEBPS/images/cover.png");
  add_picture(&document, "image/png", "data:image/png;base64,@@not base64@@");

  parsev1::TargetResult result;
  const auto files = targets::build_bundle(sample_conversion(document), &result);
  require(has_member(files, "pages/page_0001.png") && has_member(files, "pictures/pic_0001.png"),
          "the images the document embeds are still written");
  require(std::ranges::none_of(files,
                               [](const targets::BundleFile& file) {
                                 return file.path.starts_with("pages/page_0002") ||
                                        file.path.starts_with("pictures/pic_0002") ||
                                        file.path.starts_with("pictures/pic_0003");
                               }),
          "an image with no bytes contributes no member");

  require_equal(result.image_issues_size(), 3, "every image left out is reported");
  const auto& page = result.image_issues(0);
  require(page.has_page_no() && page.page_no() == 2, "pages are reported first, by page number");
  require_equal(static_cast<int>(page.reason()),
                static_cast<int>(parsev1::BUNDLE_IMAGE_ISSUE_REASON_NOT_EMBEDDED),
                "a referenced page image is reported as not embedded");
  const auto& referenced = result.image_issues(1);
  require(referenced.has_picture_index() && referenced.picture_index() == 1,
          "a picture is reported by its index in the document");
  require_equal(static_cast<int>(referenced.reason()),
                static_cast<int>(parsev1::BUNDLE_IMAGE_ISSUE_REASON_NOT_EMBEDDED),
                "a referenced picture is reported as not embedded");
  require_equal(referenced.declared_mimetype(), "image/png",
                "the report keeps the type the document declares");
  require(!referenced.has_path(), "an image left out names no member");
  const auto& malformed = result.image_issues(2);
  require(malformed.has_picture_index() && malformed.picture_index() == 2,
          "the malformed picture is reported by its index");
  require_equal(static_cast<int>(malformed.reason()),
                static_cast<int>(parsev1::BUNDLE_IMAGE_ISSUE_REASON_UNDECODABLE),
                "a payload that is not base64 is reported as undecodable");

  // The bucket's reader gets the same list as the RPC's caller.
  const parsev1::ConvertDocumentResponse response = bundled_response(files);
  require_equal(response.target_result().image_issues_size(), 3,
                "response.pb lists the images the bundle left out");
  require_equal(response.target_result().SerializeAsString(), result.SerializeAsString(),
                "response.pb and the target result report the same images");

  // The list is one bundle's: building again into the same result restates
  // it instead of doubling it.
  targets::build_bundle(sample_conversion(document), &result);
  require_equal(result.image_issues_size(), 3, "a second bundle replaces the first one's list");

  // The same report through the step a request actually runs.
  parsev1::Target target;
  target.mutable_zip();
  parsev1::TargetResult delivered;
  require(targets::deliver(target, sample_conversion(document), &delivered).ok(),
          "a zip target with an image left out still delivers");
  require_equal(delivered.image_issues_size(), 3, "the delivery reports the images left out");
}

// A member's extension is a claim about its bytes. It comes from the bytes'
// own signature, else from the media type the document declares; when
// neither names a type the bundle knows, the member says so instead of
// calling itself a PNG.
// An image whose bytes are in ImageRef.data is a member like one spelled as
// a data: URI, and is not reported as left out.
void verify_an_image_in_the_data_field_is_a_member() {
  docv1::Document document = sample_document("held");
  document.clear_pictures();
  document.clear_pages();
  add_picture(&document, "image/png", "");
  document.mutable_pictures(0)->mutable_image()->set_data(fake_image(21));
  // Bytes with no declared type: the signature names the member.
  add_picture(&document, "", "");
  document.mutable_pictures(1)->mutable_image()->set_data(fake_image(22));
  docv1::PageItem& page = (*document.mutable_pages())[1];
  page.set_page_no(1);
  page.mutable_image()->set_mimetype("image/png");
  page.mutable_image()->set_data(fake_image(23));

  parsev1::TargetResult result;
  const auto files = targets::build_bundle(sample_conversion(document), &result);
  require(has_member(files, "pictures/pic_0001.png") &&
              member(files, "pictures/pic_0001.png").bytes == fake_image(21),
          "a picture held as bytes is written byte for byte");
  require(has_member(files, "pictures/pic_0002.png") &&
              member(files, "pictures/pic_0002.png").bytes == fake_image(22),
          "its type comes from the bytes when the ref declares none");
  require(has_member(files, "pages/page_0001.png") &&
              member(files, "pages/page_0001.png").bytes == fake_image(23),
          "a page image held as bytes is written too");
  require_equal(result.image_issues_size(), 0, "nothing is reported as left out");
}

void verify_an_image_member_is_never_named_for_a_type_it_is_not() {
  docv1::Document document = sample_document("types");
  document.clear_pictures();
  const std::string gif = "GIF89a" + std::string(32, '\x01');
  const std::string svg = "<svg xmlns=\"http://www.w3.org/2000/svg\"/>";
  const std::string jpeg = "\xFF\xD8\xFF\xE0" + std::string(32, '\x02');
  const std::string metafile = std::string("\x01\x00\x00\x00", 4) + std::string(32, '\x03');
  const std::string unknown = std::string("\x00\x07\x00\x07", 4) + std::string(32, '\x04');
  add_picture(&document, "image/gif", data_uri("image/gif", gif));
  add_picture(&document, "image/svg+xml", data_uri("image/svg+xml", svg));
  // The bytes outrank a declaration that contradicts them.
  add_picture(&document, "image/png", data_uri("image/png", jpeg));
  // No signature the bundle reads: the data URI's media type decides, with
  // its case and parameters set aside.
  add_picture(&document, "", data_uri("Image/EMF;name=a.emf", metafile));
  // The data URI declares nothing useful: the ImageRef's own type decides.
  add_picture(&document, "image/x-wmf", data_uri("application/octet-stream", metafile));
  add_picture(&document, "image/x-made-up", data_uri("image/x-made-up", unknown));

  parsev1::TargetResult result;
  const auto files = targets::build_bundle(sample_conversion(document), &result);
  const struct {
    std::string path;
    const std::string* bytes;
  } expected[] = {
      {"pictures/pic_0001.gif", &gif},  {"pictures/pic_0002.svg", &svg},
      {"pictures/pic_0003.jpg", &jpeg}, {"pictures/pic_0004.emf", &metafile},
      {"pictures/pic_0005.wmf", &metafile}, {"pictures/pic_0006.bin", &unknown},
  };
  for (const auto& one : expected) {
    require(has_member(files, one.path), "the bundle must carry '" + one.path + "'");
    require(member(files, one.path).bytes == *one.bytes,
            "'" + one.path + "' must carry its picture's own bytes");
  }
  require(std::ranges::none_of(files,
                               [](const targets::BundleFile& file) {
                                 return file.path.starts_with("pictures/") &&
                                        file.path.ends_with(".png");
                               }),
          "no picture here is a PNG, so none may be named one");

  require_equal(result.image_issues_size(), 1, "only the image of unknown type is reported");
  const auto& issue = result.image_issues(0);
  require_equal(static_cast<int>(issue.reason()),
                static_cast<int>(parsev1::BUNDLE_IMAGE_ISSUE_REASON_UNKNOWN_TYPE),
                "an image neither its bytes nor its declaration can name is reported");
  require(issue.has_picture_index() && issue.picture_index() == 5,
          "the report names the picture");
  require_equal(issue.declared_mimetype(), "image/x-made-up",
                "the report keeps the type the document declares");
  require_equal(issue.path(), "pictures/pic_0006.bin",
                "the report names the member the bytes were written to");
}

}  // namespace targets_test

