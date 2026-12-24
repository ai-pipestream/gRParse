#include "grparse/office_collector.h"

#include <chrono>
#include <string>
#include <utility>

#include "ai/pipestream/office/v1/office_service.grpc.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"
#include "collectors/collector_support.h"
#include "grparse/content_sniff.h"
#include "grparse/docling_map.h"
#include "grparse/document_assembly.h"

namespace officev1 = ai::pipestream::office::v1;

namespace grparse {
namespace {

// The document's pages were not all searched for figures, so it is not
// answered at all: a document short of its pictures would pass for whole.
CollectorOutcome unfinished(grpc::StatusCode code, const std::string& why) {
  CollectorOutcome outcome;
  outcome.error = "libreoffice collector: " + why;
  outcome.code = code;
  return outcome;
}

}  // namespace

// The office worker has its own per-document timeout well inside the shared
// kDeadline ceiling; the upload, the status mapping and the deadline are the
// same ones every collector client uses (collectors/collector_support.h).
CollectorOutcome collect_office_document(
    const std::shared_ptr<grpc::Channel>& channel, const std::string& document_id,
    const std::string& filename, const std::string& content_type,
    const std::string& bytes, const OfficeCvEnrichment& enrichment,
    CollectorDeadline inbound_deadline, CollectorCancelled cancelled,
    const DocumentPasswords& passwords) {
  CollectorOutcome outcome;
  auto stub = officev1::OfficeRenderService::NewStub(channel);
  grpc::ClientContext context;
  context.set_deadline(capped_collector_deadline(inbound_deadline, kDeadline));
  attach_document_passwords(context, passwords);
  const CancelWatch watch(context, cancelled);
  auto stream = stub->StreamPages(&context);

  // The identity rides the first frame, which the worker reads it from; the
  // payload follows in chunks, the last one marked complete.
  officev1::StreamPagesRequest request;
  officev1::DocumentChunk* identity = request.mutable_chunk();
  identity->set_document_id(document_id);
  identity->set_filename(filename);
  identity->set_content_type(content_type);
  ConcurrentUpload upload(
      context, *stream, request, bytes, /*always_send_chunk=*/true,
      [&bytes](officev1::StreamPagesRequest& frame, size_t offset, size_t length, bool last) {
        officev1::DocumentChunk* chunk = frame.mutable_chunk();
        chunk->set_data(bytes.data() + offset, length);
        chunk->set_complete(last);
      });

  DoclingMapper mapper;
  officev1::StreamPagesResponse event;
  while (stream->Read(&event)) {
    mapper.consume(event);
    event.Clear();
  }
  upload.join();
  const grpc::Status status = stream->Finish();
  if (!status.ok()) {
    outcome.error = "libreoffice collector: " + status.error_message();
    outcome.code = map_code(status.error_code());
    // A password-protected document the office core refused gets the
    // verdict an encrypted PDF gets, so a client branches on one token
    // whatever the format. Only a refusal of the document itself: an
    // outage or a deadline keeps its own code and message.
    if (status.error_code() == grpc::StatusCode::INVALID_ARGUMENT) {
      if (const auto encrypted = encrypted_office_document(bytes); encrypted.has_value()) {
        outcome.error = "libreoffice collector: could not load the document: " +
                        ai::protomolt::parse::pdf::v1::LoadStatus_Name(
                            ai::protomolt::parse::pdf::v1::LOAD_STATUS_PASSWORD_REQUIRED) +
                        " (password-protected " + encrypted->format + ": " +
                        encrypted->evidence + "; " + password_attempt_clause(passwords) + ")";
        outcome.code = grpc::StatusCode::INVALID_ARGUMENT;
      }
    }
    return outcome;
  }
  if (!mapper.finished()) {
    outcome.error = "libreoffice collector: stream ended without a terminal status";
    outcome.code = grpc::StatusCode::UNAVAILABLE;
    return outcome;
  }
  outcome.warnings = mapper.typed_warnings();
  outcome.document = mapper.take();
  // The worker echoes the request's document_id on document_info, and the
  // fold names the document after it. That id is a per-call correlation
  // key (gRParse sends "<name>#<sequence>"), not a file name: the same file
  // parsed twice would report two different origins. The upload's filename
  // is what the origin and the name describe.
  if (!filename.empty()) {
    if (outcome.document.name() == document_id) outcome.document.set_name(filename);
    if (outcome.document.origin().filename() == document_id) {
      outcome.document.mutable_origin()->set_filename(filename);
    }
  }
  // The hybrid leg: native office text and tables are exact, so the CV
  // engines add only what the office core cannot see on its own renders —
  // figure regions, their classes, and barcode payloads.
  // A render that leg could not read is the collector's own warning: the
  // page's figures are absent from this collector's document.
  const auto gone = [&cancelled] { return cancelled && cancelled(); };
  const auto overdue = [inbound_deadline] {
    return std::chrono::system_clock::now() >= inbound_deadline;
  };
  OfficeCvReport enriched;
  try {
    enriched = enrich_office_document(enrichment, &outcome.document,
                                      [&] { return gone() || overdue(); });
  } catch (const HostMemoryExhausted& error) {
    return unfinished(grpc::StatusCode::RESOURCE_EXHAUSTED, error.what());
  }
  if (enriched.stopped) {
    if (gone()) return unfinished(grpc::StatusCode::CANCELLED, "cancelled waiting for host memory");
    if (overdue()) {
      return unfinished(grpc::StatusCode::DEADLINE_EXCEEDED,
                        "the deadline passed waiting for host memory");
    }
    return unfinished(grpc::StatusCode::UNAVAILABLE, "the server is shutting down");
  }
  for (Warning& unreadable : enriched.warnings) {
    outcome.warnings.push_back(std::move(unreadable));
  }
  // A list item belongs to a list; without one its readers make one up. The
  // items are grouped once the figures are in their places, so that a figure
  // drawn between two of them stays there. A slide's items are in the slide's
  // group and stay in it.
  group_list_items(&outcome.document);
  outcome.success = true;
  return outcome;
}

}  // namespace grparse
