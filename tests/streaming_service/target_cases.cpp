// The exports and delivery targets of a unary conversion.

#include "cases.h"
#include "common.h"

#include <chrono>
#include <cstdlib>
#include <string>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "google/rpc/status.pb.h"
#include "../../src/targets/bundle.h"
#include "../../src/targets/zip_writer.h"
#include "support/check.h"

namespace streaming_service_test {

// Every requested output format renders in one response; leaving to_formats
// empty keeps the plain-text default alone.
void verify_unary_multi_format_exports(TestServer* server) {
  auto client = server->unary_stub();
  auto request = unary_request();
  auto* options = request.mutable_request()->mutable_options();
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_MARKDOWN);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_HTML);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_JSON);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_DOCTAGS);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_DOCLANG);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_VTT);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_HTML_SPLIT_PAGE);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_YAML);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_CANONICAL_JSON);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_GDOCS_JSON);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.ok(), "multi-format conversion failed: " + status.error_message());

  const auto& exports = response.response().document().exports();
  require(exports.text() == "one\ntwo\nthree", "multi-format text export");
  require(exports.has_md() && exports.md() == "one\n\ntwo\n\nthree",
          "multi-format markdown export: " + exports.md());
  require(exports.has_html() &&
              exports.html().contains("<p>one</p>") &&
              exports.html().starts_with("<!DOCTYPE html>"),
          "multi-format html export: " + exports.html());
  require(exports.has_json() &&
              exports.json().contains("\"texts\"") &&
              exports.json().contains("\"self_ref\""),
          "multi-format json export");
  // The CV pages carry provenance, so the doctags text items may carry loc
  // tokens between the tag and the content.
  require(exports.has_doctags() && exports.doctags().starts_with("<doctag>") &&
              exports.doctags().contains("one</text>"),
          "multi-format doctags export: " + exports.doctags());
  require(exports.has_doclang() &&
              exports.doclang().starts_with(
                  "<doclang xmlns=\"http://docling-project.org/ns/doclang/v1\">"),
          "multi-format doclang export: " + exports.doclang());
  require(exports.has_vtt() && exports.vtt() == "WEBVTT",
          "an untimed document's vtt export is the bare header: " + exports.vtt());
  require(exports.has_html_split_page() &&
              exports.html_split_page().contains("<div class='page'>"),
          "multi-format split-page export");
  require(exports.has_yaml() && exports.yaml().contains("texts:"),
          "multi-format yaml export: " + exports.yaml().substr(0, 200));
  require(exports.has_canonical_json() &&
              exports.canonical_json().contains("\"DoclingDocument\"") &&
              exports.canonical_json().contains("\"$ref\""),
          "multi-format canonical export: " +
              exports.canonical_json().substr(0, 200));
  require(exports.has_gdocs_json() &&
              exports.gdocs_json().contains("\"namedStyleType\": \"NORMAL_TEXT\"") &&
              exports.gdocs_json().contains("\"inlineImagePlaceholders\""),
          "multi-format Docs export: " + exports.gdocs_json().substr(0, 200));

  auto default_request = unary_request();
  default_request.mutable_request()->mutable_options()->clear_to_formats();
  grpc::ClientContext default_context;
  default_context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse default_response;
  const grpc::Status default_status =
      client->ConvertSource(&default_context, default_request, &default_response);
  require(default_status.ok(),
          "default-format conversion failed: " + default_status.error_message());
  const auto& default_exports = default_response.response().document().exports();
  require(default_exports.has_text() && !default_exports.has_md() &&
              !default_exports.has_html() && !default_exports.has_json() &&
              !default_exports.has_doctags() && !default_exports.has_doclang() &&
              !default_exports.has_vtt() && !default_exports.has_html_split_page() &&
              !default_exports.has_yaml() && !default_exports.has_gdocs_json(),
          "empty to_formats must keep the plain-text default alone");
}

// A ZipTarget is additive delivery: the archive rides beside a response body
// that is still complete, and two identical conversions produce the same
// archive bytes.
void verify_unary_zip_target_delivers_an_archive(TestServer* server) {
  auto client = server->unary_stub();
  auto request = unary_request();
  request.mutable_request()->mutable_target()->mutable_zip();

  const auto convert = [&client, &request] {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.ok(), "zip-target conversion failed: " + status.error_message());
    return response;
  };

  const auto response = convert();
  require(response.response().has_target_result(), "a zip target must deliver a result");
  const auto& delivered = response.response().target_result();
  require(delivered.has_archive(), "a zip target delivers an archive");
  require(delivered.archive().starts_with("PK\x03\x04"),
          "the archive must be a ZIP");
  require(delivered.objects().empty(), "a zip target writes no objects");
  require(response.response().document().doc().texts_size() == 3 &&
              response.response().document().exports().text() == "one\ntwo\nthree",
          "the response body stays complete beside the archive");

  require(convert().response().target_result().archive() == delivered.archive(),
          "two identical conversions must deliver identical archives");

  // The archive is the bundle of the very response the caller holds, status
  // and errors included: whoever reads the delivered bundle and whoever
  // reads the RPC response are told the same thing about the conversion.
  require(response.response().status() == pipestream::parse::v1::CONVERSION_STATUS_SUCCESS,
          "the conversion succeeded");
  pipestream::parse::v1::TargetResult rebuilt;
  require(grparse::targets::write_zip(
              grparse::targets::build_bundle(response.response(), &rebuilt)) ==
              delivered.archive(),
          "the delivered archive must be the bundle of the response the caller received");
}

// The repository target is an add-on: a server with no repository configured
// turns it down by name before it converts anything, and a configured
// repository that cannot be reached costs the caller the save, never the
// conversion, and never reads as a save.
void verify_unary_repository_target_is_refused_or_reported(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  auto client = server->unary_stub();
  auto request = unary_request();
  auto* repository = request.mutable_request()->mutable_target()->mutable_repository();
  repository->set_account_id("acme");
  repository->set_datasource_id("contracts");
  repository->set_doc_id("doc-1");
  repository->set_create(true);
  {
    ::unsetenv("GRPARSE_REPOSITORY_TARGET");
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
            "a repository target on a server with no repository must be refused; got " +
                status.error_message());
    google::rpc::Status rich;
    parsev1::OptionRejection rejection;
    require(rich.ParseFromString(status.error_details()) && rich.details_size() == 1 &&
                rich.details(0).UnpackTo(&rejection),
            "the repository refusal carries an OptionRejection");
    require(rejection.option_path() == "target.repository" &&
                rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_ALLOWED,
            "the OptionRejection names the repository target as not allowed; got " +
                rejection.ShortDebugString());
  }
  // Nothing listens on loopback's discard port.
  ::setenv("GRPARSE_REPOSITORY_TARGET", "127.0.0.1:9", 1);
  ::setenv("GRPARSE_REPOSITORY_TIMEOUT_SECONDS", "5", 1);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 30s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  ::unsetenv("GRPARSE_REPOSITORY_TARGET");
  ::unsetenv("GRPARSE_REPOSITORY_TIMEOUT_SECONDS");
  require(status.ok(), "an unreachable repository must not fail the conversion: " +
                           status.error_message());
  const auto& converted = response.response();
  require(converted.document().doc().texts_size() == 3 &&
              converted.document().exports().text() == "one\ntwo\nthree",
          "the response body stays complete when the save did not commit");
  require(converted.status() == pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS,
          "a save that did not commit makes the conversion a partial success");
  bool reported = false;
  for (const auto& error : converted.errors()) {
    reported = reported ||
               (error.module_name() == "target-delivery" &&
                error.category() == pipestream::parse::v1::FAILURE_CATEGORY_TARGET_UNAVAILABLE);
  }
  require(reported, "the failed save is an error item of category TARGET_UNAVAILABLE");
  const auto& delivered = converted.target_result();
  require(!delivered.has_repository() && delivered.objects().empty(),
          "a save that did not commit reports no accession and no objects");
  require(delivered.has_repository_failure(), "the response says why the save did not commit");
  const auto reason = delivered.repository_failure().reason();
  require(reason == parsev1::REPOSITORY_FAILURE_REASON_UNREACHABLE ||
              reason == parsev1::REPOSITORY_FAILURE_REASON_DEADLINE_EXCEEDED,
          "an unreachable repository is reported as unreachable; got " +
              delivered.repository_failure().ShortDebugString());
  require(!delivered.repository_failure().operation_id().empty(),
          "the failure names the operation id an outcome lookup needs");
}

// The targets the wire declares but this server does not serve say so by
// name, and the ones it treats as the default deliver nothing extra.
void verify_unary_unimplemented_targets_are_refused(TestServer* server) {
  auto client = server->unary_stub();
  const auto refuse = [&client](auto&& select, const std::string& name) {
    auto request = unary_request();
    select(request.mutable_request()->mutable_target());
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::UNIMPLEMENTED,
            "target '" + name + "' must be refused as unimplemented, not answered");
    require(status.error_message().contains(name),
            "the refusal names the target: " + status.error_message());
  };
  refuse([](pipestream::parse::v1::Target* target) { target->mutable_put()->set_url("http://sink"); },
         "put");
  refuse([](pipestream::parse::v1::Target* target) { target->mutable_presigned_url(); },
         "presigned_url");

  auto inbody = unary_request();
  inbody.mutable_request()->mutable_target()->mutable_inbody();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, inbody, &response);
  require(status.ok(), "an inbody target is the default: " + status.error_message());
  require(!response.response().has_target_result(),
          "an inbody target delivers nothing beside the response body");
}

}  // namespace streaming_service_test
