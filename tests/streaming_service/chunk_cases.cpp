// The chunk RPCs and their embeddings.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

#include <google/protobuf/descriptor.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "../../src/source_parse.h"
#include "support/check.h"

namespace streaming_service_test {

// The chunk RPCs have nowhere to report a delivery, so a target is refused
// rather than skipped; and a collector that failed beside a surviving one
// shows up even when the converted document was not asked for.
void verify_chunk_rpcs_refuse_targets_and_surface_failures(TestServer* server) {
  auto client = server->unary_stub();
  const auto source_request = [] {
    pipestream::parse::v1::ChunkHierarchicalSourceRequest request;
    auto* source = request.mutable_request()->add_sources()->mutable_file();
    source->set_filename("image.png");
    source->set_base64_string("bWVtb3J5");
    return request;
  };
  {
    auto request = source_request();
    request.mutable_request()->mutable_target()->mutable_zip();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ChunkHierarchicalSourceResponse response;
    const grpc::Status status = client->ChunkHierarchicalSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("target"),
            "a hierarchical chunk target is refused: " + status.error_message());
  }
  {
    pipestream::parse::v1::ChunkHybridSourceRequest request;
    *request.mutable_request()->mutable_sources() = source_request().request().sources();
    request.mutable_request()->mutable_chunking_options()->set_max_tokens(64);
    request.mutable_request()->mutable_target()->mutable_zip();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ChunkHybridSourceResponse response;
    const grpc::Status status = client->ChunkHybridSource(&context, request, &response);
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("target"),
            "a hybrid chunk target is refused: " + status.error_message());
  }
  {
    // The email collector is not configured here, so it fails beside CV.
    auto request = source_request();
    auto* options = request.mutable_request()->mutable_convert_options();
    options->add_collectors(pipestream::parse::v1::COLLECTOR_GRPARSE_CV);
    options->add_collectors(pipestream::parse::v1::COLLECTOR_EMAIL);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    pipestream::parse::v1::ChunkHierarchicalSourceResponse response;
    const grpc::Status status = client->ChunkHierarchicalSource(&context, request, &response);
    require(status.ok(), "a partial parse still chunks: " + status.error_message());
    require(response.response().chunks_size() == 3, "the surviving collector's chunks");
    require(response.response().documents_size() == 1, "the failures ride a documents entry");
    const auto& entry = response.response().documents(0);
    require(entry.status() == pipestream::parse::v1::CONVERSION_STATUS_PARTIAL_SUCCESS &&
                !entry.has_content() && entry.errors_size() == 1 &&
                entry.errors(0).module_name() == "collector:email",
            "the entry names the failed collector without a document");
  }
}

// One real parse through the chunking RPCs: the same source ConvertSource
// takes, chunked instead of exported.
void verify_hierarchical_chunk_rpc_carries_digest_and_offsets(TestServer* server) {
  auto client = server->unary_stub();
  pipestream::parse::v1::ChunkHierarchicalSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("image.png");
  source->set_base64_string("bWVtb3J5");
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ChunkHierarchicalSourceResponse response;
  const grpc::Status status = client->ChunkHierarchicalSource(&context, request, &response);
  require(status.ok(), "hierarchical chunking failed: " + status.error_message());

  const auto& chunks = response.response().chunks();
  require(chunks.size() == 3, "one chunk per recognized line");
  const std::vector<std::string> expected{"one", "two", "three"};
  // The offsets are the parse's own: three lines separated by one code point
  // each in the document's text stream.
  const std::vector<std::pair<int, int>> spans{{0, 3}, {4, 7}, {8, 13}};
  for (int index = 0; index < chunks.size(); ++index) {
    const auto& chunk = chunks.Get(index);
    require(chunk.text() == expected.at(static_cast<size_t>(index)), "chunk text");
    require(!chunk.has_embedding(), "embeddings remain absent by default");
    require(chunk.filename() == "image.png", "every chunk names its source file");
    require(chunk.chunk_index() == index, "chunk_index is the emission ordinal");
    require(chunk.rules_digest() == "grparse-hier/2", "the hierarchical rules digest rides out");
    require(chunk.num_tokens() == 1, "one word, one token");
    require(chunk.has_start_offset() && chunk.has_end_offset(),
            "a parse with an offset table gives its chunks spans");
    require(chunk.start_offset() == spans.at(static_cast<size_t>(index)).first &&
                chunk.end_offset() == spans.at(static_cast<size_t>(index)).second,
            "the chunk span is the parse's own offset entry");
    require(chunk.page_numbers_size() == 1 && chunk.page_numbers(0) == index + 1,
            "the chunk carries the page it came from");
    require(chunk.typed_metadata().at("text_source").string_value() == "ocr" &&
                chunk.text_source() == ai::pipestream::parse::v1::CHUNK_TEXT_SOURCE_OCR,
            "the recognized-text source rides typed");
    const std::string producer =
        std::string("grparse-") + GRPARSE_VERSION + "-" + GRPARSE_ORT_PACKAGE_NAME;
    require(chunk.producer() == producer, "every chunk names the build that produced it");
    require(chunk.chunk_key().size() == 64, "every chunk carries its storage key");
  }
  require(chunks.Get(0).chunk_key() != chunks.Get(1).chunk_key(),
          "sibling chunks have distinct keys");
  require(response.response().documents().empty(),
          "the converted document rides along only when it is asked for");
  require(response.response().processing_time() >= 0.0, "processing time is reported");
  // The chunker and the options it ran with, typed, every default filled
  // in, so a reader never looks a key up in a bag.
  require(response.response().has_chunker_settings() &&
              response.response().chunker_settings().has_hierarchical(),
          "the response names the hierarchical chunker in a typed field");
  const auto& ran_with = response.response().chunker_settings().hierarchical();
  require(!ran_with.use_markdown_tables() && !ran_with.include_raw_text(),
          "the typed settings carry the request's own choices");
  require(ran_with.has_use_markdown_images() && !ran_with.use_markdown_images() &&
              ran_with.image_placeholder() == "![IMAGE]",
          "and state the defaults the request left unset");
}

void verify_hybrid_chunk_rpc_merges_and_validates(TestServer* server) {
  auto client = server->unary_stub();
  pipestream::parse::v1::ChunkHybridSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("image.png");
  source->set_base64_string("bWVtb3J5");
  request.mutable_request()->set_include_converted_doc(true);
  request.mutable_request()->mutable_chunking_options()->set_max_tokens(8);

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ChunkHybridSourceResponse response;
  const grpc::Status status = client->ChunkHybridSource(&context, request, &response);
  require(status.ok(), "hybrid chunking failed: " + status.error_message());
  require(response.response().chunks_size() == 1,
          "three peers under one empty trail merge inside the budget");
  const auto& chunk = response.response().chunks(0);
  require(chunk.text() == "one\ntwo\nthree", "merged peers join with a newline");
  require(chunk.rules_digest() ==
              "grparse-hybrid/2;tok=wordish/1;sent=sentence/1;max_tokens=8;merge_peers=true",
          "the hybrid rules digest spells out the budget: " + chunk.rules_digest());
  require(chunk.start_offset() == 0 && chunk.end_offset() == 13,
          "the merged span is the union of the merged chunks' spans");
  require(chunk.doc_items_size() == 3, "the merged chunk names every item it consumed");
  require(response.response().documents_size() == 1 &&
              response.response().documents(0).content().doc().texts_size() == 3,
          "include_converted_doc returns the parsed document too");
  const auto& identity = response.response().documents(0).content().doc().parse();
  require(identity.producer() == chunk.producer() && identity.options_digest().size() == 64 &&
              identity.settings_digest().size() == 64 && !identity.build().empty(),
          "the document names the build, settings and options that produced it");
  require(chunk.chunk_key().size() == 64, "the hybrid chunk carries its storage key");
  require(response.response().chunker_settings().has_hybrid(),
          "the response names the hybrid chunker in a typed field");
  const auto& ran_with = response.response().chunker_settings().hybrid();
  require(ran_with.max_tokens() == 8, "the typed settings carry the request budget");
  require(ran_with.has_merge_peers() && ran_with.merge_peers() &&
              ran_with.tokenizer() == "wordish/1" &&
              ran_with.has_use_markdown_images() && !ran_with.use_markdown_images() &&
              ran_with.image_placeholder() == "![IMAGE]",
          "and state the defaults the request left unset");
  require(!ran_with.has_tokenizer_path(),
          "a tokenizer path nobody set is not invented");

  pipestream::parse::v1::ChunkHybridSourceRequest without_budget;
  *without_budget.mutable_request()->add_sources() = request.request().sources(0);
  grpc::ClientContext budget_context;
  pipestream::parse::v1::ChunkHybridSourceResponse rejected;
  const grpc::Status budget_status =
      client->ChunkHybridSource(&budget_context, without_budget, &rejected);
  require(budget_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "a hybrid request without a budget must be rejected");
  require(budget_status.error_message().contains("max_tokens"),
          "the rejection names the missing option: " + budget_status.error_message());

  pipestream::parse::v1::ChunkHybridSourceRequest foreign_tokenizer = request;
  foreign_tokenizer.mutable_request()->mutable_chunking_options()->set_tokenizer("bpe");
  grpc::ClientContext tokenizer_context;
  pipestream::parse::v1::ChunkHybridSourceResponse tokenizer_rejected;
  const grpc::Status tokenizer_status =
      client->ChunkHybridSource(&tokenizer_context, foreign_tokenizer, &tokenizer_rejected);
  require(tokenizer_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT,
          "an unknown tokenizer must be rejected");
  require(tokenizer_status.error_message().contains("wordish/1"),
          "the rejection lists what is supported: " + tokenizer_status.error_message());

  // A status longer than a client takes would arrive as an error of the
  // transport's, so a value of any length still gets this refusal. It comes
  // before the source is read, which has nothing to read here.
  foreign_tokenizer.mutable_request()->mutable_chunking_options()->set_tokenizer(
      std::string(17'000, 'a'));
  foreign_tokenizer.mutable_request()->mutable_sources(0)->mutable_file()->set_base64_string("%");
  grpc::ClientContext long_context;
  const grpc::Status long_status =
      client->ChunkHybridSource(&long_context, foreign_tokenizer, &tokenizer_rejected);
  require(long_status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              long_status.error_message().contains("wordish/1"),
          "a long value is refused in the same way: " + long_status.error_message());
}

namespace {

// "acme/tiny-embedder", the one model of the server's tokenizer directory
// for as long as this object lives. It takes six tokens.
class TinyEmbedder {
 public:
  TinyEmbedder() {
    const char* data = std::getenv("GRPARSE_TEST_DATA_DIR");
    require(data != nullptr, "GRPARSE_TEST_DATA_DIR must point at tests/data");
    std::filesystem::create_directories(model_);
    std::filesystem::copy_file(std::filesystem::path(data) / "chunk_tokenizer_tiny.json",
                               model_ / "tokenizer.json",
                               std::filesystem::copy_options::overwrite_existing);
    std::ofstream(model_ / "sentence_bert_config.json") << R"({"max_seq_length": 6})";
    setenv("GRPARSE_TOKENIZER_DIR", directory_.c_str(), 1);
  }
  ~TinyEmbedder() {
    unsetenv("GRPARSE_TOKENIZER_DIR");
    std::error_code ignored;  // The name holds the process id: no later run meets a leftover.
    std::filesystem::remove_all(directory_, ignored);
  }
  TinyEmbedder(const TinyEmbedder&) = delete;
  TinyEmbedder& operator=(const TinyEmbedder&) = delete;

  void break_the_tokenizer() const { std::ofstream(model_ / "tokenizer.json") << "{}"; }

 private:
  const std::filesystem::path directory_ =
      std::filesystem::temp_directory_path() / ("grparse-chunk-rpc-" + std::to_string(::getpid()));
  const std::filesystem::path model_ = directory_ / "acme--tiny-embedder";
};

}  // namespace

// A request that names a model and no budget is cut to what the model takes,
// and the response says what that was. A model whose tokenizer.json is none is
// refused as if it were not there, and not as a failure of the server.
void verify_hybrid_chunk_rpc_states_the_budget_of_a_model(TestServer* server) {
  const TinyEmbedder model;
  pipestream::parse::v1::ChunkHybridSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("image.png");
  source->set_base64_string("bWVtb3J5");
  request.mutable_request()->mutable_chunking_options()->set_tokenizer("acme/tiny-embedder");
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ChunkHybridSourceResponse response;
  const grpc::Status status =
      server->unary_stub()->ChunkHybridSource(&context, request, &response);

  model.break_the_tokenizer();
  grpc::ClientContext broken_context;
  broken_context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ChunkHybridSourceResponse no_chunks;
  const grpc::Status broken =
      server->unary_stub()->ChunkHybridSource(&broken_context, request, &no_chunks);
  require(broken.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              broken.error_message().contains("'acme/tiny-embedder' is none of them"),
          "a broken model is refused by its name: " + broken.error_message());

  require(status.ok(), "a model's name needs no budget: " + status.error_message());
  const auto& ran_with = response.response().chunker_settings().hybrid();
  require(ran_with.tokenizer() == "acme/tiny-embedder" && ran_with.max_tokens() == 6,
          "the settings name the model and its limit: " + ran_with.ShortDebugString());
  require(response.response().chunks_size() > 0, "the page is chunked");
  const std::string& digest = response.response().chunks(0).rules_digest();
  require(digest.contains("tok=acme/tiny-embedder;") && digest.contains(";max_tokens=6;"),
          "and so does every chunk: " + digest);
}

// The named tokenizer is read when the chunks are cut, after the parse. What
// a conversion call refuses there names the call, as what it refuses before.
void verify_a_refusal_after_the_parse_names_the_call(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  const TinyEmbedder model;
  model.break_the_tokenizer();
  parsev1::ConvertSourceRequest request = unary_request();
  auto* options = request.mutable_request()->mutable_options();
  options->add_to_formats(parsev1::OUTPUT_FORMAT_CHUNKS);
  options->mutable_hybrid_chunking()->set_tokenizer("acme/tiny-embedder");

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  parsev1::ConvertSourceResponse response;
  const grpc::Status unary = server->unary_stub()->ConvertSource(&context, request, &response);
  require(unary.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              unary.error_message().starts_with("ConvertSource: ") &&
              unary.error_message().contains("'acme/tiny-embedder' is none of them"),
          "ConvertSource names itself: " + unary.error_message());

  const auto client = server->stub();
  const EnvelopeRun run = run_stream_document(client.get(), stream_document_request(request));
  const auto refused = std::ranges::find_if(
      run.envelopes, [](const auto& envelope) { return envelope.has_error(); });
  require(refused != run.envelopes.end(), "the source fails on the stream too");
  require(refused->error().code() == parsev1::STREAM_ERROR_CODE_INVALID_ARGUMENT &&
              refused->error().message().starts_with("StreamDocument: "),
          "StreamDocument names itself: " + refused->error().message());
}

namespace {

// Reads a StreamChunks call to its end.
struct StreamedChunks {
  grpc::Status status;
  std::vector<pipestream::parse::v1::StreamChunksResponse> messages;
};

StreamedChunks read_stream_chunks(TestServer* server,
                                  const pipestream::parse::v1::StreamChunksRequest& request) {
  auto client = server->unary_stub();
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  auto reader = client->StreamChunks(&context, request);
  StreamedChunks streamed;
  pipestream::parse::v1::StreamChunksResponse message;
  while (reader->Read(&message)) streamed.messages.push_back(message);
  streamed.status = reader->Finish();
  return streamed;
}

}  // namespace

// The two retired bags are off the wire, not merely unwritten: a chunk has
// no string `metadata` map and a chunk response no `chunking_info` map. A
// reader takes typed_metadata and chunker_settings, and neither number nor
// name can come back meaning something else.
void verify_the_retired_chunk_maps_are_off_the_wire() {
  struct Retired {
    const google::protobuf::Descriptor* message;
    int number;
    const char* name;
  };
  const Retired retired[] = {
      {pipestream::parse::v1::Chunk::descriptor(), 10, "metadata"},
      {pipestream::parse::v1::ChunkDocumentResponse::descriptor(), 4, "chunking_info"},
      {pipestream::parse::v1::StreamChunksSummary::descriptor(), 4, "chunking_info"},
  };
  for (const Retired& field : retired) {
    const std::string where = std::string(field.message->name()) + "." + field.name;
    require(field.message->FindFieldByNumber(field.number) == nullptr &&
                field.message->FindFieldByName(field.name) == nullptr,
            where + " is no longer a field");
    require(field.message->IsReservedNumber(field.number) &&
                field.message->IsReservedName(field.name),
            where + ": its number and name are reserved");
  }
}

// The streamed chunker sends exactly the unary chunks, one per message in
// order, then one summary; a refused request sends nothing.
void verify_stream_chunks_matches_the_unary_chunkers(TestServer* server) {
  auto client = server->unary_stub();
  pipestream::parse::v1::ChunkHierarchicalSourceRequest unary;
  auto* source = unary.mutable_request()->add_sources()->mutable_file();
  source->set_filename("image.png");
  source->set_base64_string("bWVtb3J5");
  grpc::ClientContext unary_context;
  unary_context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ChunkHierarchicalSourceResponse baseline;
  require(client->ChunkHierarchicalSource(&unary_context, unary, &baseline).ok(),
          "baseline hierarchical chunking");

  pipestream::parse::v1::StreamChunksRequest hierarchical;
  *hierarchical.mutable_hierarchical() = unary.request();
  const StreamedChunks streamed = read_stream_chunks(server, hierarchical);
  require(streamed.status.ok(), "streamed chunking failed: " + streamed.status.error_message());
  const auto& chunks = baseline.response().chunks();
  require(streamed.messages.size() == static_cast<size_t>(chunks.size()) + 1,
          "one message per chunk, then the summary");
  for (int index = 0; index < chunks.size(); ++index) {
    const auto& message = streamed.messages.at(static_cast<size_t>(index));
    require(message.has_chunk() && same_message(message.chunk(), chunks.Get(index)),
            "each streamed chunk is the unary chunk at the same position");
  }
  const auto& summary = streamed.messages.back();
  require(summary.has_summary(), "the stream ends with its summary");
  require(summary.summary().chunk_count() == chunks.size(), "the summary counts the chunks");
  require(summary.summary().documents().empty(),
          "the converted document rides along only when it is asked for");
  require(summary.summary().chunker_settings().has_hierarchical() &&
              summary.summary().chunker_settings().hierarchical().image_placeholder() ==
                  "![IMAGE]",
          "the summary carries the typed chunker settings");

  pipestream::parse::v1::StreamChunksRequest hybrid;
  *hybrid.mutable_hybrid()->add_sources() = unary.request().sources(0);
  hybrid.mutable_hybrid()->set_include_converted_doc(true);
  hybrid.mutable_hybrid()->mutable_chunking_options()->set_max_tokens(8);
  const StreamedChunks merged = read_stream_chunks(server, hybrid);
  require(merged.status.ok(), "streamed hybrid failed: " + merged.status.error_message());
  require(merged.messages.size() == 2 && merged.messages.front().has_chunk() &&
              merged.messages.front().chunk().text() == "one\ntwo\nthree",
          "the hybrid stream sends its one merged chunk, then the summary");
  require(merged.messages.back().summary().documents_size() == 1 &&
              merged.messages.back().summary().documents(0).content().doc().texts_size() == 3,
          "include_converted_doc puts the parsed document on the summary");

  const StreamedChunks unset = read_stream_chunks(server, {});
  require(unset.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              unset.messages.empty(),
          "a request naming no chunker is refused before anything streams");
  pipestream::parse::v1::StreamChunksRequest without_budget;
  *without_budget.mutable_hybrid()->add_sources() = unary.request().sources(0);
  const StreamedChunks refused = read_stream_chunks(server, without_budget);
  require(refused.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              refused.status.error_message().contains("max_tokens") && refused.messages.empty(),
          "a hybrid request without a budget is refused with no messages: " +
              refused.status.error_message());
}

// A reader that walks away mid-stream ends the call, and the in-flight
// charge the stream held for its unwritten messages comes back. The source
// is a few megabytes of in-process storage XHTML, so with BDP probing off
// the client's flow-control window fills long before the last chunk and
// the cancel lands while the server still has writes outstanding.
void verify_stream_chunks_returns_its_charge_when_the_reader_cancels() {
  const auto inflight = std::make_shared<grparse::InflightBytes>(256ULL << 20U);
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(recognizer, {2, 3, 2, 3, 2, 2, 2},
                                   [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
                                     return std::make_shared<FakeSource>();
                                   });
  grparse::DocumentParserService parser_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}),
      grparse::CallExecutor::Options{}, grparse::RepairOptions{}, {}, {}, inflight);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "cancel test server failed to start");
  grpc::ChannelArguments arguments;
  arguments.SetInt(GRPC_ARG_HTTP2_BDP_PROBE, 0);
  arguments.SetMaxReceiveMessageSize(64 << 20);
  auto client = pipestream::parse::v1::ParseService::NewStub(grpc::CreateCustomChannel(
      "127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials(), arguments));

  std::string body = "<h1>Handbook</h1>";
  const std::string paragraph = "<p>" + std::string(4000, 'x') + "</p>";
  for (int index = 0; index < 400; ++index) body += paragraph;
  pipestream::parse::v1::StreamChunksRequest request;
  auto* source = request.mutable_hierarchical()->add_sources()->mutable_file();
  source->set_filename("handbook.confluence");
  source->set_base64_string(grparse::encode_base64(body.data(), body.size()));

  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 20s);
    auto reader = client->StreamChunks(&context, request);
    pipestream::parse::v1::StreamChunksResponse first;
    if (!reader->Read(&first)) {
      const grpc::Status failed = reader->Finish();
      require(false, "the stream starts with a chunk: " + failed.error_message());
    }
    require(first.has_chunk(), "the stream starts with a chunk");
    require(inflight->in_use() > 0,
            "the stream holds its charge while messages wait to be written");
    context.TryCancel();
    pipestream::parse::v1::StreamChunksResponse rest;
    int drained = 0;
    while (reader->Read(&rest)) ++drained;
    require(drained < 400, "the cancel landed before the stream was written out");
    require(reader->Finish().error_code() == grpc::StatusCode::CANCELLED,
            "a cancelled reader sees CANCELLED");
  }
  for (int attempt = 0; attempt < 200 && inflight->in_use() != 0; ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  require(inflight->in_use() == 0, "the cancelled stream returns its whole charge");

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto reader = client->StreamChunks(&context, request);
  pipestream::parse::v1::StreamChunksResponse message;
  int chunks = 0;
  bool summary = false;
  while (reader->Read(&message)) {
    if (message.has_chunk()) ++chunks;
    summary = summary || message.has_summary();
  }
  const grpc::Status status = reader->Finish();
  require(status.ok() && summary && chunks >= 400,
          "the server still streams a full call after a cancelled one: " +
              status.error_message());
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
  require(inflight->in_use() == 0, "a finished stream returns its charge");
}

namespace {

// These RPC tests exercise orchestration, not model quality. Native model
// acceptance is a separate gate against the packaged artifacts.
class RecordingEmbedder final : public grparse::EmbeddingEngine {
 public:
  grparse::EmbeddingModelIdentity identity() const override {
    return {"sentence-transformers/all-MiniLM-L6-v2",
            "826711e54e001c83835913827a843d8dd0a1def9", "cpu", "attention-mask-mean",
            384, 256, true};
  }
  std::size_t max_batch_size() const override { return 2; }
  grpc::Status embed(const std::vector<std::string>& texts,
                     const grparse::EmbeddingCancelled& cancelled,
                     grparse::EmbeddingBatchResult* result) override {
    const auto call = calls.fetch_add(1) + 1;
    if (wait_for_cancel.load()) {
      while (!cancelled()) std::this_thread::sleep_for(5ms);
      cancelled_seen.store(true);
      return {grpc::StatusCode::CANCELLED, "embedding cancelled"};
    }
    if (fail_on_call.load() == call) return {grpc::StatusCode::INTERNAL, "inference failed"};
    require(texts.size() <= max_batch_size(), "RPC exceeded engine batch bound");
    result->model = identity();
    for (const auto& text : texts) {
      require(!text.empty(), "test source has nonempty embedding input");
      std::vector<float> vector(384, 0.0f);
      vector[0] = 1.0f;
      result->vectors.push_back(std::move(vector));
    }
    return grpc::Status::OK;
  }
  std::atomic<int> calls{0};
  std::atomic<int> fail_on_call{0};
  std::atomic<bool> wait_for_cancel{false};
  std::atomic<bool> cancelled_seen{false};
};

}  // namespace

void verify_chunk_embeddings_rpc() {
  namespace parsev1 = pipestream::parse::v1;
  auto engine = std::make_shared<RecordingEmbedder>();
  TestServer server(0ms, false, engine);
  auto client = server.unary_stub();
  parsev1::ChunkHierarchicalSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("image.png");
  source->set_base64_string("bWVtb3J5");
  parsev1::ChunkHierarchicalSourceResponse baseline;
  grpc::ClientContext baseline_context;
  require(client->ChunkHierarchicalSource(&baseline_context, request, &baseline).ok(),
          "baseline chunk RPC failed");
  require(engine->calls.load() == 0, "configured engine must stay idle without opt-in");

  request.mutable_request()->mutable_embedding_options()->set_enabled(true);
  parsev1::ChunkHierarchicalSourceResponse embedded;
  grpc::ClientContext context;
  require(client->ChunkHierarchicalSource(&context, request, &embedded).ok(),
          "embedding hierarchical RPC failed");
  require(engine->calls.load() == 2, "three chunks must respect engine batch size two");
  require(embedded.response().chunks_size() == baseline.response().chunks_size(),
          "embedding changed chunk boundaries");
  for (int i = 0; i < embedded.response().chunks_size(); ++i) {
    auto value = embedded.response().chunks(i);
    require(value.embedding().values_size() == 384 &&
                value.embedding().embedded_text() == value.text() &&
                value.embedding().model().revision() == engine->identity().revision,
            "embedding vectors, exact input and artifact provenance must ride out");
    value.clear_embedding();
    require(same_message(value, baseline.response().chunks(i)),
            "embedding must preserve every preexisting chunk field");
  }
  parsev1::ChunkHybridSourceRequest hybrid;
  *hybrid.mutable_request()->mutable_sources() = request.request().sources();
  hybrid.mutable_request()->mutable_chunking_options()->set_max_tokens(8);
  hybrid.mutable_request()->mutable_embedding_options()->set_enabled(true);
  parsev1::ChunkHybridSourceResponse hybrid_response;
  grpc::ClientContext hybrid_context;
  require(client->ChunkHybridSource(&hybrid_context, hybrid, &hybrid_response).ok(),
          "embedding hybrid RPC failed");
  require(hybrid_response.response().chunks_size() == 1 &&
              hybrid_response.response().chunks(0).embedding().embedded_text() == "one\ntwo\nthree",
          "hybrid must embed the final merged chunk");

  const int parses = server.recognizer_calls();
  request.mutable_request()->mutable_embedding_options()->set_batch_size(3);
  grpc::ClientContext invalid_context;
  parsev1::ChunkHierarchicalSourceResponse invalid;
  require(client->ChunkHierarchicalSource(&invalid_context, request, &invalid).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT && server.recognizer_calls() == parses,
          "invalid embedding options must fail before parsing");
  request.mutable_request()->mutable_embedding_options()->clear_batch_size();
  hybrid.mutable_request()->mutable_embedding_options()->set_model_id("unknown-model");
  grpc::ClientContext invalid_hybrid_context;
  require(client->ChunkHybridSource(&invalid_hybrid_context, hybrid, &hybrid_response).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT && server.recognizer_calls() == parses,
          "hybrid embedding validation must also precede parsing");

  engine->fail_on_call.store(engine->calls.load() + 2);
  grpc::ClientContext failure_context;
  parsev1::ChunkHierarchicalSourceResponse failure;
  require(client->ChunkHierarchicalSource(&failure_context, request, &failure).error_code() ==
              grpc::StatusCode::INTERNAL,
          "a failed second embedding batch must fail the whole RPC");
  require(failure.response().chunks().empty(), "a failed RPC must not return a successful prefix");

  grpc::ClientContext info_context;
  parsev1::GetServiceInfoResponse info;
  require(client->GetServiceInfo(&info_context, {}, &info).ok() &&
              info.embeddings().available() && info.embeddings().max_batch_size() == 2 &&
              info.embeddings().model().dimensions() == 384,
          "capabilities must report the loaded engine and its effective batch bound");

  engine->wait_for_cancel.store(true);
  grpc::ClientContext deadline_context;
  deadline_context.set_deadline(std::chrono::system_clock::now() + 1s);
  parsev1::ChunkHierarchicalSourceResponse deadline_response;
  require(client->ChunkHierarchicalSource(&deadline_context, request, &deadline_response).error_code() ==
              grpc::StatusCode::DEADLINE_EXCEEDED,
          "deadline must cancel an in-flight embedding RPC");
  for (int i = 0; i < 200 && !engine->cancelled_seen.load(); ++i) std::this_thread::sleep_for(5ms);
  require(engine->cancelled_seen.load(), "embedding engine did not observe RPC cancellation");
}

void verify_disabled_embeddings_on_every_chunk_rpc(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  auto client = server->unary_stub();
  const int parses = server->recognizer_calls();
  parsev1::ChunkHierarchicalSourceRequest request;
  request.mutable_request()->mutable_embedding_options()->set_enabled(true);
  grpc::ClientContext context;
  parsev1::ChunkHierarchicalSourceResponse response;
  require(client->ChunkHierarchicalSource(&context, request, &response).error_code() ==
              grpc::StatusCode::FAILED_PRECONDITION && server->recognizer_calls() == parses,
          "disabled embedding request must fail before source parsing");
  parsev1::ChunkHybridSourceRequest hybrid;
  hybrid.mutable_request()->mutable_chunking_options()->set_max_tokens(8);
  hybrid.mutable_request()->mutable_embedding_options()->set_enabled(true);
  grpc::ClientContext hybrid_context;
  parsev1::ChunkHybridSourceResponse hybrid_response;
  require(client->ChunkHybridSource(&hybrid_context, hybrid, &hybrid_response).error_code() ==
              grpc::StatusCode::FAILED_PRECONDITION,
          "hybrid must also refuse embeddings when disabled");
  grpc::ClientContext info_context;
  parsev1::GetServiceInfoResponse info;
  require(client->GetServiceInfo(&info_context, {}, &info).ok() && !info.has_embeddings(),
          "disabled service info must retain its old wire output");

  // The async and watch variants refuse the same request at submission,
  // before a task is registered.
  parsev1::ChunkHierarchicalSourceAsyncRequest async_request;
  *async_request.mutable_request() = request.request();
  parsev1::ChunkHierarchicalSourceAsyncResponse async_response;
  grpc::ClientContext async_context;
  require(client->ChunkHierarchicalSourceAsync(&async_context, async_request, &async_response).error_code() ==
              grpc::StatusCode::FAILED_PRECONDITION, "async hierarchical refuses disabled embeddings");
  parsev1::ChunkHybridSourceAsyncRequest async_hybrid;
  *async_hybrid.mutable_request() = hybrid.request();
  parsev1::ChunkHybridSourceAsyncResponse async_hybrid_response;
  grpc::ClientContext async_hybrid_context;
  require(client->ChunkHybridSourceAsync(&async_hybrid_context, async_hybrid, &async_hybrid_response).error_code() ==
              grpc::StatusCode::FAILED_PRECONDITION, "async hybrid refuses disabled embeddings");
  parsev1::WatchChunkHierarchicalSourceRequest watch_request;
  *watch_request.mutable_request() = request.request();
  grpc::ClientContext watch_context;
  auto watch = client->WatchChunkHierarchicalSource(&watch_context, watch_request);
  parsev1::WatchChunkHierarchicalSourceResponse watch_response;
  require(!watch->Read(&watch_response) && watch->Finish().error_code() == grpc::StatusCode::FAILED_PRECONDITION,
          "watch hierarchical refuses disabled embeddings");
  parsev1::WatchChunkHybridSourceRequest watch_hybrid;
  *watch_hybrid.mutable_request() = hybrid.request();
  grpc::ClientContext watch_hybrid_context;
  auto hybrid_watch = client->WatchChunkHybridSource(&watch_hybrid_context, watch_hybrid);
  parsev1::WatchChunkHybridSourceResponse watch_hybrid_response;
  require(!hybrid_watch->Read(&watch_hybrid_response) &&
              hybrid_watch->Finish().error_code() == grpc::StatusCode::FAILED_PRECONDITION,
          "watch hybrid refuses disabled embeddings");
  require(server->recognizer_calls() == parses, "no refused task parsed anything");
}

}  // namespace streaming_service_test
