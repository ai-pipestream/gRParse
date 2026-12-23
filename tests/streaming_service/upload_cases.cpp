// The upload: its digests, chunk by chunk, and its declared size.

#include "cases.h"
#include "common.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "../../src/parse_support.h"
#include "../../src/targets/sha256.h"
#include "support/check.h"
#include "support/fake_pdf_backend.h"

namespace streaming_service_test {

// The digests the reactor feeds chunk by chunk equal the whole-upload
// functions they replace, however the upload is cut: no chunk, one, two,
// and a thousand of mixed sizes crossing the SHA-256 block boundary every
// which way.
void verify_incremental_digests_match_the_whole_upload() {
  std::string upload;
  for (int index = 0; index < 300'000; ++index) {
    upload.push_back(static_cast<char>((index * 131 + index / 7) & 0xff));
  }
  const auto check = [](const std::vector<std::string_view>& pieces, const std::string& label) {
    std::string whole;
    grparse::ContentHash fnv;
    grparse::targets::Sha256 sha;
    for (const auto piece : pieces) {
      whole.append(piece);
      fnv.update(piece);
      sha.update(piece);
    }
    require(fnv.value() == grparse::content_hash(whole),
            label + ": the incremental FNV-1a equals content_hash");
    require(sha.hex_digest() == grparse::targets::sha256_hex(whole),
            label + ": the incremental SHA-256 equals sha256_hex");
  };
  const std::string_view view(upload);
  check({}, "no chunk");
  check({view.substr(0, 1)}, "one one-byte chunk");
  check({view}, "one chunk");
  check({view.substr(0, 63), view.substr(63, 1000)}, "two chunks");
  std::vector<std::string_view> mixed;
  size_t offset = 0;
  for (size_t index = 0; index < 1000; ++index) {
    // 0, 1, 63, 64, 65 and longer pieces, so pieces end inside, on, and
    // past a block, and an empty piece lands mid-stream.
    static constexpr std::array<size_t, 8> kSizes{0, 1, 63, 64, 65, 127, 200, 500};
    const size_t size = std::min(kSizes[index % kSizes.size()] + index % 3, view.size() - offset);
    mixed.push_back(view.substr(offset, size));
    offset += size;
  }
  require(offset > 64 * 1000, "the thousand chunks cover many blocks");
  check(mixed, "a thousand mixed chunks");
  require(grparse::targets::Sha256().hex_digest() == grparse::targets::sha256_hex(""),
          "an unfed context digests the empty string");
}

namespace {

// Reads any raster, the fake backend's blank white pages included.
class ConstantRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override {
    return {100, 200, {{"recognized", {{1, 2}, {20, 2}, {20, 12}, {1, 12}}, 0.9F}}};
  }
};

}  // namespace

// A PDF streamed in chunks is hashed as it lands: the source factory gets
// the upload's SHA-256 (so no source reads the bytes again), the backend
// sees the one upload addressed by it, and the origin's binary_hash is the
// whole upload's FNV-1a. The unary CV leg hands its source the digest the
// same way, computed once per request.
void verify_stream_hands_the_chunk_digest_to_the_source() {
  grparse_test::ScopedPdfBackend pdf_backend;
  auto& backend = pdf_backend.backend();
  const std::string streamed = "%PDF-1.7\n" + std::string(5000, 's') + "\n%%EOF streamed";
  const std::string unary = "%PDF-1.7\n" + std::string(3000, 'u') + "\n%%EOF unary";
  backend.add_document(streamed, {grparse_test::text_page({"Streamed"})});
  backend.add_document(unary, {grparse_test::text_page({"Unary"})});
  ConstantRecognizer recognizer;
  std::mutex seen_mutex;
  std::vector<std::string> seen;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [&seen_mutex, &seen](std::shared_ptr<const std::string> bytes, bool pdf, double render_dpi,
                           const std::string& precomputed_sha256) {
        {
          std::lock_guard<std::mutex> lock(seen_mutex);
          seen.push_back(precomputed_sha256);
        }
        return grparse::open_in_memory_document(std::move(bytes), pdf, render_dpi,
                                                grparse::SourceOpening::kOnFirstUse,
                                                precomputed_sha256);
      });
  const auto endpoints = std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{});
  grparse::DocumentParserService parser_service(scheduler, endpoints);
  grparse::DocumentStreamingService streaming_service(scheduler, endpoints);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&parser_service);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "digest test server failed to start");
  const auto channel =
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());

  auto stream_client = pipestream::parse::v1::ParseStreamingService::NewStub(channel);
  std::vector<pipestream::parse::v1::DocumentChunk> chunks;
  for (size_t offset = 0; offset < streamed.size(); offset += 1500) {
    pipestream::parse::v1::DocumentChunk part;
    part.set_document_id("digest-stream");
    part.set_filename("digest.pdf");
    part.set_data(streamed.substr(offset, 1500));
    part.set_complete(offset + 1500 >= streamed.size());
    chunks.push_back(std::move(part));
  }
  require(chunks.size() == 4, "the PDF streams in four chunks");
  const StreamRun run = run_chunks(stream_client.get(), chunks);
  require(run.status.ok(), "digest stream failed: " + run.status.error_message());
  require(!run.events.empty() && run.events.back().has_complete() &&
              run.events.back().complete().origin().binary_hash() ==
                  grparse::content_hash(streamed),
          "the origin's binary_hash is the whole upload's FNV-1a");
  {
    std::lock_guard<std::mutex> lock(seen_mutex);
    require(seen.size() == 1 && seen.front() == grparse::targets::sha256_hex(streamed),
            "the source factory gets the streamed upload's SHA-256, once");
  }
  require(backend.uploads() == 1 &&
              backend.upload_hashes().front() == grparse::targets::sha256_hex(streamed),
          "the backend sees exactly one upload of the streamed PDF, addressed by its digest");

  auto unary_client = pipestream::parse::v1::ParseService::NewStub(channel);
  pipestream::parse::v1::ConvertSourceRequest request;
  auto* source = request.mutable_request()->add_sources()->mutable_file();
  source->set_filename("digest.pdf");
  source->set_base64_string(grparse::encode_base64(unary.data(), unary.size()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 10s);
  pipestream::parse::v1::ConvertSourceResponse response;
  const grpc::Status status = unary_client->ConvertSource(&context, request, &response);
  require(status.ok(), "digest unary parse failed: " + status.error_message());
  {
    std::lock_guard<std::mutex> lock(seen_mutex);
    require(seen.size() == 2 && seen.back() == grparse::targets::sha256_hex(unary),
            "the unary CV leg hands its source the request's SHA-256");
  }
  require(backend.uploads() == 2 &&
              backend.upload_hashes().back() == grparse::targets::sha256_hex(unary),
          "the backend sees exactly one upload of the unary PDF");
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

// DocumentChunk.total_bytes: the declared size is checked against the size
// limit and the in-flight budget before any data is accepted, charged once
// up front, and binding: an upload that runs past it, or completes short of
// it, fails INVALID_ARGUMENT naming the field.
void verify_stream_total_bytes_hint() {
  FakeRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {2, 3, 2, 3, 2, 2, 2},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<FakeSource>();
      });
  constexpr uint64_t kBudget = 4096;
  const auto inflight = std::make_shared<grparse::InflightBytes>(kBudget);
  grparse::DocumentStreamingService streaming_service(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{}),
      grparse::RepairOptions{}, inflight);
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  require(server && port != 0, "total_bytes test server failed to start");
  auto client = pipestream::parse::v1::ParseStreamingService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  const auto declared = [](uint64_t total, std::string data, bool complete) {
    auto value = chunk(complete);
    value.set_total_bytes(total);
    value.set_data(std::move(data));
    return value;
  };
  const auto wait_for_in_use = [&inflight](uint64_t expected) {
    for (int attempt = 0; attempt < 500 && inflight->in_use() != expected; ++attempt) {
      std::this_thread::sleep_for(10ms);
    }
    return inflight->in_use() == expected;
  };
  // A refusal that comes before the data: the client sends the declaring
  // chunk and nothing else, and the server ends the call on it alone.
  const auto refused_on_first_chunk = [&client](const pipestream::parse::v1::DocumentChunk& first) {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    stream->Write(first);
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    return stream->Finish();
  };

  {
    const grpc::Status status =
        refused_on_first_chunk(declared(501ULL * 1024U * 1024U, "", false));
    require(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED &&
                status.error_message().contains("500 MiB") &&
                status.error_message().contains("total_bytes"),
            "a declared size over the streaming limit is refused before any data: " +
                status.error_message());
  }
  {
    const grpc::Status status = refused_on_first_chunk(declared(kBudget + 1, "abc", false));
    require(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED &&
                status.error_message().contains("GRPARSE_MAX_INFLIGHT_BYTES") &&
                status.error_message().contains("total_bytes"),
            "a declared size over the in-flight budget is refused before its data is accepted: " +
                status.error_message());
    require(wait_for_in_use(0), "a refused declaration charges nothing");
  }
  {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    stream->Write(declared(8, std::string(16, 'x'), true));
    stream->WritesDone();
    pipestream::parse::v1::DocumentStreamEvent ignored;
    while (stream->Read(&ignored)) {
    }
    const grpc::Status status = stream->Finish();
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().contains("total_bytes"),
            "an upload past its declared total_bytes fails by name: " + status.error_message());
  }
  {
    const StreamRun run =
        run_chunks(client.get(), {declared(64, std::string(16, 'x'), false),
                                  declared(64, std::string(16, 'y'), true)});
    require(run.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                run.status.error_message().contains("total_bytes"),
            "an upload that completes short of total_bytes fails by name: " +
                run.status.error_message());
  }
  {
    auto later = chunk(true);
    later.set_total_bytes(16);
    const StreamRun run = run_chunks(client.get(), {declared(32, "first-half-bytes", false), later});
    require(run.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                run.status.error_message().contains("total_bytes"),
            "a total_bytes that changes between chunks fails by name: " + run.status.error_message());
  }
  {
    // The whole declared size is charged on the first chunk, before the
    // rest of the data arrives, and returned when the parse is done.
    const std::string payload = "in-memory-source";
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto stream = client->StreamProcessDocument(&context);
    require(stream->Write(declared(payload.size(), payload.substr(0, 4), false)),
            "the declaring chunk goes out");
    require(wait_for_in_use(payload.size()),
            "the declared size is charged once, up front, got " +
                std::to_string(inflight->in_use()));
    auto rest = chunk(true);
    rest.set_data(payload.substr(4));
    require(stream->Write(rest), "the rest of the payload goes out");
    stream->WritesDone();
    std::vector<pipestream::parse::v1::DocumentStreamEvent> events;
    pipestream::parse::v1::DocumentStreamEvent event;
    while (stream->Read(&event)) events.push_back(event);
    const grpc::Status status = stream->Finish();
    require(status.ok(), "an upload matching its total_bytes parses: " + status.error_message());
    require(events.size() == 4 && events.back().has_complete(),
            "three pages and the complete event");
    require(events.back().complete().origin().binary_hash() == grparse::content_hash(payload),
            "the declared upload's origin hash is its bytes' FNV-1a");
  }
  require(wait_for_in_use(0), "every declared charge is returned");
  server->Shutdown(std::chrono::system_clock::now() + 2s);
  server->Wait();
}

}  // namespace streaming_service_test
