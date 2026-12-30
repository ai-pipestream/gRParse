// The chunking RPCs: ChunkHierarchicalSource, ChunkHybridSource and
// StreamChunks.

#include "grparse/document_parser_service.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>
#include <grpcpp/grpcpp.h>

#include "grparse/collector_coordinator.h"
#include "../chunking/chunk_engine.h"
#include "../chunking/chunker.h"
#include "../conversion_outputs.h"
#include "../source_parse.h"
#include "call_reactors.h"
#include "rpc_support.h"

namespace fs = std::filesystem;
namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

// The converted document a chunk response carries when the caller asked for
// it. The chunks themselves never depend on it.
void attach_converted_document(const pipestream::parse::v1::ConvertDocumentOptions& options,
                               const fs::path& filename, CoordinatorResult* result,
                               pipestream::parse::v1::ChunkDocumentResponse* response) {
  auto* entry = response->add_documents();
  entry->set_kind("document");
  auto* content = entry->mutable_content();
  content->set_filename(filename.string());
  *content->mutable_doc() = std::move(result->document);
  render_exports(options, content->doc(), content->mutable_exports());
  entry->set_status(result->failures.empty()
                        ? pipestream::parse::v1::CONVERSION_STATUS_SUCCESS
                        : pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS);
  report_failures(result->failures, entry->mutable_errors());
}

// Without the converted document, a parse some collector failed still says
// so: the failures ride a documents entry with no content, the one place a
// chunk response can carry a status and errors.
void attach_failures(const std::vector<CollectorFailureInfo>& failures,
                     pipestream::parse::v1::ChunkDocumentResponse* response) {
  auto* entry = response->add_documents();
  entry->set_kind("document");
  entry->set_status(pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS);
  report_failures(failures, entry->mutable_errors());
}

// Everything a chunk response carries beside the chunks: the converted
// document or the collector failures, the notices for convert options that
// were not applied (taken out of `parsed`), the chunker's options, and the
// time.
template <typename ChunkRequest, typename ChunkerOptions>
void describe_chunks(const ChunkRequest& chunk_request, const ChunkerOptions& chunker_options,
                     std::chrono::steady_clock::time_point started, SourceParse* parsed,
                     pipestream::parse::v1::ChunkDocumentResponse* response) {
  if (chunk_request.include_converted_doc()) {
    attach_converted_document(chunk_request.convert_options(), parsed->filename,
                              &parsed->result, response);
  } else if (!parsed->result.failures.empty()) {
    attach_failures(parsed->result.failures, response);
  }
  response->mutable_option_notices()->Swap(&parsed->option_notices);
  chunking::fill_chunker_settings(chunker_options, response->mutable_chunker_settings());
  response->set_processing_time(
      std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
}

}  // namespace

grpc::ServerUnaryReactor* DocumentParserService::ChunkHierarchicalSource(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::ChunkHierarchicalSourceRequest* request,
    pipestream::parse::v1::ChunkHierarchicalSourceResponse* response) {
  const uint64_t charge = chunk_charge(*request, request->request().sources());
  const std::string_view initial_doctype = request_doctype(request->request().sources());
  return new ParseUnaryReactor(
      context, executor_, inflight_, charge, initial_doctype,
      [this, context, request, response, initial_doctype] {
        const auto started = std::chrono::steady_clock::now();
        SourceParse parsed;
        parsed.doctype = initial_doctype;
        std::vector<pipestream::parse::v1::Chunk> chunks;
        auto* chunked = response->mutable_response();
        grpc::Status status =
            chunk_hierarchical_source(ParseCall(context), request->request(),
                                      "ChunkHierarchicalSource", &parsed, &chunks, chunked);
        const bool partial_success = !parsed.result.failures.empty();
        if (status.ok()) {
          for (auto& chunk : chunks) *chunked->add_chunks() = std::move(chunk);
          status = refuse_oversized_response(*response, response_byte_cap_,
                                             "ChunkHierarchicalSource");
          if (!status.ok()) response->Clear();
        }
        record_rpc_completion(parsed, status, partial_success, started);
        return status;
      });
}

grpc::ServerUnaryReactor* DocumentParserService::ChunkHybridSource(
    grpc::CallbackServerContext* context,
    const pipestream::parse::v1::ChunkHybridSourceRequest* request,
    pipestream::parse::v1::ChunkHybridSourceResponse* response) {
  const uint64_t charge = chunk_charge(*request, request->request().sources());
  const std::string_view initial_doctype = request_doctype(request->request().sources());
  return new ParseUnaryReactor(
      context, executor_, inflight_, charge, initial_doctype,
      [this, context, request, response, initial_doctype] {
        const auto started = std::chrono::steady_clock::now();
        SourceParse parsed;
        parsed.doctype = initial_doctype;
        std::vector<pipestream::parse::v1::Chunk> chunks;
        auto* chunked = response->mutable_response();
        grpc::Status status = chunk_hybrid_source(ParseCall(context), request->request(),
                                                  "ChunkHybridSource", &parsed, &chunks, chunked);
        const bool partial_success = !parsed.result.failures.empty();
        if (status.ok()) {
          for (auto& chunk : chunks) *chunked->add_chunks() = std::move(chunk);
          status = refuse_oversized_response(*response, response_byte_cap_, "ChunkHybridSource");
          if (!status.ok()) response->Clear();
        }
        record_rpc_completion(parsed, status, partial_success, started);
        return status;
      });
}

grpc::ServerWriteReactor<pipestream::parse::v1::StreamChunksResponse>*
DocumentParserService::StreamChunks(grpc::CallbackServerContext* context,
                                    const pipestream::parse::v1::StreamChunksRequest* request) {
  if (request->chunker_case() == pipestream::parse::v1::StreamChunksRequest::CHUNKER_NOT_SET) {
    return new ParseWriteReactor<pipestream::parse::v1::StreamChunksResponse>(
        grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                     "StreamChunks needs a chunker: set hierarchical or hybrid"));
  }
  const bool hybrid =
      request->chunker_case() == pipestream::parse::v1::StreamChunksRequest::kHybrid;
  const uint64_t charge = hybrid ? chunk_charge(*request, request->hybrid().sources())
                                 : chunk_charge(*request, request->hierarchical().sources());
  const std::string_view initial_doctype =
      hybrid ? request_doctype(request->hybrid().sources())
             : request_doctype(request->hierarchical().sources());
  return new ParseWriteReactor<pipestream::parse::v1::StreamChunksResponse>(
      context, executor_, inflight_, charge, initial_doctype,
      [this, context, request, hybrid, initial_doctype](
          std::vector<pipestream::parse::v1::StreamChunksResponse>* messages,
          InflightCharge* fetched_charge) {
        const auto started = std::chrono::steady_clock::now();
        SourceParse parsed;
        parsed.doctype = initial_doctype;
        std::vector<pipestream::parse::v1::Chunk> chunks;
        pipestream::parse::v1::ChunkDocumentResponse rest;
        const grpc::Status status =
            hybrid ? chunk_hybrid_source(ParseCall(context), request->hybrid(), "StreamChunks",
                                         &parsed, &chunks, &rest)
                   : chunk_hierarchical_source(ParseCall(context), request->hierarchical(),
                                               "StreamChunks", &parsed, &chunks, &rest);
        const bool partial_success = !parsed.result.failures.empty();
        record_rpc_completion(parsed, status, partial_success, started);
        if (!status.ok()) return status;
        // The messages below outlive this work until the last write, so the
        // fetched copy's charge goes with them to the reactor.
        *fetched_charge = std::move(parsed.fetched_charge);
        messages->reserve(chunks.size() + 1);
        for (auto& chunk : chunks) {
          *messages->emplace_back().mutable_chunk() = std::move(chunk);
        }
        auto* summary = messages->emplace_back().mutable_summary();
        summary->set_chunk_count(static_cast<int32_t>(chunks.size()));
        summary->mutable_documents()->Swap(rest.mutable_documents());
        summary->set_processing_time(rest.processing_time());
        if (rest.has_chunker_settings()) {
          summary->mutable_chunker_settings()->Swap(rest.mutable_chunker_settings());
        }
        if (rest.has_chunk_omissions()) {
          summary->mutable_chunk_omissions()->Swap(rest.mutable_chunk_omissions());
        }
        summary->mutable_option_notices()->Swap(rest.mutable_option_notices());
        return grpc::Status::OK;
      });
}

grpc::Status DocumentParserService::chunk_hierarchical_source(
    const ParseCall& call,
    const pipestream::parse::v1::HierarchicalChunkRequest& chunk_request,
    const std::string& surface, SourceParse* parsed,
    std::vector<pipestream::parse::v1::Chunk>* chunks,
    pipestream::parse::v1::ChunkDocumentResponse* response) {
  const auto started = std::chrono::steady_clock::now();
  const grpc::Status target_status = refuse_target(chunk_request.target(), surface);
  if (!target_status.ok()) return target_status;
  const auto embedding_status = embedder_.validate(chunk_request.embedding_options());
  if (!embedding_status.ok()) return embedding_status;
  const grpc::Status parse_status =
      parse_chunk_source(call, chunk_request.sources(), chunk_request.convert_options(),
                         surface, parsed);
  if (!parse_status.ok()) return parse_status;
  const chunking::ChunkOptions options =
      chunking::chunk_options_from(chunk_request.chunking_options());
  pipestream::parse::v1::RenderOmissions omissions;
  *chunks = chunking::chunk_hierarchical(parsed->result.document, parsed->offsets, options,
                                         parsed->filename.string(), &omissions);
  const auto embedded = embedder_.embed(chunk_request.embedding_options(),
                                        [&call] { return call.cancelled(); }, chunks);
  if (!embedded.ok()) return embedded;
  describe_chunks(chunk_request, chunk_request.chunking_options(), started, parsed, response);
  if (left_something_out(omissions)) *response->mutable_chunk_omissions() = std::move(omissions);
  return grpc::Status::OK;
}

grpc::Status DocumentParserService::chunk_hybrid_source(
    const ParseCall& call,
    const pipestream::parse::v1::HybridChunkRequest& chunk_request, const std::string& surface,
    SourceParse* parsed, std::vector<pipestream::parse::v1::Chunk>* chunks,
    pipestream::parse::v1::ChunkDocumentResponse* response) {
  const auto started = std::chrono::steady_clock::now();
  const grpc::Status target_status = refuse_target(chunk_request.target(), surface);
  if (!target_status.ok()) return target_status;
  // The budget decides every boundary, so a request without one, its own or
  // the limit of the model it names, is refused before any work starts.
  const grpc::Status option_status =
      chunking::validate_hybrid_options(chunk_request.chunking_options());
  if (!option_status.ok()) return option_status;
  const auto embedding_status = embedder_.validate(chunk_request.embedding_options());
  if (!embedding_status.ok()) return embedding_status;
  const grpc::Status parse_status =
      parse_chunk_source(call, chunk_request.sources(), chunk_request.convert_options(),
                         surface, parsed);
  if (!parse_status.ok()) return parse_status;
  pipestream::parse::v1::RenderOmissions omissions;
  pipestream::parse::v1::HybridChunkerOptions ran_with;
  const grpc::Status chunk_status = chunking::chunk_hybrid_with(
      &parsed->result.document, parsed->offsets, chunk_request.chunking_options(),
      parsed->filename.string(), [&call] { return call.cancelled(); }, chunks, &omissions,
      &ran_with);
  if (!chunk_status.ok()) return chunk_status;
  const auto embedded = embedder_.embed(chunk_request.embedding_options(),
                                        [&call] { return call.cancelled(); }, chunks);
  if (!embedded.ok()) return embedded;
  describe_chunks(chunk_request, ran_with, started, parsed, response);
  if (left_something_out(omissions)) *response->mutable_chunk_omissions() = std::move(omissions);
  return grpc::Status::OK;
}

grpc::Status DocumentParserService::parse_chunk_source(
    const ParseCall& call,
    const google::protobuf::RepeatedPtrField<pipestream::parse::v1::Source>& sources,
    const pipestream::parse::v1::ConvertDocumentOptions& options, const std::string& surface,
    SourceParse* parsed) {
  pipestream::parse::v1::ConvertDocumentRequest convert;
  *convert.mutable_sources() = sources;
  *convert.mutable_options() = options;
  return parse_source(call, convert, scheduler_, endpoints_, repair_,
                      SourceAdmission{inflight_, fetch_slots_}, surface, parsed);
}

}  // namespace grparse
