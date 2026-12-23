#pragma once

// What the repository target's cases share: a repository that keeps what it is
// sent, and the conversion saved to it.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "ai/protomolt/proto/repo/v1/document.pb.h"
#include "ai/protomolt/proto/repo/v2/document_service.grpc.pb.h"
#include "ai/protomolt/proto/repo/v2/errors.pb.h"
#include "google/rpc/status.pb.h"
#include "../../src/targets/repository_target.h"
#include "../../src/targets/sha256.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace repository_target_test {

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace repov1 = ai::protomolt::proto::repo::v1;
namespace repov2 = ai::protomolt::proto::repo::v2;
namespace targets = grparse::targets;

using grparse_test::add_paragraph;
using grparse_test::base_document;
using grparse_test::require;
using grparse_test::require_equal;

inline constexpr const char* kToken = "repository-test-token";

inline constexpr const char* kDocumentTypeUrl =
    "type.googleapis.com/ai.pipestream.document.v1.Document";

class ScopedEnv {
 public:
  ScopedEnv(const char* name, const char* value) : name_(name) {
    const char* before = std::getenv(name);
    if (before != nullptr) before_ = before;
    if (value == nullptr) {
      ::unsetenv(name);
    } else {
      ::setenv(name, value, 1);
    }
  }
  ~ScopedEnv() {
    if (before_.has_value()) {
      ::setenv(name_, before_->c_str(), 1);
    } else {
      ::unsetenv(name_);
    }
  }

 private:
  const char* name_;
  std::optional<std::string> before_;
};

template <typename Detail>
grpc::Status status_with(grpc::StatusCode code, const std::string& message,
                         const Detail& detail) {
  google::rpc::Status rich;
  rich.set_code(static_cast<int>(code));
  rich.set_message(message);
  if (!rich.add_details()->PackFrom(detail)) {
    throw std::runtime_error("the stand-in repository could not pack a status detail");
  }
  return grpc::Status(code, message, rich.SerializeAsString());
}

inline grpc::Status malformed(const std::string& message) {
  repov2::SaveRejection rejection;
  rejection.set_reason(repov2::REJECTION_REASON_MALFORMED_REQUEST);
  rejection.set_message(message);
  return status_with(grpc::StatusCode::INVALID_ARGUMENT, message, rejection);
}

inline std::string address_key(const repov1::NodeAddress& address) {
  return address.doc_id() + "|" + address.graph_address_id() + "|" + address.account_id() + "|" +
         address.graph_id();
}

inline bool blank(const std::string& text) {
  return text.find_first_not_of(" \t\r\n") == std::string::npos;
}

// The stand-in repository.
class FakeRepository final : public repov2::DocumentService::Service {
 public:
  struct StoredBlob {
    repov1::Blob blob;  // as sent, without bytes
    std::string bytes;
  };
  struct Revision {
    repov1::Document core;  // doc_id and ownership
    std::vector<StoredBlob> blobs;
    // The PARSED part as stored: one codec fragment, a Document holding the
    // parser results. Empty when the revision has none.
    std::string parsed;
    repov2::SaveOwner owner;
    std::string drive;
  };

  // What the next upload does instead of saving, once.
  void refuse_upload(int upload_number, grpc::Status status) {
    std::lock_guard lock(mutex_);
    refusals_[upload_number] = std::move(status);
  }
  void answer_another_operation() {
    std::lock_guard lock(mutex_);
    answer_another_operation_ = true;
  }

  void end_the_next_read_early() {
    std::lock_guard lock(mutex_);
    end_the_next_read_early_ = true;
  }

  // A document some other writer saved: one revision holding `blob_id`, or
  // one more blob on the revision already seeded.
  void seed(const repov1::NodeAddress& address, const std::string& blob_id,
            const std::string& bytes) {
    std::lock_guard lock(mutex_);
    std::vector<Revision>& history = documents_[address_key(address)];
    if (history.empty()) history.emplace_back();
    Revision& revision = history.back();
    revision.core.set_doc_id(address.doc_id());
    revision.core.mutable_ownership()->set_account_id(address.account_id());
    revision.core.mutable_ownership()->set_datasource_id(address.graph_address_id());
    StoredBlob stored;
    stored.blob.set_blob_id(blob_id);
    stored.blob.set_filename("source.pdf");
    stored.blob.set_mime_type("application/pdf");
    stored.blob.set_size_bytes(static_cast<int64_t>(bytes.size()));
    stored.blob.set_checksum(targets::sha256_hex(bytes));
    stored.blob.set_checksum_type(repov1::CHECKSUM_TYPE_SHA256);
    stored.bytes = bytes;
    revision.blobs.push_back(std::move(stored));
  }

  // Another parser's result on the seeded revision.
  void seed_parser_result(const repov1::NodeAddress& address, const repov1::ParserResult& result) {
    std::lock_guard lock(mutex_);
    Revision& revision = documents_.at(address_key(address)).back();
    repov1::Document fragment;
    if (!revision.parsed.empty() && !fragment.ParseFromString(revision.parsed)) {
      throw std::runtime_error("the seeded PARSED part does not parse");
    }
    fragment.set_doc_id(address.doc_id());
    (*fragment.mutable_parser_results())[result.parser_name()] = result;
    revision.parsed = fragment.SerializeAsString();
  }

  std::vector<Revision> revisions(const repov1::NodeAddress& address) const {
    std::lock_guard lock(mutex_);
    const auto found = documents_.find(address_key(address));
    return found == documents_.end() ? std::vector<Revision>() : found->second;
  }
  int uploads() const {
    std::lock_guard lock(mutex_);
    return uploads_;
  }
  int reads() const {
    std::lock_guard lock(mutex_);
    return reads_;
  }
  int part_reads() const {
    std::lock_guard lock(mutex_);
    return part_reads_;
  }
  int data_frames() const {
    std::lock_guard lock(mutex_);
    return data_frames_;
  }
  std::vector<repov2::UploadHeader> headers() const {
    std::lock_guard lock(mutex_);
    return headers_;
  }

  grpc::Status GetDocument(grpc::ServerContext* context, const repov2::GetDocumentRequest* request,
                           repov2::GetDocumentResponse* response) override {
    if (grpc::Status credential = check_credential(*context); !credential.ok()) return credential;
    std::lock_guard lock(mutex_);
    ++reads_;
    const auto found = documents_.find(address_key(request->address()));
    const int64_t wanted = request->revision().has_revision()
                               ? request->revision().revision()
                               : (found == documents_.end()
                                      ? 0
                                      : static_cast<int64_t>(found->second.size()));
    if (found == documents_.end() || wanted <= 0 ||
        wanted > static_cast<int64_t>(found->second.size())) {
      return grpc::Status(grpc::StatusCode::NOT_FOUND, "Document revision not found");
    }
    const Revision& revision = found->second[static_cast<size_t>(wanted - 1)];
    // A typed read: the claim check filled, the bytes elided, and the
    // repository's own write stamp on every blob.
    auto* bag = response->mutable_document()->mutable_blob_bag()->mutable_blobs();
    for (const StoredBlob& stored : revision.blobs) {
      repov1::Blob* blob = bag->add_blob();
      *blob = stored.blob;
      blob->mutable_storage_ref()->set_drive_name("intake");
      blob->mutable_storage_ref()->set_object_key("objects/" + stored.blob.checksum());
      blob->mutable_written()->set_revision(wanted);
    }
    *response->mutable_manifest()->mutable_address() = request->address();
    response->mutable_manifest()->set_revision(wanted);
    // Every part the revision has, selected or not.
    if (!revision.blobs.empty()) {
      auto* part = response->mutable_manifest()->add_parts();
      part->mutable_selector()->set_part(repov2::DOCUMENT_PART_BLOBS);
      part->set_state(repov2::PART_STATE_PRESENT);
      part->set_content_included(true);
    }
    if (!revision.parsed.empty()) {
      auto* part = response->mutable_manifest()->add_parts();
      part->mutable_selector()->set_part(repov2::DOCUMENT_PART_PARSED);
      part->set_state(repov2::PART_STATE_PRESENT);
      part->set_size_bytes(static_cast<int64_t>(revision.parsed.size()));
    }
    return grpc::Status::OK;
  }

  // The streamed read of the PARSED part: the manifest, the stored fragment
  // in frames, the completion.
  grpc::Status ReadDocument(grpc::ServerContext* context,
                            const repov2::ReadDocumentRequest* request,
                            grpc::ServerWriter<repov2::ReadDocumentResponse>* writer) override {
    if (grpc::Status credential = check_credential(*context); !credential.ok()) return credential;
    std::string parsed;
    bool end_early = false;
    {
      std::lock_guard lock(mutex_);
      ++part_reads_;
      if (request->selection().selectors_size() != 1 ||
          request->selection().selectors(0).part() != repov2::DOCUMENT_PART_PARSED) {
        return grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "only a read of PARSED here");
      }
      const auto found = documents_.find(address_key(request->address()));
      const int64_t wanted = request->revision().revision();
      if (found == documents_.end() || wanted <= 0 ||
          wanted > static_cast<int64_t>(found->second.size())) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, "Document revision not found");
      }
      parsed = found->second[static_cast<size_t>(wanted - 1)].parsed;
      end_early = end_the_next_read_early_;
      end_the_next_read_early_ = false;
    }
    repov2::ReadDocumentResponse frame;
    *frame.mutable_manifest()->mutable_address() = request->address();
    frame.mutable_manifest()->set_revision(request->revision().revision());
    writer->Write(frame);
    // Small frames, so even a short part crosses several, but never more
    // than kMaxFrames of them: a stored part that holds a whole Document
    // (the sample's runs to 700 KiB) in 7-byte frames is some 100,000
    // writes, which under the sanitizers outran the fixture's deadline.
    constexpr size_t kMinFrame = 7;
    constexpr size_t kMaxFrames = 64;
    const size_t frame_bytes = std::max(kMinFrame, (parsed.size() + kMaxFrames - 1) / kMaxFrames);
    for (size_t offset = 0; offset < parsed.size(); offset += frame_bytes) {
      repov2::ReadDocumentResponse data;
      auto* part = data.mutable_part_data();
      part->mutable_selector()->set_part(repov2::DOCUMENT_PART_PARSED);
      part->set_offset(static_cast<int64_t>(offset));
      part->set_data(parsed.substr(offset, frame_bytes));
      part->set_last(offset + frame_bytes >= parsed.size());
      writer->Write(data);
    }
    if (end_early) return grpc::Status::OK;
    repov2::ReadDocumentResponse complete;
    complete.mutable_complete();
    writer->Write(complete);
    return grpc::Status::OK;
  }

  grpc::Status UploadDocument(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<repov2::UploadDocumentResponse, repov2::UploadDocumentRequest>*
          stream) override {
    if (grpc::Status credential = check_credential(*context); !credential.ok()) return credential;
    repov2::UploadDocumentRequest frame;
    if (!stream->Read(&frame) || !frame.has_header()) {
      return malformed("The first upload frame must be a header");
    }
    const repov2::UploadHeader header = frame.header();
    const repov2::SaveDocumentRequest& save = header.save();

    std::unique_lock lock(mutex_);
    const int upload_number = ++uploads_;
    headers_.push_back(header);
    if (const auto refusal = refusals_.find(upload_number); refusal != refusals_.end()) {
      return refusal->second;
    }

    // --- the save's shape -------------------------------------------------
    if (blank(save.operation_id())) return malformed("operation_id is required");
    if (!save.owner().has_intake() || blank(save.owner().intake().datasource_id())) {
      return malformed("an owner names an intake origin or a step");
    }
    std::set<repov2::DocumentPart> puts;
    std::set<repov2::DocumentPart> written;
    bool empties_blobs = false;
    for (const auto& write : save.writes()) {
      if (!write.selector().has_part() || !written.insert(write.selector().part()).second) {
        return malformed("Unsupported or duplicate write");
      }
      if (write.action() == repov2::WRITE_ACTION_PUT) {
        puts.insert(write.selector().part());
      } else if (write.action() == repov2::WRITE_ACTION_EMPTY &&
                 write.selector().part() == repov2::DOCUMENT_PART_BLOBS) {
        empties_blobs = true;
      } else {
        return malformed("Unsupported write");
      }
    }
    const bool writes_core = puts.contains(repov2::DOCUMENT_PART_CORE);
    const bool writes_blobs = puts.contains(repov2::DOCUMENT_PART_BLOBS);
    const bool core_content = !save.document().doc_id().empty() || save.document().has_ownership();
    if (core_content && !writes_core) {
      return malformed("Content for CORE is present but the part is not written");
    }
    const bool streams_parsed =
        header.has_encoded_part() &&
        header.encoded_part().selector().part() == repov2::DOCUMENT_PART_PARSED;
    if (header.has_encoded_part() && !streams_parsed) {
      return grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "only PARSED is streamed encoded here");
    }
    if (streams_parsed && !puts.contains(repov2::DOCUMENT_PART_PARSED)) {
      return malformed("Streamed part PARSED must be listed as a PUT write");
    }
    if (!streams_parsed && puts.contains(repov2::DOCUMENT_PART_PARSED)) {
      return grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "PARSED is written streamed here");
    }
    if (save.document().parser_results_size() > 0) {
      return malformed(streams_parsed
                           ? "Streamed part PARSED must not also carry inline content in document"
                           : "Content for PARSED is present but the part is not written");
    }
    if (header.has_blob_id() && !writes_blobs) {
      return malformed("Uploading a raw blob requires a BLOBS PUT write");
    }
    repov1::NodeAddress address;
    if (save.target().has_use_datasource_id()) {
      if (!writes_core || blank(save.document().doc_id())) {
        return malformed(
            "an intake datasource target needs a CORE PUT with a non-blank document doc_id");
      }
      if (blank(save.document().ownership().account_id())) {
        return malformed("An intake datasource target needs document ownership with an account");
      }
      if (save.document().ownership().datasource_id() != save.target().use_datasource_id()) {
        return malformed("The target datasource differs from the document's ownership");
      }
      address.set_doc_id(save.document().doc_id());
      address.set_graph_address_id(save.target().use_datasource_id());
      address.set_account_id(save.document().ownership().account_id());
      address.set_graph_id("intake:" + address.account_id());
    } else if (save.target().has_address()) {
      address = save.target().address();
      if (blank(address.doc_id()) || blank(address.graph_address_id()) ||
          blank(address.account_id()) || blank(address.graph_id())) {
        return malformed("a target address needs a non-blank doc_id, graph_address_id, "
                         "account_id and graph_id");
      }
    } else {
      return malformed("a target names an address or an intake datasource");
    }
    if (save.owner().intake().datasource_id() != address.graph_address_id()) {
      repov2::SaveRejection denied;
      denied.set_reason(repov2::REJECTION_REASON_WRITE_DENIED);
      denied.set_message("The intake owner differs from the document's datasource");
      return status_with(grpc::StatusCode::PERMISSION_DENIED, denied.message(), denied);
    }
    if (!header.has_blob_id() && !header.has_encoded_part()) {
      return malformed("An upload carries a raw blob or an encoded part");
    }
    if (header.has_blob_id() && blank(header.blob_id())) {
      return malformed("Uploaded blob_id must not be blank");
    }
    if (!header.has_streamed()) {
      return grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "only streamed bodies here");
    }

    // --- the blob bag -----------------------------------------------------
    std::vector<repov1::Blob> bag;
    if (save.document().blob_bag().has_blob()) bag.push_back(save.document().blob_bag().blob());
    for (const auto& blob : save.document().blob_bag().blobs().blob()) bag.push_back(blob);
    if (!bag.empty() && !writes_blobs) {
      return malformed("Content for BLOBS is present but the part is not written");
    }
    if (bag.empty() && writes_blobs) {
      return malformed("PUT BLOBS has no content; write EMPTY instead");
    }
    std::set<std::string> ids;
    bool streamed_listed = false;
    for (const auto& blob : bag) {
      if (blob.has_storage_ref()) {
        return malformed("Blob " + blob.blob_id() +
                         " names a storage_ref; clients cannot supply storage references");
      }
      if (blob.has_written()) {
        return malformed("Blob " + blob.blob_id() +
                         " names written; the repository records the write that binds a blob");
      }
      if (blank(blob.blob_id()) || !ids.insert(blob.blob_id()).second) {
        return malformed("Every blob needs a unique, non-blank blob_id");
      }
      if (blob.checksum_type() != repov1::CHECKSUM_TYPE_UNSPECIFIED &&
          blob.checksum_type() != repov1::CHECKSUM_TYPE_SHA256) {
        return malformed("the repository verifies and records SHA-256 only");
      }
      if (header.has_blob_id() && blob.blob_id() == header.blob_id()) {
        if (blob.has_data()) return malformed("The streamed blob must not carry inline data");
        streamed_listed = true;
      }
    }
    if (header.has_blob_id() && !streamed_listed) {
      return malformed("The uploaded blob is not in the blob bag");
    }

    // --- replay, reuse, expected revision ---------------------------------
    const std::string outcome_key = address.account_id() + "|" + save.operation_id();
    const std::string intent = targets::sha256_hex(header.SerializeAsString());
    if (const auto recorded = outcomes_.find(outcome_key); recorded != outcomes_.end()) {
      if (recorded->second.first != intent) {
        repov2::OperationReuse reuse;
        reuse.set_operation_id(save.operation_id());
        reuse.set_recorded_intent_sha256(recorded->second.first);
        reuse.set_request_intent_sha256(intent);
        return status_with(grpc::StatusCode::ALREADY_EXISTS,
                           "Operation ID was used with a different intent", reuse);
      }
      repov2::UploadDocumentResponse replayed;
      *replayed.mutable_replayed() = recorded->second.second;
      replayed.mutable_replayed()->set_replayed(true);
      lock.unlock();
      stream->Write(replayed);
      return grpc::Status::OK;
    }
    std::vector<Revision>& history = documents_[address_key(address)];
    const int64_t current = static_cast<int64_t>(history.size());
    const bool expectation_holds = save.expected().has_none()
                                       ? current == 0
                                       : (save.expected().has_revision() &&
                                          save.expected().revision() == current);
    if (!expectation_holds) {
      repov2::RevisionConflict conflict;
      *conflict.mutable_address() = address;
      *conflict.mutable_expected() = save.expected();
      conflict.set_current_revision(current);
      return status_with(grpc::StatusCode::ABORTED, "Expected revision is stale", conflict);
    }
    if (current == 0 && (!writes_core || !save.document().has_ownership())) {
      return malformed("Creating a document needs a CORE PUT with ownership");
    }
    const Revision* base = current == 0 ? nullptr : &history.back();
    for (const auto& blob : bag) {
      if (blob.has_data() || (header.has_blob_id() && blob.blob_id() == header.blob_id())) {
        continue;
      }
      const bool held = base != nullptr &&
                        std::ranges::any_of(base->blobs, [&blob](const StoredBlob& stored) {
                          return stored.blob.blob_id() == blob.blob_id();
                        });
      if (!held) {
        return malformed("Blob " + blob.blob_id() +
                         " has no inline data and names no raw blob of the expected revision");
      }
    }
    lock.unlock();

    // --- the bytes --------------------------------------------------------
    repov2::UploadDocumentResponse accepted;
    accepted.mutable_accepted();
    if (!stream->Write(accepted)) return grpc::Status(grpc::StatusCode::CANCELLED, "gone");
    std::string body;
    int frames = 0;
    while (stream->Read(&frame)) {
      if (!frame.has_data()) return malformed("Only data frames follow an accepted header");
      body += frame.data();
      ++frames;
    }
    const auto mismatch = [](const std::string& message) {
      repov2::SaveRejection rejection;
      rejection.set_reason(repov2::REJECTION_REASON_UPLOAD_MISMATCH);
      rejection.set_message(message);
      return status_with(grpc::StatusCode::INVALID_ARGUMENT, message, rejection);
    };
    if (header.has_declared_length() &&
        header.declared_length() != static_cast<int64_t>(body.size())) {
      return mismatch("Uploaded stream length differs from declared length");
    }
    if (!header.expected_sha256().empty() &&
        header.expected_sha256() != targets::sha256_hex(body)) {
      return mismatch("Uploaded stream SHA-256 differs from the expected one");
    }

    // --- admission of the streamed PARSED part ----------------------------
    if (streams_parsed) {
      const auto refused = [](repov2::RejectionReason reason, const std::string& message) {
        repov2::SaveRejection rejection;
        rejection.set_reason(reason);
        rejection.set_message(message);
        return status_with(grpc::StatusCode::FAILED_PRECONDITION, message, rejection);
      };
      if (body.empty()) return malformed("PUT PARSED has no content; write EMPTY instead");
      repov1::Document fragment;
      if (!fragment.ParseFromString(body)) {
        return refused(repov2::REJECTION_REASON_VALIDATION_FAILED,
                       "The composed document cannot be admitted: PARSED fragment does not parse");
      }
      if (fragment.has_ownership() || fragment.has_blob_bag() || fragment.has_search_metadata()) {
        return malformed("The PARSED fragment carries another part's content");
      }
      for (const auto& [parser, result] : fragment.parser_results()) {
        if (!result.document().has_shape()) continue;
        // The one payload type this repository has a schema for.
        docv1::Document shape;
        if (result.document().shape().type_url() != kDocumentTypeUrl) {
          return refused(repov2::REJECTION_REASON_SCHEMA_MISSING,
                         "No schema is registered for " + result.document().shape().type_url());
        }
        if (!shape.ParseFromString(result.document().shape().value())) {
          return refused(repov2::REJECTION_REASON_INVALID_BYTES,
                         "The shape of parser " + parser + " does not decode");
        }
      }
    }

    // --- the commit -------------------------------------------------------
    lock.lock();
    data_frames_ += frames;
    std::vector<Revision>& committed_history = documents_[address_key(address)];
    if (static_cast<int64_t>(committed_history.size()) != current) {
      return grpc::Status(grpc::StatusCode::ABORTED, "Expected revision is stale");
    }
    Revision next;
    if (writes_core) {
      next.core.set_doc_id(save.document().doc_id());
      *next.core.mutable_ownership() = save.document().ownership();
    } else {
      next.core = committed_history.back().core;
    }
    next.owner = save.owner();
    next.drive = save.drive();
    // A part the save does not write is carried from the revision before.
    if (streams_parsed) {
      next.parsed = body;
    } else if (current > 0) {
      next.parsed = committed_history.back().parsed;
    }
    if (!writes_blobs && !empties_blobs && current > 0) {
      next.blobs = committed_history.back().blobs;
    }
    for (const auto& blob : bag) {
      StoredBlob stored;
      stored.blob = blob;
      stored.blob.clear_content();
      if (blob.has_data()) {
        stored.bytes = blob.data();
      } else if (header.has_blob_id() && blob.blob_id() == header.blob_id()) {
        stored.bytes = body;
      } else {
        for (const StoredBlob& held : committed_history.back().blobs) {
          if (held.blob.blob_id() == blob.blob_id()) stored.bytes = held.bytes;
        }
      }
      if (blob.size_bytes() != 0 && blob.size_bytes() != static_cast<int64_t>(stored.bytes.size())) {
        return malformed("Blob " + blob.blob_id() + " size_bytes disagrees with its bytes");
      }
      if (blob.has_checksum() && blob.checksum() != targets::sha256_hex(stored.bytes)) {
        return malformed("Blob " + blob.blob_id() + " checksum disagrees with its bytes");
      }
      next.blobs.push_back(std::move(stored));
    }
    committed_history.push_back(std::move(next));

    repov2::SaveDocumentResponse saved;
    saved.set_operation_id(answer_another_operation_ ? "someone-elses-operation"
                                                     : save.operation_id());
    answer_another_operation_ = false;
    auto* accession = saved.mutable_accession();
    *accession->mutable_address() = address;
    accession->set_revision(current + 1);
    accession->set_previous_revision(current);
    accession->mutable_committed_at()->set_seconds(1'800'000'000 + current);
    outcomes_[outcome_key] = {intent, saved};
    lock.unlock();
    repov2::UploadDocumentResponse answer;
    *answer.mutable_saved() = saved;
    stream->Write(answer);
    return grpc::Status::OK;
  }

 private:
  static grpc::Status check_credential(const grpc::ServerContext& context) {
    const auto& metadata = context.client_metadata();
    const auto found = metadata.find("api_token");
    if (found == metadata.end() ||
        std::string(found->second.data(), found->second.size()) != kToken) {
      return grpc::Status(grpc::StatusCode::UNAUTHENTICATED, "Missing API token 'api_token'");
    }
    return grpc::Status::OK;
  }

  mutable std::mutex mutex_;
  std::map<std::string, std::vector<Revision>> documents_;
  std::map<std::string, std::pair<std::string, repov2::SaveDocumentResponse>> outcomes_;
  std::map<int, grpc::Status> refusals_;
  std::vector<repov2::UploadHeader> headers_;
  bool answer_another_operation_ = false;
  bool end_the_next_read_early_ = false;
  int uploads_ = 0;
  int reads_ = 0;
  int part_reads_ = 0;
  int data_frames_ = 0;
};

class RepositoryFixture {
 public:
  RepositoryFixture() {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(&repository);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) {
      throw std::runtime_error("the stand-in repository failed to start");
    }
  }
  ~RepositoryFixture() { server_->Shutdown(); }

  std::string address() const { return "127.0.0.1:" + std::to_string(port_); }
  targets::RepositoryConfig config() const {
    targets::RepositoryConfig config;
    config.address = address();
    config.api_token = kToken;
    config.deadline = std::chrono::seconds(20);
    return config;
  }

  FakeRepository repository;

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

// A document large enough that its bytes cross several data frames.
inline docv1::Document sample_document(const std::string& text) {
  docv1::Document document = base_document("sample.pdf");
  document.set_schema_name("pipestream_document_v1");
  add_paragraph(&document, "#/body", text);
  add_paragraph(&document, "#/body", std::string(700 * 1024, 'x'));
  return document;
}

inline parsev1::ConvertDocumentResponse sample_conversion(const std::string& text = "one paragraph") {
  parsev1::ConvertDocumentResponse converted;
  converted.set_status(parsev1::CONVERSION_STATUS_PARTIAL_SUCCESS);
  *converted.mutable_document()->mutable_doc() = sample_document(text);
  converted.mutable_document()->set_filename("sample.pdf");
  converted.mutable_document()->mutable_exports()->set_md(text);
  auto* error = converted.add_errors();
  error->set_module_name("ocr");
  error->set_error_message("page 3 was unreadable");
  return converted;
}

inline parsev1::RepositoryTarget sample_target() {
  parsev1::RepositoryTarget target;
  target.set_account_id("acme");
  target.set_datasource_id("contracts");
  target.set_doc_id("doc-1");
  target.set_create(true);
  return target;
}

inline const FakeRepository::StoredBlob& blob(const FakeRepository::Revision& revision,
                                       std::string_view blob_id) {
  for (const auto& stored : revision.blobs) {
    if (stored.blob.blob_id() == blob_id) return stored;
  }
  throw std::runtime_error("the revision holds no blob " + std::string(blob_id));
}

// The parser results a revision stores, decoded.
inline repov1::Document parsed(const FakeRepository::Revision& revision) {
  require(!revision.parsed.empty(), "the revision holds a PARSED part");
  repov1::Document fragment;
  require(fragment.ParseFromString(revision.parsed), "the stored PARSED part parses");
  return fragment;
}

}  // namespace repository_target_test

