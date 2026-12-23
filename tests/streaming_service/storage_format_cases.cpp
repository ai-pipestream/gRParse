// Wiki storage bodies, folded in process: their routing, the render omissions
// and the structural rules they reach the caller with.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/confluence_storage_format.h"
#include "support/check.h"

namespace streaming_service_test {

void verify_unary_storage_suffix_routes_in_process(TestServer* server) {
  // No collector endpoint is configured on this server, so a document that
  // reaches its handler at all proves the route is in process.
  auto client = server->unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("handbook.confluence");
  source->set_base64_string(
      grparse::encode_base64(kStorageBody, sizeof(kStorageBody) - 1));
  request.mutable_request()->mutable_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_TEXT);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = client->ConvertSource(&context, request, &response);
  require(status.ok(), "storage conversion failed: " + status.error_message());
  require(response.response().status() == pipestream::parse::v1::CONVERSION_STATUS_SUCCESS,
          "the storage parse is a full success");

  const auto& document = response.response().document().doc();
  require(document.origin().mimetype() == grparse::kConfluenceStorageMimetype,
          "the origin carries the storage content type: " +
              document.origin().mimetype());
  require(document.origin().filename() == "handbook.confluence" &&
              document.name() == "handbook.confluence",
          "identity comes from the request filename");
  require(document.texts_size() == 3, "heading, paragraph and task");
  require(document.texts(0).section_header().level() == 1,
          "the heading kept its level through the service");
  require(document.texts(0).section_header().base().source_size() == 1 &&
              document.texts(0).section_header().base().source(0).collector().collector() ==
                  "confluence-storage",
          "items are attributed to the storage handler");
  require(response.response().document().exports().text() == "Runbook\nstep one\ndone",
          "the text export of the storage body: " +
              response.response().document().exports().text());
}

namespace {

// A storage body no rendering carries whole. 65 x 64 is past the storage
// handler's grid ceiling, so the table keeps its flat cells and every
// renderer places them itself. Its one cell spans the whole table and is
// 17,000 bytes long: repeating it at 4,160 positions is over the document's
// budget for repeated cell text, so each rendering places it once.
std::string wide_span_storage() {
  std::string storage = "<p>before</p><table><tbody><tr><td rowspan=\"65\" colspan=\"64\">" +
                        std::string(17000, 'x') + "</td></tr>";
  for (int row = 1; row < 65; ++row) storage += "<tr></tr>";
  storage += "</tbody></table>";
  return storage;
}

pipestream::parse::v1::Source storage_source(const std::string& body) {
  pipestream::parse::v1::Source source;
  source.mutable_file()->set_filename("wide.confluence");
  source.mutable_file()->set_base64_string(grparse::encode_base64(body.data(), body.size()));
  return source;
}

// The report every rendering of wide_span_storage owes: one span placed
// once, in a table that was not cut, named by its self_ref.
void require_the_span(const pipestream::parse::v1::RenderOmissions& omissions,
                      const std::string& where) {
  require(omissions.spans_not_repeated() == 1 && omissions.tables_cut() == 0 &&
              omissions.tables_size() == 1 && omissions.tables(0).item_ref() == "#/tables/0" &&
              omissions.tables(0).spans_not_repeated() == 1 &&
              omissions.tables(0).declared_rows() == 65 &&
              omissions.tables(0).declared_cols() == 64 &&
              omissions.tables(0).kept_rows() == 65 && omissions.tables(0).kept_cols() == 64,
          where + " names the table and the span it placed once: " +
              omissions.ShortDebugString());
}

// The request both conversion surfaces answer for wide_span_storage: three
// exports that lay the table out, one that does not, and the chunks.
pipestream::parse::v1::ConvertSourceRequest wide_span_request() {
  pipestream::parse::v1::ConvertSourceRequest convert;
  *convert.mutable_request()->add_sources() = storage_source(wide_span_storage());
  auto* options = convert.mutable_request()->mutable_options();
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_TEXT);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_MARKDOWN);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_HTML);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_LATEX);
  options->add_to_formats(pipestream::parse::v1::OUTPUT_FORMAT_CHUNKS);
  options->set_md_compact_tables(true);
  return convert;
}

// Each export that lays the table out reports it under its format, in
// render order; the text export has nothing to report.
void require_the_export_omissions(const pipestream::parse::v1::DocumentExports& exports,
                                  const std::string& where) {
  require(exports.omissions_size() == 3,
          where + ": each export that lays the table out reports it, the text export has " +
              "nothing to: " + std::to_string(exports.omissions_size()) + " entries");
  const pipestream::parse::v1::OutputFormat formats[] = {
      pipestream::parse::v1::OUTPUT_FORMAT_MARKDOWN,
      pipestream::parse::v1::OUTPUT_FORMAT_HTML,
      pipestream::parse::v1::OUTPUT_FORMAT_LATEX,
  };
  for (int index = 0; index < 3; ++index) {
    const auto& entry = exports.omissions(index);
    require(entry.format() == formats[index],
            where + ": the entries follow the formats in render order: " +
                pipestream::parse::v1::OutputFormat_Name(entry.format()));
    require_the_span(entry.omissions(),
                     where + "'s " + pipestream::parse::v1::OutputFormat_Name(entry.format()) +
                         " export");
  }
}

}  // namespace

// A rendering that reached a budget says so on the wire, typed, beside the
// export or the chunks it describes: before, only the service's stderr did.
void verify_render_omissions_reach_the_caller(TestServer* server) {
  const std::string storage = wide_span_storage();
  auto client = server->unary_stub();

  pipestream::parse::v1::ConvertSourceRequest convert = wide_span_request();
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&context, convert, &response);
    require(status.ok(), "the wide table converts: " + status.error_message());
    const auto& data = response.response().document().doc().tables(0).data();
    require(data.num_rows() == 65 && data.num_cols() == 64 && data.grid_size() == 0,
            "the storage table keeps its flat cells");
    const auto& exports = response.response().document().exports();
    require(exports.has_text() && exports.has_md() && exports.has_html() && exports.has_latex(),
            "every requested export is rendered");
    require_the_export_omissions(exports, "ConvertSource");
    require(response.response().has_chunk_omissions(),
            "ConvertSource says what its chunks left out");
    require_the_span(response.response().chunk_omissions(), "ConvertSource's chunk list");
  }

  pipestream::parse::v1::ChunkHierarchicalSourceRequest chunk;
  *chunk.mutable_request()->add_sources() = storage_source(storage);
  chunk.mutable_request()->set_include_converted_doc(true);
  chunk.mutable_request()->mutable_convert_options()->add_to_formats(
      pipestream::parse::v1::OUTPUT_FORMAT_HTML);
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ChunkHierarchicalSourceResponse response;
    const grpc::Status status = client->ChunkHierarchicalSource(&context, chunk, &response);
    require(status.ok(), "the wide table chunks: " + status.error_message());
    require(response.response().has_chunk_omissions(),
            "ChunkHierarchicalSource says what its chunks left out");
    require_the_span(response.response().chunk_omissions(), "the hierarchical chunk list");
    require(response.response().documents_size() == 1 &&
                response.response().documents(0).content().exports().omissions_size() == 1,
            "the converted document's export reports its own omissions");
    require_the_span(response.response().documents(0).content().exports().omissions(0).omissions(),
                     "the converted document's HTML export");
  }

  pipestream::parse::v1::ChunkHybridSourceRequest hybrid;
  *hybrid.mutable_request()->add_sources() = storage_source(storage);
  hybrid.mutable_request()->mutable_chunking_options()->set_max_tokens(64);
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ChunkHybridSourceResponse response;
    const grpc::Status status = client->ChunkHybridSource(&context, hybrid, &response);
    require(status.ok(), "the wide table chunks under a budget: " + status.error_message());
    require(response.response().has_chunk_omissions(),
            "ChunkHybridSource says what its chunks left out");
    require_the_span(response.response().chunk_omissions(), "the hybrid chunk list");
  }

  pipestream::parse::v1::StreamChunksRequest stream;
  *stream.mutable_hierarchical() = chunk.request();
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto reader = client->StreamChunks(&context, stream);
    pipestream::parse::v1::StreamChunksResponse message;
    pipestream::parse::v1::StreamChunksSummary summary;
    while (reader->Read(&message)) {
      if (message.has_summary()) summary = message.summary();
    }
    const grpc::Status status = reader->Finish();
    require(status.ok(), "the wide table streams its chunks: " + status.error_message());
    require(summary.has_chunk_omissions(), "the StreamChunks summary carries the report");
    require_the_span(summary.chunk_omissions(), "the streamed chunk list");
  }

  // A document every rendering carries whole reports nothing anywhere.
  convert.mutable_request()->clear_sources();
  *convert.mutable_request()->add_sources() =
      storage_source(std::string(kStorageBody, sizeof(kStorageBody) - 1));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse whole;
  const grpc::Status status = client->ConvertSource(&context, convert, &whole);
  require(status.ok(), "the small body converts: " + status.error_message());
  require(whole.response().chunks_size() > 0 &&
              whole.response().document().exports().omissions_size() == 0 &&
              !whole.response().has_chunk_omissions(),
          "complete renderings carry no omissions");
}

// StreamDocument answers the same request with the same reports, through
// the code ConvertSource fills its response with: what the exports left out
// rides inside source_outputs.exports, what the chunks left out beside them.
void verify_stream_document_reports_render_omissions(TestServer* server) {
  auto client = server->stub();
  pipestream::parse::v1::ConvertSourceRequest convert = wide_span_request();
  const auto outputs_of = [&client](const pipestream::parse::v1::ConvertSourceRequest& request,
                                    const std::string& what) {
    const EnvelopeRun run = run_stream_document(client.get(), stream_document_request(request));
    require(run.status.ok(), what + " streams: " + run.status.error_message());
    const auto outputs = std::ranges::find_if(
        run.envelopes, [](const auto& envelope) { return envelope.has_source_outputs(); });
    require(outputs != run.envelopes.end(), what + " sends its source_outputs");
    return outputs->source_outputs();
  };

  const auto sent = outputs_of(convert, "the wide table");
  require(sent.exports().has_md() && sent.chunks_size() > 0,
          "the stream carries the exports and the chunks");
  require_the_export_omissions(sent.exports(), "StreamDocument");
  require(sent.has_chunk_omissions(), "StreamDocument says what its chunks left out");
  require_the_span(sent.chunk_omissions(), "StreamDocument's chunk list");

  convert.mutable_request()->clear_sources();
  *convert.mutable_request()->add_sources() =
      storage_source(std::string(kStorageBody, sizeof(kStorageBody) - 1));
  const auto whole = outputs_of(convert, "the small body");
  require(whole.chunks_size() > 0 && whole.exports().omissions_size() == 0 &&
              !whole.has_chunk_omissions(),
          "complete renderings carry no omissions on the stream either");
}

void verify_stream_storage_content_type_routes_in_process(TestServer* server) {
  auto client = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("storage-test");
  source.set_filename("page.bin");
  source.set_content_type(grparse::kConfluenceStorageMimetype);
  source.set_data(kStorageBody);
  source.set_complete(true);
  require(stream->Write(source), "storage client could not write source chunk");
  stream->WritesDone();

  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) events.push_back(event);
  const grpc::Status status = stream->Finish();
  require(status.ok(), "storage stream failed: " + status.error_message());
  require(events.size() == 2, "one collector document and the terminal event");
  require(events.at(0).has_collector_document(),
          "the content type routed to a collector, not the CV path");
  require(events.at(0).collector_document().collector() ==
              pipestream::parse::v1::COLLECTOR_CONFLUENCE,
          "the storage content type routes to the storage handler");
  const auto& document = events.at(0).collector_document().document();
  require(document.texts_size() == 3, "the streamed parse has the same shape");
  require(document.texts(2).list_item().base().label() ==
              docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED,
          "the completed task survived the stream");
  require(events.at(1).has_complete(), "terminal metadata event");
}

namespace {

grpc::Status convert_storage(TestServer* server,
                             const pipestream::parse::v1::ConvertDocumentOptions& options,
                             pipestream::parse::v1::ConvertSourceResponse* response) {
  auto client = server->unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("handbook.confluence");
  source->set_base64_string(grparse::encode_base64(kStorageBody, sizeof(kStorageBody) - 1));
  *request.mutable_request()->mutable_options() = options;
  return client->ConvertSource(&context, request, response);
}

}  // namespace

void verify_structure_validation_on_the_wire(TestServer* server) {
  pipestream::parse::v1::ConvertSourceResponse plain;
  require(convert_storage(server, {}, &plain).ok(), "the plain conversion succeeds");
  require(plain.response().structure_findings().empty(), "validation is off by default");

  pipestream::parse::v1::ConvertDocumentOptions report;
  report.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
  pipestream::parse::v1::ConvertSourceResponse reported;
  require(convert_storage(server, report, &reported).ok(), "REPORT succeeds");
  const auto expected = local_findings(reported.response().document().doc());
  require(wire_findings(reported.response().structure_findings()) == expected,
          "REPORT returns the findings of the returned document");

  pipestream::parse::v1::ConvertDocumentOptions enforce;
  enforce.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_ENFORCE);
  pipestream::parse::v1::ConvertSourceResponse enforced;
  const grpc::Status status = convert_storage(server, enforce, &enforced);
  require(expected.empty() ? status.ok()
                           : status.error_code() == grpc::StatusCode::FAILED_PRECONDITION,
          "ENFORCE fails exactly when the document breaks a rule: " + status.error_message());

  pipestream::parse::v1::ConvertDocumentOptions contradictory;
  contradictory.add_structure_validation_rules(pipestream::parse::v1::STRUCTURE_RULE_EMPTY_GROUP);
  pipestream::parse::v1::ConvertSourceResponse refused;
  const grpc::Status rejected = convert_storage(server, contradictory, &refused);
  require(rejected.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              rejected.error_message().contains("structure_validation_rules"),
          "a rule filter without validation is refused: " + rejected.error_message());

  // The stream attaches REPORT findings to each collector document.
  auto client = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = client->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk source;
  source.set_document_id("structure-test");
  source.set_filename("page.bin");
  source.set_content_type(grparse::kConfluenceStorageMimetype);
  source.set_data(kStorageBody);
  source.set_complete(true);
  source.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
  require(stream->Write(source), "could not write the structure chunk");
  stream->WritesDone();
  std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) events.push_back(event);
  require(stream->Finish().ok(), "the REPORT stream succeeds");
  require(!events.empty() && events.at(0).has_collector_document(), "a collector document");
  const auto& streamed = events.at(0).collector_document();
  require(wire_findings(streamed.structure_findings()) == local_findings(streamed.document()),
          "the stream reports the findings of the document it emits");
}

void verify_table_cell_limits_on_the_wire(TestServer* server) {
  struct Case {
    std::optional<uint64_t> per_table;
    std::optional<uint64_t> total;
    std::vector<int> expected;
  };
  const Case cases[] = {
      {std::nullopt, std::nullopt, {}},
      {3, std::nullopt, {pipestream::parse::v1::STRUCTURE_RULE_TABLE_CELLS_OVER_LIMIT}},
      {10, 3, {pipestream::parse::v1::STRUCTURE_RULE_TOTAL_TABLE_CELLS_OVER_LIMIT}},
  };
  for (const Case& c : cases) {
    pipestream::parse::v1::StructureTableCellLimits limits;
    if (c.per_table) limits.set_max_table_cells(*c.per_table);
    if (c.total) limits.set_max_total_table_cells(*c.total);
    const bool set = c.per_table.has_value() || c.total.has_value();
    const std::string label = "limits " + std::to_string(c.per_table.value_or(0)) + "/" +
                              std::to_string(c.total.value_or(0));

    pipestream::parse::v1::ConvertDocumentOptions options;
    options.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
    if (set) *options.mutable_structure_table_cell_limits() = limits;
    auto client = server->unary_stub();
    grpc::ClientContext unary_context;
    unary_context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ConvertSourceRequest request;
    auto* file = request.mutable_request()->add_sources()->mutable_file();
    file->set_filename("table.confluence");
    file->set_base64_string(grparse::encode_base64(kStorageTable, sizeof(kStorageTable) - 1));
    *request.mutable_request()->mutable_options() = options;
    pipestream::parse::v1::ConvertSourceResponse response;
    const grpc::Status status = client->ConvertSource(&unary_context, request, &response);
    require(status.ok(), "unary " + label + ": " + status.error_message());
    require(response.response().document().doc().tables_size() == 1,
            "the storage table converts to one table");
    require(rules_on_the_wire(response.response().structure_findings()) == c.expected,
            "unary field 66 decides the cell findings: " + label);

    auto stub = server->stub();
    grpc::ClientContext stream_context;
    stream_context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = stub->StreamProcessDocument(&stream_context);
    pipestream::parse::v1::DocumentChunk chunk;
    chunk.set_document_id("cell-limits");
    chunk.set_filename("table.bin");
    chunk.set_content_type(grparse::kConfluenceStorageMimetype);
    chunk.set_data(kStorageTable);
    chunk.set_complete(true);
    chunk.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_REPORT);
    if (set) *chunk.mutable_structure_table_cell_limits() = limits;
    require(stream->Write(chunk), "could not write the cell-limits chunk");
    stream->WritesDone();
    std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
    pipestream::parse::v1::DocumentStreamEvent event;
    while (stream->Read(&event)) events.push_back(event);
    const grpc::Status finished = stream->Finish();
    require(finished.ok(), "stream " + label + ": " + finished.error_message());
    require(!events.empty() && events.at(0).has_collector_document(), "a collector document");
    require(rules_on_the_wire(events.at(0).collector_document().structure_findings()) ==
                c.expected,
            "DocumentChunk field 14 decides the cell findings: " + label);
  }

  // ENFORCE with a per-table limit the table breaks fails the stream.
  auto stub = server->stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto stream = stub->StreamProcessDocument(&context);
  pipestream::parse::v1::DocumentChunk chunk;
  chunk.set_document_id("cell-limits-enforce");
  chunk.set_filename("table.bin");
  chunk.set_content_type(grparse::kConfluenceStorageMimetype);
  chunk.set_data(kStorageTable);
  chunk.set_complete(true);
  chunk.set_structure_validation(pipestream::parse::v1::STRUCTURE_VALIDATION_ENFORCE);
  chunk.mutable_structure_table_cell_limits()->set_max_table_cells(3);
  require(stream->Write(chunk), "could not write the enforce chunk");
  stream->WritesDone();
  pipestream::parse::v1::DocumentStreamEvent event;
  while (stream->Read(&event)) {
  }
  const grpc::Status enforced = stream->Finish();
  require(enforced.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
              enforced.error_message().contains("table_cells_over_limit"),
          "ENFORCE with field 14 fails the stream: " + enforced.error_message());
}

}  // namespace streaming_service_test
