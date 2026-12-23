// The upload: identity, options and payload, resolved chunk by chunk.

#include "document_stream_reactor.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>

#include "grparse/prometheus_metrics.h"

namespace fs = std::filesystem;

namespace grparse::streaming {

namespace pipestream = ai::pipestream;

namespace {

// The largest document the streaming surface accepts, summed over the
// chunks of one stream.
constexpr size_t kMaximumDocumentBytes = 500U * 1024U * 1024U;

// Whether an upload whose first data is `prefix` may turn out to be a PDF,
// judged the cheap way: the declared type, the name, or the header readers
// accept anywhere in the first kilobyte. Only such an upload is worth the
// SHA-256 its PDF source would otherwise compute; a wrong guess either way
// costs time, never correctness (an unhashed PDF's source hashes itself).
bool upload_may_be_pdf(std::string_view prefix, const fs::path& filename,
                       const std::string& content_type) {
  if (content_type == "application/pdf") return true;
  if (prefix.substr(0, 1024 + 4).find("%PDF-") != std::string_view::npos) return true;
  std::string extension = filename.extension().string();
  std::ranges::transform(extension, extension.begin(),
                         [](unsigned char c) { return std::tolower(c); });
  return extension == ".pdf";
}

}  // namespace

// The client half-closed. True when the stream ended with a document to
// parse; a cancelled or truncated stream finishes the call instead.
bool DocumentStreamReactor::ready_to_parse() {
  std::lock_guard<ReactorMutex> lock(mutex_);
  if (client_cancelled_) {
    request_finish_locked(grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled"));
    return false;
  }
  if (!complete_seen_ || bytes_.empty()) {
    request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                       "stream must end with a non-empty complete chunk"));
    return false;
  }
  return true;
}

// One chunk of the upload: identity and options resolve from the first
// chunk that carries them, the payload accumulates behind the size limit
// (or inside the declared total_bytes, which was charged up front), both
// digests take the chunk as it lands, and the next read starts. Anything
// a chunk contradicts finishes the call.
void DocumentStreamReactor::accept_chunk_locked() {
  if (finish_requested_) return;
  if (complete_seen_) {
    request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                       "received data after complete chunk"));
    return;
  }
  if (!resolve_identity_locked()) return;
  resolve_options_locked();
  if (!resolve_total_bytes_locked()) return;
  const std::string& data = incoming_.data();
  if (total_bytes_.has_value()) {
    if (data.size() > *total_bytes_ - bytes_.size()) {
      request_finish_locked(grpc::Status(
          grpc::StatusCode::INVALID_ARGUMENT,
          "document exceeds its declared total_bytes of " + std::to_string(*total_bytes_)));
      return;
    }
  } else {
    if (data.size() > kMaximumDocumentBytes - bytes_.size()) {
      request_finish_locked(grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                                         "document exceeds 500 MiB streaming limit"));
      return;
    }
    if (inflight_ != nullptr) {
      if (!inflight_->try_acquire(data.size())) {
        request_finish_locked(grpc::Status(
            grpc::StatusCode::RESOURCE_EXHAUSTED,
            "in-flight document bytes would exceed GRPARSE_MAX_INFLIGHT_BYTES"));
        return;
      }
      charged_bytes_ += data.size();
    }
  }
  if (bytes_.empty() && !data.empty() && upload_may_be_pdf(data, filename_, content_type_)) {
    upload_sha256_.emplace();
  }
  upload_hash_.update(data);
  if (upload_sha256_.has_value()) upload_sha256_->update(data);
  bytes_.append(data);
  complete_seen_ = incoming_.complete();
  if (complete_seen_ && total_bytes_.has_value() && bytes_.size() != *total_bytes_) {
    request_finish_locked(grpc::Status(
        grpc::StatusCode::INVALID_ARGUMENT,
        "stream completed after " + std::to_string(bytes_.size()) + " of the " +
            std::to_string(*total_bytes_) + " bytes its total_bytes declared"));
    return;
  }
  incoming_.Clear();
  StartRead(&incoming_);
}

// The upload's declared size: taken from the first chunk that sets it,
// which must come before any data, and repeated unchanged if at all. It
// is checked against the size limit and the in-flight budget before a
// byte is accepted, charged once, and reserved once, so the buffer never
// regrows. False when the call was finished over it.
bool DocumentStreamReactor::resolve_total_bytes_locked() {
  if (!incoming_.has_total_bytes()) return true;
  const uint64_t declared = incoming_.total_bytes();
  if (total_bytes_.has_value()) {
    if (declared == *total_bytes_) return true;
    request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                       "total_bytes changed between chunks"));
    return false;
  }
  if (!bytes_.empty()) {
    request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                       "total_bytes must arrive before the first data"));
    return false;
  }
  if (declared == 0) {
    request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                       "total_bytes must be positive when set"));
    return false;
  }
  if (declared > kMaximumDocumentBytes) {
    request_finish_locked(grpc::Status(
        grpc::StatusCode::RESOURCE_EXHAUSTED,
        "document exceeds 500 MiB streaming limit (total_bytes " + std::to_string(declared) +
            ")"));
    return false;
  }
  if (inflight_ != nullptr) {
    if (!inflight_->try_acquire(declared)) {
      request_finish_locked(grpc::Status(
          grpc::StatusCode::RESOURCE_EXHAUSTED,
          "in-flight document bytes would exceed GRPARSE_MAX_INFLIGHT_BYTES (total_bytes " +
              std::to_string(declared) + ")"));
      return false;
    }
    charged_bytes_ += declared;
  }
  bytes_.reserve(static_cast<size_t>(declared));
  total_bytes_ = declared;
  return true;
}

// The document's identity: the first chunk names it and every later chunk
// must agree. False when the call was finished over a disagreement.
bool DocumentStreamReactor::resolve_identity_locked() {
  if (document_id_.empty()) {
    document_id_ = incoming_.document_id();
    filename_ = fs::path(incoming_.filename()).filename();
    content_type_ = incoming_.content_type();
    doctype_ = classify_doctype(pipestream::parse::v1::INPUT_FORMAT_UNSPECIFIED,
                                filename_.string(), content_type_);
    if (document_id_.empty() || filename_.empty()) {
      request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                         "first chunk requires document_id and filename"));
      return false;
    }
    return true;
  }
  if ((!incoming_.document_id().empty() && incoming_.document_id() != document_id_) ||
      (!incoming_.filename().empty() &&
       fs::path(incoming_.filename()).filename() != filename_)) {
    request_finish_locked(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                       "all chunks must describe the same document"));
    return false;
  }
  return true;
}

// The collector selection resolves like the identity fields: the first
// chunk whose list is non-empty wins. Recognition tuning resolves under
// the same doctrine: the first chunk that sets a field wins. Validation
// waits for the complete stream so a contradiction split across chunks is
// still caught.
void DocumentStreamReactor::resolve_options_locked() {
  if (requested_collectors_.empty() && !incoming_.collectors().empty()) {
    for (const int value : incoming_.collectors()) {
      requested_collectors_.push_back(static_cast<pipestream::parse::v1::Collector>(value));
    }
  }
  if (!unlimited_ocr_ && incoming_.has_unlimited_ocr_options()) {
    unlimited_ocr_ = incoming_.unlimited_ocr_options();
  }
  if (!do_ocr_.has_value() && incoming_.has_do_ocr()) do_ocr_ = incoming_.do_ocr();
  if (!force_ocr_.has_value() && incoming_.has_force_ocr()) {
    force_ocr_ = incoming_.force_ocr();
  }
  if (!render_scale_.has_value() && incoming_.has_render_scale()) {
    render_scale_ = incoming_.render_scale();
  }
  if (!structure_validation_.has_value() && incoming_.has_structure_validation()) {
    structure_validation_ = incoming_.structure_validation();
  }
  if (structure_.rules.empty() && !incoming_.structure_validation_rules().empty()) {
    structure_.rules = incoming_.structure_validation_rules();
  }
  if (!structure_.repairs.has_value() && incoming_.has_structure_repairs()) {
    structure_.repairs = incoming_.structure_repairs();
  }
  if (!structure_.cell_limits.has_value() && incoming_.has_structure_table_cell_limits()) {
    structure_.cell_limits = incoming_.structure_table_cell_limits();
  }
  if (!slim_collector_documents_.has_value() && incoming_.has_slim_collector_documents()) {
    slim_collector_documents_ = incoming_.slim_collector_documents();
  }
  if (!repair_delta_.has_value() && incoming_.has_repair_delta()) {
    repair_delta_ = incoming_.repair_delta();
  }
  if (!convert_options_.has_value() && incoming_.has_options()) {
    convert_options_ = incoming_.options();
  }
}

// Setting a mirrored option both as a DocumentChunk scalar and inside
// options, on any chunk, is INVALID_ARGUMENT naming both fields.
grpc::Status DocumentStreamReactor::scalar_options_conflict_locked() const {
  if (!convert_options_.has_value()) return grpc::Status::OK;
  const auto& options = *convert_options_;
  const auto conflict = [](const char* scalar, const char* nested) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        std::string("option '") + nested + "' is set both as DocumentChunk." +
                            scalar + " and as options." + nested);
  };
  if (!requested_collectors_.empty() && options.collectors_size() > 0) {
    return conflict("collectors", "collectors");
  }
  if (do_ocr_.has_value() && options.has_do_ocr()) return conflict("do_ocr", "do_ocr");
  if (force_ocr_.has_value() && options.has_force_ocr()) {
    return conflict("force_ocr", "force_ocr");
  }
  if (render_scale_.has_value() && options.has_render_scale()) {
    return conflict("render_scale", "render_scale");
  }
  if (structure_validation_.has_value() && options.has_structure_validation()) {
    return conflict("structure_validation", "structure_validation");
  }
  if (!structure_.rules.empty() && options.structure_validation_rules_size() > 0) {
    return conflict("structure_validation_rules", "structure_validation_rules");
  }
  if (structure_.repairs.has_value() && options.has_structure_repairs()) {
    return conflict("structure_repairs", "structure_repairs");
  }
  if (structure_.cell_limits.has_value() && options.has_structure_table_cell_limits()) {
    return conflict("structure_table_cell_limits", "structure_table_cell_limits");
  }
  if (unlimited_ocr_.has_value() && options.has_unlimited_ocr_options()) {
    return conflict("unlimited_ocr_options", "unlimited_ocr_options");
  }
  return grpc::Status::OK;
}

// ConvertDocumentOptions built from the stream's resolved options and
// any mirrored scalars options left unset, so one mapper sees both.
pipestream::parse::v1::ConvertDocumentOptions
DocumentStreamReactor::effective_options_locked() const {
  pipestream::parse::v1::ConvertDocumentOptions effective =
      convert_options_.value_or(pipestream::parse::v1::ConvertDocumentOptions{});
  if (!effective.has_do_ocr() && do_ocr_.has_value()) effective.set_do_ocr(*do_ocr_);
  if (!effective.has_force_ocr() && force_ocr_.has_value()) {
    effective.set_force_ocr(*force_ocr_);
  }
  if (!effective.has_render_scale() && render_scale_.has_value()) {
    effective.set_render_scale(*render_scale_);
  }
  if (effective.collectors().empty()) {
    for (const auto id : requested_collectors_) effective.add_collectors(id);
  }
  if (!effective.has_structure_validation() && structure_validation_.has_value()) {
    effective.set_structure_validation(*structure_validation_);
  }
  if (effective.structure_validation_rules().empty()) {
    effective.mutable_structure_validation_rules()->CopyFrom(structure_.rules);
  }
  if (!effective.has_structure_repairs() && structure_.repairs.has_value()) {
    *effective.mutable_structure_repairs() = *structure_.repairs;
  }
  if (!effective.has_structure_table_cell_limits() && structure_.cell_limits.has_value()) {
    *effective.mutable_structure_table_cell_limits() = *structure_.cell_limits;
  }
  if (!effective.has_unlimited_ocr_options() && unlimited_ocr_.has_value()) {
    *effective.mutable_unlimited_ocr_options() = *unlimited_ocr_;
  }
  return effective;
}

}  // namespace grparse::streaming
