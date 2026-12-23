// What a save stores, replaces and keeps, and how a failed one is reported.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "../../src/targets/bundle.h"
#include "../../src/targets/repository_target.h"
#include "../../src/targets/sha256.h"
#include "../../src/targets/target_step.h"
#include "support/check.h"

namespace repository_target_test {

namespace {

repov1::NodeAddress sample_address() {
  repov1::NodeAddress address;
  address.set_doc_id("doc-1");
  address.set_graph_address_id("contracts");
  address.set_account_id("acme");
  address.set_graph_id("intake:acme");
  return address;
}

const FakeRepository::StoredBlob& blob(const FakeRepository::Revision& revision,
                                       std::string_view blob_id) {
  for (const auto& stored : revision.blobs) {
    if (stored.blob.blob_id() == blob_id) return stored;
  }
  throw std::runtime_error("the revision holds no blob " + std::string(blob_id));
}

// The parser results a revision stores, decoded.
repov1::Document parsed(const FakeRepository::Revision& revision) {
  require(!revision.parsed.empty(), "the revision holds a PARSED part");
  repov1::Document fragment;
  require(fragment.ParseFromString(revision.parsed), "the stored PARSED part parses");
  return fragment;
}

std::string member(const std::vector<targets::BundleFile>& files, const std::string& path) {
  for (const auto& file : files) {
    if (file.path == path) return file.bytes;
  }
  throw std::runtime_error("the bundle holds no " + path);
}

// This target's own entry of them.
repov1::ParserResult grparse_result(const repov1::Document& fragment) {
  const auto found = fragment.parser_results().find("grparse");
  require(found != fragment.parser_results().end(), "the parser results hold a grparse entry");
  return found->second;
}

std::set<repov2::DocumentPart> parts_put(const repov2::UploadHeader& header) {
  std::set<repov2::DocumentPart> parts;
  for (const auto& write : header.save().writes()) {
    if (write.action() == repov2::WRITE_ACTION_PUT) parts.insert(write.selector().part());
  }
  return parts;
}

}  // namespace

void verify_a_create_stores_the_document_typed_and_the_response_in_one_accession() {
  RepositoryFixture fixture;
  const std::string address = fixture.address();
  ScopedEnv configured("GRPARSE_REPOSITORY_TARGET", address.c_str());
  ScopedEnv token("GRPARSE_REPOSITORY_API_TOKEN", kToken);
  parsev1::Target target;
  *target.mutable_repository() = sample_target();
  target.mutable_repository()->set_connector_id("s3-crawler");
  target.mutable_repository()->set_drive("cold");
  const parsev1::ConvertDocumentResponse converted = sample_conversion();

  parsev1::TargetResult result;
  const grpc::Status status = targets::deliver(target, converted, &result);
  require(status.ok(), "the save commits: " + status.error_message());

  // What the bundle holds is what the repository holds.
  parsev1::TargetResult bundle_result;
  const auto files = targets::build_bundle(converted, &bundle_result);
  const auto history = fixture.repository.revisions(sample_address());
  require_equal(history.size(), size_t{1}, "one accession, one revision");
  const auto& revision = history.front();

  // The Document: a typed parser result, not a file.
  const repov1::Document fragment = parsed(revision);
  require_equal(fragment.doc_id(), "doc-1", "the fragment names its document");
  require_equal(fragment.parser_results_size(), 1, "one parser result");
  const repov1::ParserResult ours = grparse_result(fragment);
  require_equal(ours.parser_name(), "grparse", "the result names its parser as its key does");
  require(!ours.parser_version().empty(), "and the version that ran");
  require_equal(ours.document().shape().type_url(), kDocumentTypeUrl,
                "the shape is typed as the Document");
  require(ours.document().shape().value() == member(files, "document.pb"),
          "the shape's bytes are the bundle's document.pb, byte for byte");
  docv1::Document stored_document;
  require(ours.document().shape().UnpackTo(&stored_document), "the shape unpacks as a Document");
  require(stored_document.SerializeAsString() == converted.document().doc().SerializeAsString(),
          "the stored Document is the converted one");
  require(!ours.document().has_extracted_fields() && ours.document().metadata().empty() &&
              ours.metadata().empty(),
          "nothing is copied out of the Document into untyped fields");
  require_equal(static_cast<int>(ours.status()), static_cast<int>(repov1::PARSE_STATUS_PARTIAL),
                "a partial conversion is a partial parse in the repository");
  require_equal(ours.error(), "ocr: page 3 was unreadable", "with the conversion's errors as why");
  require(!ours.has_parsed_date(),
          "no clock is recorded, so the same conversion is the same bytes");

  // response.pb: the one blob.
  require_equal(revision.blobs.size(), size_t{1}, "the revision holds one blob");
  const auto& response_blob = blob(revision, "grparse:response.pb");
  require(response_blob.bytes == member(files, "response.pb"),
          "the stored response.pb is the bundle's, byte for byte");
  parsev1::ConvertDocumentResponse stored_response;
  require(stored_response.ParseFromString(response_blob.bytes),
          "the stored response.pb is a ConvertDocumentResponse");
  require_equal(static_cast<int>(stored_response.status()),
                static_cast<int>(parsev1::CONVERSION_STATUS_PARTIAL_SUCCESS),
                "a partial conversion reads as partial in the repository");
  require_equal(stored_response.errors_size(), 1, "the conversion's errors are stored with it");
  require_equal(response_blob.blob.filename(), "response.pb", "the blob's filename");
  require_equal(response_blob.blob.mime_type(), "application/x-protobuf", "the media type");
  require_equal(response_blob.blob.schema_subject(), "ai/pipestream/parse/v1/parse_types.proto",
                "the response's schema subject");
  require_equal(response_blob.blob.checksum(), targets::sha256_hex(response_blob.bytes),
                "the declared SHA-256");
  require_equal(response_blob.blob.size_bytes(), static_cast<int64_t>(response_blob.bytes.size()),
                "the declared length");

  // The document's identity, and who wrote it.
  require_equal(revision.core.doc_id(), "doc-1", "the document id");
  require_equal(revision.core.ownership().account_id(), "acme", "the owning account");
  require_equal(revision.core.ownership().datasource_id(), "contracts", "the datasource");
  require_equal(revision.core.ownership().connector_id(), "s3-crawler", "the connector");
  require_equal(revision.owner.intake().datasource_id(), "contracts", "the intake writer");
  require_equal(revision.owner.intake().connector_id(), "s3-crawler", "the writer's connector");
  require_equal(revision.drive, "cold", "the drive the request named");

  // How it travelled: one call, the parser result in data frames as the
  // PARSED part, a declared length and digest so a replay needs no bytes.
  require_equal(fixture.repository.uploads(), 1, "one upload call");
  require_equal(fixture.repository.reads() + fixture.repository.part_reads(), 0,
                "a create reads nothing first");
  require(fixture.repository.data_frames() >= 3,
          "a Document of this size crosses several data frames");
  const auto header = fixture.repository.headers().front();
  require(!header.has_blob_id(), "no raw blob is streamed");
  require_equal(static_cast<int>(header.encoded_part().selector().part()),
                static_cast<int>(repov2::DOCUMENT_PART_PARSED), "the streamed part is PARSED");
  require_equal(header.declared_length(), static_cast<int64_t>(revision.parsed.size()),
                "the header declares the streamed length");
  require_equal(header.expected_sha256(), targets::sha256_hex(revision.parsed),
                "the header declares the streamed digest");
  require(parts_put(header) ==
              std::set<repov2::DocumentPart>{repov2::DOCUMENT_PART_CORE,
                                             repov2::DOCUMENT_PART_BLOBS,
                                             repov2::DOCUMENT_PART_PARSED},
          "a create writes CORE, BLOBS and PARSED");
  require(header.save().expected().none(), "a create expects no document");

  // What the caller is told.
  require(result.has_repository(), "the result carries the accession");
  require(!result.has_repository_failure(), "a committed save reports no failure");
  require_equal(result.repository().doc_id(), "doc-1", "the saved address: doc_id");
  require_equal(result.repository().graph_address_id(), "contracts", "graph_address_id");
  require_equal(result.repository().account_id(), "acme", "account_id");
  require_equal(result.repository().graph_id(), "intake:acme", "graph_id");
  require_equal(result.repository().revision(), int64_t{1}, "the committed revision");
  require(!result.repository().has_previous_revision(), "a create replaced nothing");
  require(!result.repository().replayed(), "a first save is not a replay");
  require(result.repository().has_committed_at(), "the commit time is passed on");
  require(result.repository().operation_id().starts_with("grparse-"),
          "an unnamed operation gets a derived id");
  require_equal(result.objects_size(), 1, "the one blob is listed");
  require_equal(result.objects(0).key(), "grparse:response.pb", "it is response.pb");
  require_equal(result.objects(0).size_bytes(), response_blob.bytes.size(), "with its size");
  require(!result.has_archive(), "a repository target builds no archive");
}

void verify_a_clean_conversion_is_a_clean_parse_with_no_error_text() {
  RepositoryFixture fixture;
  parsev1::ConvertDocumentResponse converted = sample_conversion();
  converted.set_status(parsev1::CONVERSION_STATUS_SUCCESS);
  converted.clear_errors();
  parsev1::TargetResult scratch;
  const auto files = targets::build_bundle(converted, &scratch);
  parsev1::TargetResult result;
  require(targets::deliver_repository(fixture.config(), sample_target(), files, &result).ok(),
          "the save commits");
  const repov1::Document fragment = parsed(fixture.repository.revisions(sample_address()).front());
  require_equal(static_cast<int>(grparse_result(fragment).status()),
                static_cast<int>(repov1::PARSE_STATUS_OK), "a successful conversion is OK");
  require(grparse_result(fragment).error().empty(), "and carries no error text");
}

void verify_the_same_conversion_saved_twice_replays_without_sending_bytes() {
  RepositoryFixture fixture;
  parsev1::TargetResult bundle_result;
  const auto files = targets::build_bundle(sample_conversion(), &bundle_result);
  parsev1::TargetResult first;
  require(targets::deliver_repository(fixture.config(), sample_target(), files, &first).ok(),
          "the first save commits");
  const int frames_after_first = fixture.repository.data_frames();

  parsev1::TargetResult second;
  const grpc::Status status =
      targets::deliver_repository(fixture.config(), sample_target(), files, &second);
  require(status.ok(), "the same save again succeeds: " + status.error_message());
  require(second.repository().replayed(), "the repository's replay is reported as one");
  require_equal(second.repository().revision(), int64_t{1}, "the replay names the same revision");
  require_equal(second.repository().operation_id(), first.repository().operation_id(),
                "the same content derives the same operation id");
  require_equal(fixture.repository.revisions(sample_address()).size(), size_t{1},
                "a replay writes no new revision");
  require_equal(fixture.repository.data_frames(), frames_after_first,
                "a replay sends no bytes");
}

void verify_a_stale_expectation_is_a_typed_conflict_not_a_save() {
  RepositoryFixture fixture;
  parsev1::TargetResult scratch;
  const auto first_files = targets::build_bundle(sample_conversion("first"), &scratch);
  parsev1::TargetResult first;
  require(targets::deliver_repository(fixture.config(), sample_target(), first_files, &first).ok(),
          "the first save commits");

  // A different conversion that still believes the document does not exist.
  const auto other_files = targets::build_bundle(sample_conversion("second"), &scratch);
  parsev1::TargetResult result;
  const grpc::Status status =
      targets::deliver_repository(fixture.config(), sample_target(), other_files, &result);
  require_equal(static_cast<int>(status.error_code()),
                static_cast<int>(grpc::StatusCode::UNAVAILABLE),
                "a refused save is a failed delivery, never the caller's INVALID_ARGUMENT");
  require(status.error_message().find("ABORTED") != std::string::npos,
          "the message carries the repository's own status");
  require(!result.has_repository(), "a refused save reports no accession");
  require_equal(result.objects_size(), 0, "a refused save lists no objects");
  const auto& failure = result.repository_failure();
  require_equal(static_cast<int>(failure.reason()),
                static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_REVISION_CONFLICT),
                "the failure is a revision conflict");
  require_equal(failure.grpc_status_code(), static_cast<int>(grpc::StatusCode::ABORTED),
                "the repository's status code");
  require_equal(failure.current_revision(), int64_t{1},
                "the conflict carries the document's current revision");
  require(failure.has_current_is_tombstone() && !failure.current_is_tombstone(),
          "and whether it is a tombstone");
  require(!failure.operation_id().empty(), "the failure names the operation for a lookup");
  require_equal(fixture.repository.revisions(sample_address()).size(), size_t{1},
                "nothing was written over the first save");
}

void verify_an_update_replaces_its_own_content_and_keeps_everyone_elses() {
  RepositoryFixture fixture;
  // The document as other writers left it: the source file, another parser's
  // result, and the two blobs this target stored before the Document became
  // a typed parser result.
  fixture.repository.seed(sample_address(), "source-file", "%PDF-1.7 the original");
  fixture.repository.seed(sample_address(), "grparse:document.pb", "an earlier layout's Document");
  fixture.repository.seed(sample_address(), "grparse:response.pb", "an earlier layout's response");
  repov1::ParserResult tika;
  tika.set_parser_name("tika");
  tika.set_parser_version("3.1");
  tika.set_status(repov1::PARSE_STATUS_OK);
  tika.set_config_fingerprint("tika-config-7");
  (*tika.mutable_metadata())["pages"] = "12";
  fixture.repository.seed_parser_result(sample_address(), tika);
  parsev1::TargetResult scratch;

  parsev1::RepositoryTarget onto_first = sample_target();
  onto_first.set_revision(1);
  const auto first_files = targets::build_bundle(sample_conversion("first parse"), &scratch);
  parsev1::TargetResult first;
  grpc::Status status =
      targets::deliver_repository(fixture.config(), onto_first, first_files, &first);
  require(status.ok(), "a save onto an existing revision commits: " + status.error_message());
  require_equal(first.repository().revision(), int64_t{2}, "the new revision");
  require_equal(first.repository().previous_revision(), int64_t{1}, "the revision it replaced");
  require_equal(fixture.repository.reads(), 1, "the expected revision is read once");
  require_equal(fixture.repository.part_reads(), 1, "and its parser results once");

  parsev1::RepositoryTarget onto_second = sample_target();
  onto_second.set_revision(2);
  const auto second_files = targets::build_bundle(sample_conversion("second parse"), &scratch);
  parsev1::TargetResult second;
  status = targets::deliver_repository(fixture.config(), onto_second, second_files, &second);
  require(status.ok(), "a re-parse saves over the first: " + status.error_message());
  require_equal(second.repository().revision(), int64_t{3}, "the re-parse's revision");

  const auto history = fixture.repository.revisions(sample_address());
  require_equal(history.size(), size_t{3}, "three revisions in all");
  const auto& latest = history.back();
  require_equal(latest.blobs.size(), size_t{2},
                "the other writer's blob and this target's one, no stale copies");
  require_equal(blob(latest, "source-file").bytes, "%PDF-1.7 the original",
                "the other writer's blob is kept with its bytes");
  require_equal(blob(latest, "source-file").blob.filename(), "source.pdf",
                "and with what it said about itself");
  require(blob(latest, "grparse:response.pb").bytes == member(second_files, "response.pb"),
          "response.pb is the re-parse's");

  // The parser results: this target's entry replaced, the other parser's
  // exactly as it was.
  const repov1::Document fragment = parsed(latest);
  require_equal(fragment.parser_results_size(), 2, "both parsers' results, one entry each");
  require(fragment.parser_results().at("tika").SerializeAsString() == tika.SerializeAsString(),
          "the other parser's result is kept as it was");
  require(grparse_result(fragment).document().shape().value() ==
              member(second_files, "document.pb"),
          "the grparse result is the re-parse's Document");
  require_equal(latest.core.doc_id(), "doc-1", "the document's identity is carried, not rewritten");
  // An update addresses the document and writes no CORE.
  const auto header = fixture.repository.headers().back();
  require(header.save().target().has_address(), "an update names the full address");
  require(parts_put(header) == std::set<repov2::DocumentPart>{repov2::DOCUMENT_PART_BLOBS,
                                                              repov2::DOCUMENT_PART_PARSED},
          "an update writes BLOBS and PARSED");
  require(header.save().document().doc_id().empty() && !header.save().document().has_ownership(),
          "an update sends no CORE content");
}

void verify_parser_results_that_do_not_read_back_whole_stop_the_save() {
  RepositoryFixture fixture;
  fixture.repository.seed(sample_address(), "source-file", "%PDF-1.7 the original");
  repov1::ParserResult tika;
  tika.set_parser_name("tika");
  tika.set_status(repov1::PARSE_STATUS_OK);
  fixture.repository.seed_parser_result(sample_address(), tika);
  fixture.repository.end_the_next_read_early();
  parsev1::TargetResult scratch;
  const auto files = targets::build_bundle(sample_conversion(), &scratch);
  parsev1::RepositoryTarget target = sample_target();
  target.set_revision(1);

  parsev1::TargetResult result;
  const grpc::Status status = targets::deliver_repository(fixture.config(), target, files, &result);
  require(!status.ok(), "a read that ended without its completion is not trusted");
  require_equal(static_cast<int>(result.repository_failure().reason()),
                static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_PROTOCOL),
                "the failure is a protocol break");
  require_equal(fixture.repository.uploads(), 0,
                "and nothing is saved over results that were not read whole");
  require_equal(fixture.repository.revisions(sample_address()).size(), size_t{1},
                "the document is as it was");
}

void verify_an_oversized_response_takes_a_second_accession() {
  RepositoryFixture fixture;
  targets::RepositoryConfig config = fixture.config();
  config.inline_budget_bytes = 16;
  parsev1::TargetResult scratch;
  const auto files = targets::build_bundle(sample_conversion(), &scratch);
  parsev1::RepositoryTarget target = sample_target();
  target.set_operation_id("crawl-42");

  parsev1::TargetResult result;
  const grpc::Status status = targets::deliver_repository(config, target, files, &result);
  require(status.ok(), "the two-accession save commits: " + status.error_message());
  require_equal(fixture.repository.uploads(), 2, "two upload calls");
  const auto headers = fixture.repository.headers();
  require_equal(headers[0].save().operation_id(), "crawl-42", "the request's operation id");
  require(parts_put(headers[0]) == std::set<repov2::DocumentPart>{repov2::DOCUMENT_PART_CORE,
                                                                  repov2::DOCUMENT_PART_PARSED},
          "the first accession writes no blob part when it has no blob to store");
  require_equal(headers[1].save().operation_id(), "crawl-42/response",
                "the second accession's operation id");
  require_equal(headers[1].blob_id(), "grparse:response.pb", "the second call streams response.pb");
  require_equal(headers[1].save().expected().revision(), int64_t{1},
                "the second accession expects the first one's revision");

  const auto history = fixture.repository.revisions(sample_address());
  require_equal(history.size(), size_t{2}, "two revisions");
  require_equal(history[0].blobs.size(), size_t{0}, "the first holds the Document alone");
  require(grparse_result(parsed(history[0])).document().shape().value() ==
              member(files, "document.pb"),
          "as the typed parser result");
  require(history[1].parsed == history[0].parsed, "the second keeps the parser result");
  require(blob(history[1], "grparse:response.pb").bytes == member(files, "response.pb"),
          "and adds response.pb, byte for byte");
  require_equal(result.repository().revision(), int64_t{2},
                "the result names the revision that holds both");
  require_equal(result.repository().operation_id(), "crawl-42", "under the request's id");
  require(!result.repository().has_previous_revision(), "the save as a whole replaced nothing");
  require_equal(result.objects_size(), 1, "the blob is listed");
}

void verify_a_first_accession_with_no_blob_to_keep_empties_this_targets_stale_ones() {
  RepositoryFixture fixture;
  // Only this target's own blobs, from an earlier save; the new response is
  // too large to ride, so the first accession has no blob to put.
  fixture.repository.seed(sample_address(), "grparse:document.pb", "an earlier layout's Document");
  fixture.repository.seed(sample_address(), "grparse:response.pb", "an earlier response");
  targets::RepositoryConfig config = fixture.config();
  config.inline_budget_bytes = 16;
  fixture.repository.refuse_upload(
      2, grpc::Status(grpc::StatusCode::UNAVAILABLE, "the repository went away"));
  parsev1::TargetResult scratch;
  const auto files = targets::build_bundle(sample_conversion(), &scratch);
  parsev1::RepositoryTarget target = sample_target();
  target.set_revision(1);

  parsev1::TargetResult result;
  require(!targets::deliver_repository(config, target, files, &result).ok(),
          "the save as a whole failed at its second accession");
  const auto history = fixture.repository.revisions(sample_address());
  require_equal(history.size(), size_t{2}, "the first accession committed");
  require_equal(history[1].blobs.size(), size_t{0},
                "and left no earlier response beside the new Document");
  const repov2::UploadHeader first_header = fixture.repository.headers().front();
  require(std::ranges::any_of(first_header.save().writes(), [](const repov2::PartWrite& write) {
            return write.selector().part() == repov2::DOCUMENT_PART_BLOBS &&
                   write.action() == repov2::WRITE_ACTION_EMPTY;
          }),
          "by writing the blob part empty");
}

void verify_a_second_accession_that_fails_says_what_did_commit() {
  RepositoryFixture fixture;
  fixture.repository.refuse_upload(
      2, grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED, "Save buffer budget exhausted"));
  targets::RepositoryConfig config = fixture.config();
  config.inline_budget_bytes = 16;
  parsev1::TargetResult scratch;
  const auto files = targets::build_bundle(sample_conversion(), &scratch);

  parsev1::TargetResult result;
  const grpc::Status status =
      targets::deliver_repository(config, sample_target(), files, &result);
  require(!status.ok(), "a save whose second accession failed is not a success");
  require(!result.has_repository(), "and reports no finished accession");
  const auto& failure = result.repository_failure();
  require_equal(static_cast<int>(failure.reason()),
                static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_RESOURCE_EXHAUSTED),
                "the repository's refusal, classified");
  require_equal(failure.message(), "Save buffer budget exhausted",
                "the repository's message, verbatim");
  require_equal(failure.committed_revision(), int64_t{1},
                "the failure says which revision holds the Document");
  require(failure.operation_id().ends_with("/response"),
          "and names the operation that failed");
  require_equal(result.objects_size(), 0, "no blob is listed, because none is stored");
}

void verify_the_repositorys_refusals_arrive_typed() {
  parsev1::TargetResult scratch;
  const auto files = targets::build_bundle(sample_conversion(), &scratch);
  {
    // A credential the repository does not know.
    RepositoryFixture fixture;
    targets::RepositoryConfig config = fixture.config();
    config.api_token = "not-the-token";
    parsev1::TargetResult result;
    const grpc::Status status =
        targets::deliver_repository(config, sample_target(), files, &result);
    require(!status.ok(), "a refused credential is not a save");
    require_equal(static_cast<int>(result.repository_failure().reason()),
                  static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_NOT_AUTHORIZED),
                  "a refused credential is NOT_AUTHORIZED");
    require_equal(result.repository_failure().grpc_status_code(),
                  static_cast<int>(grpc::StatusCode::UNAUTHENTICATED), "the repository's code");
    require(status.error_message().find("not-the-token") == std::string::npos,
            "the credential is in no message");
    require_equal(fixture.repository.revisions(sample_address()).size(), size_t{0},
                  "nothing was written");
  }
  {
    // No credential at all.
    RepositoryFixture fixture;
    targets::RepositoryConfig config = fixture.config();
    config.api_token.clear();
    parsev1::TargetResult result;
    require(!targets::deliver_repository(config, sample_target(), files, &result).ok(),
            "a missing credential is not a save");
    require_equal(static_cast<int>(result.repository_failure().reason()),
                  static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_NOT_AUTHORIZED),
                  "a missing credential is NOT_AUTHORIZED");
  }
  {
    // A rejection with the repository's own reason.
    RepositoryFixture fixture;
    repov2::SaveRejection rejection;
    rejection.set_reason(repov2::REJECTION_REASON_OWNER_UNKNOWN);
    rejection.set_message("No writer grant exists for the owner");
    fixture.repository.refuse_upload(
        1, status_with(grpc::StatusCode::FAILED_PRECONDITION, rejection.message(), rejection));
    parsev1::TargetResult result;
    require(!targets::deliver_repository(fixture.config(), sample_target(), files, &result).ok(),
            "a rejected save is not a save");
    const auto& failure = result.repository_failure();
    require_equal(static_cast<int>(failure.reason()),
                  static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_REJECTED),
                  "a rejection is REJECTED");
    require_equal(failure.rejection_raw(), "REJECTION_REASON_OWNER_UNKNOWN",
                  "with the repository's own reason by name");
    require_equal(failure.message(), "No writer grant exists for the owner",
                  "and its message verbatim");
  }
  {
    // A repository that has no schema for the Document. The stand-in decides
    // this itself, from the shape's type: here it is asked to store another
    // parser's result of a type it does not know, carried from the revision.
    RepositoryFixture fixture;
    fixture.repository.seed(sample_address(), "source-file", "%PDF-1.7");
    repov1::ParserResult other;
    other.set_parser_name("other");
    other.mutable_document()->mutable_shape()->set_type_url(
        "type.googleapis.com/example.v1.Unregistered");
    fixture.repository.seed_parser_result(sample_address(), other);
    parsev1::RepositoryTarget target = sample_target();
    target.set_revision(1);
    parsev1::TargetResult result;
    require(!targets::deliver_repository(fixture.config(), target, files, &result).ok(),
            "a save the repository has no schema for is not a save");
    const auto& failure = result.repository_failure();
    require_equal(static_cast<int>(failure.reason()),
                  static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_REJECTED),
                  "a missing schema is REJECTED");
    require_equal(failure.rejection_raw(), "REJECTION_REASON_SCHEMA_MISSING",
                  "with the repository's own reason by name");
    require_equal(fixture.repository.revisions(sample_address()).size(), size_t{1},
                  "and nothing is stored as an untyped file instead");
  }
  {
    // An operation id already used for something else.
    RepositoryFixture fixture;
    parsev1::RepositoryTarget target = sample_target();
    target.set_operation_id("fixed-id");
    parsev1::TargetResult first;
    require(targets::deliver_repository(fixture.config(), target, files, &first).ok(),
            "the first save under the id commits");
    const auto other = targets::build_bundle(sample_conversion("other"), &scratch);
    parsev1::TargetResult result;
    require(!targets::deliver_repository(fixture.config(), target, other, &result).ok(),
            "the id cannot be reused for other content");
    require_equal(static_cast<int>(result.repository_failure().reason()),
                  static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_OPERATION_REUSED),
                  "a reused id is OPERATION_REUSED");
    require_equal(result.repository_failure().operation_id(), "fixed-id", "the id in question");
  }
  {
    // An expected revision that is not there.
    RepositoryFixture fixture;
    parsev1::RepositoryTarget target = sample_target();
    target.set_revision(7);
    parsev1::TargetResult result;
    require(!targets::deliver_repository(fixture.config(), target, files, &result).ok(),
            "a revision that does not exist is not saved onto");
    require_equal(static_cast<int>(result.repository_failure().reason()),
                  static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_NOT_FOUND),
                  "a missing revision is NOT_FOUND");
    require_equal(fixture.repository.uploads(), 0, "and nothing is uploaded");
  }
}

void verify_an_answer_that_names_another_operation_is_not_believed() {
  RepositoryFixture fixture;
  fixture.repository.answer_another_operation();
  parsev1::TargetResult scratch;
  const auto files = targets::build_bundle(sample_conversion(), &scratch);
  parsev1::TargetResult result;
  const grpc::Status status =
      targets::deliver_repository(fixture.config(), sample_target(), files, &result);
  require(!status.ok(), "a commit that names another operation is not reported as this save");
  require(!result.has_repository(), "no accession is passed on");
  require_equal(static_cast<int>(result.repository_failure().reason()),
                static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_PROTOCOL),
                "the failure is a protocol break");
  require_equal(result.repository_failure().grpc_status_code(), 0,
                "on a call that itself ended OK");
}

void verify_an_unreachable_repository_fails_the_delivery_loudly() {
  targets::RepositoryConfig config;
  // Nothing listens on the discard port of loopback.
  config.address = "127.0.0.1:9";
  config.api_token = kToken;
  config.deadline = std::chrono::seconds(5);
  parsev1::TargetResult scratch;
  const auto files = targets::build_bundle(sample_conversion(), &scratch);
  parsev1::TargetResult result;
  const grpc::Status status =
      targets::deliver_repository(config, sample_target(), files, &result);
  require_equal(static_cast<int>(status.error_code()),
                static_cast<int>(grpc::StatusCode::UNAVAILABLE),
                "an unreachable repository fails the delivery");
  require(!result.has_repository(), "and reports no accession");
  const int reason = static_cast<int>(result.repository_failure().reason());
  require(reason == static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_UNREACHABLE) ||
              reason == static_cast<int>(parsev1::REPOSITORY_FAILURE_REASON_DEADLINE_EXCEEDED),
          "as unreachable (or out of time), typed");
  require(!result.repository_failure().operation_id().empty(),
          "with the operation id an outcome lookup needs");
}

}  // namespace repository_target_test
