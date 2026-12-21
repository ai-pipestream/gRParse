// A document whose detected InputFormat no collector reads (CALENDAR,
// MEDIAWIKI) is refused NOT_IMPLEMENTED, typed, on both surfaces and before
// any route: ConvertSource at sources[0], StreamProcessDocument at data. The
// server here has no collector configured at all, so a refusal that came
// after routing would name the missing collector instead of the format.
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include <grpcpp/grpcpp.h>
#include <miniz.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "google/rpc/status.pb.h"
#include "grparse/base64.h"
#include "grparse/document_parser_service.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"

namespace {

using namespace std::chrono_literals;
namespace parsev1 = ai::pipestream::parse::v1;
using grparse_test::require;
using grparse_test::require_equal;

constexpr std::string_view kExport =
    "<mediawiki xmlns=\"http://www.mediawiki.org/xml/export-0.11/\" version=\"0.11\">\n"
    "  <page><title>Golden</title><revision><text>== Heading ==</text></revision></page>\n"
    "</mediawiki>\n";

class NoRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override {
    throw std::runtime_error("a refused document reached the CV path");
  }
};

class Server final {
 public:
  Server()
      : scheduler_(recognizer_, {.document_queue_capacity = 2,
                                 .render_queue_capacity = 2,
                                 .inference_queue_capacity = 2,
                                 .assembly_queue_capacity = 2,
                                 .render_workers = 1,
                                 .inference_workers = 1,
                                 .assembly_workers = 1,
                                 .page_window = 2}),
        unary_(scheduler_, endpoints()),
        streaming_(scheduler_, endpoints()) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(&unary_);
    builder.RegisterService(&streaming_);
    server_ = builder.BuildAndStart();
    if (!server_ || port_ == 0) throw std::runtime_error("test server failed to start");
  }

  ~Server() {
    server_->Shutdown(std::chrono::system_clock::now() + 2s);
    server_->Wait();
  }

  grpc::Status convert(const std::string& filename, std::string_view bytes,
                       const parsev1::ConvertDocumentOptions& options = {}) const {
    parsev1::ConvertSourceRequest request;
    auto* file = request.mutable_request()->add_sources()->mutable_file();
    file->set_filename(filename);
    file->set_base64_string(grparse::encode_base64(bytes.data(), bytes.size()));
    *request.mutable_request()->mutable_options() = options;
    request.mutable_request()->mutable_options()->add_to_formats(parsev1::OUTPUT_FORMAT_TEXT);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 20s);
    parsev1::ConvertSourceResponse response;
    return parsev1::ParseService::NewStub(channel())->ConvertSource(&context, request, &response);
  }

  // The stream's status, and how many events it wrote before it.
  std::pair<grpc::Status, int> stream(const std::string& filename, std::string_view bytes) const {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 20s);
    auto stub = parsev1::ParseStreamingService::NewStub(channel());
    auto call = stub->StreamProcessDocument(&context);
    parsev1::DocumentChunk chunk;
    chunk.set_document_id("unparsed");
    chunk.set_filename(filename);
    chunk.set_data(std::string(bytes));
    chunk.set_complete(true);
    call->Write(chunk);
    call->WritesDone();
    int events = 0;
    parsev1::DocumentStreamEvent event;
    while (call->Read(&event)) ++events;
    return {call->Finish(), events};
  }

 private:
  static std::shared_ptr<grparse::CollectorEndpoints> endpoints() {
    return std::make_shared<grparse::CollectorEndpoints>(grparse::CollectorTargets{});
  }

  std::shared_ptr<grpc::Channel> channel() const {
    return grpc::CreateChannel("127.0.0.1:" + std::to_string(port_),
                               grpc::InsecureChannelCredentials());
  }

  NoRecognizer recognizer_;
  grparse::PageScheduler scheduler_;
  grparse::DocumentParserService unary_;
  grparse::DocumentStreamingService streaming_;
  std::unique_ptr<grpc::Server> server_;
  int port_ = 0;
};

std::string gzip(std::string_view payload) {
  size_t size = 0;
  const int flags = static_cast<int>(tdefl_create_comp_flags_from_zip_params(
      MZ_DEFAULT_LEVEL, -MZ_DEFAULT_WINDOW_BITS, MZ_DEFAULT_STRATEGY));
  void* packed = tdefl_compress_mem_to_heap(payload.data(), payload.size(), &size, flags);
  require(packed != nullptr, "miniz compresses the test payload");
  std::string out = std::string("\x1F\x8B\x08\0\0\0\0\0\0\x03", 10) +
                    std::string(static_cast<const char*>(packed), size);
  mz_free(packed);
  const auto crc = static_cast<uint32_t>(mz_crc32(
      MZ_CRC32_INIT, reinterpret_cast<const unsigned char*>(payload.data()), payload.size()));
  for (const uint32_t word : {crc, static_cast<uint32_t>(payload.size())}) {
    for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<char>(word >> shift));
  }
  return out;
}

parsev1::OptionRejection rejection_of(const grpc::Status& status) {
  google::rpc::Status details;
  require(details.ParseFromString(status.error_details()) && details.details_size() == 1,
          "the refusal carries one typed detail: " + status.error_message());
  parsev1::OptionRejection rejection;
  require(details.details(0).UnpackTo(&rejection), "the detail is an OptionRejection");
  return rejection;
}

void require_refused(const grpc::Status& status, std::string_view format,
                     std::string_view option_path, const std::string& what) {
  require_equal(static_cast<int>(status.error_code()),
                static_cast<int>(grpc::StatusCode::INVALID_ARGUMENT),
                what + ": " + status.error_message());
  require(status.error_message().contains(std::string(format) + " has no collector"),
          what + " names the format: " + status.error_message());
  const parsev1::OptionRejection rejection = rejection_of(status);
  require_equal(rejection.option_path(), std::string(option_path), what + ": option_path");
  require_equal(parsev1::OptionRejectionReason_Name(rejection.reason()),
                std::string("OPTION_REJECTION_REASON_NOT_IMPLEMENTED"), what + ": reason");
  require_equal(rejection.rejected_value_raw(), std::string(format), what + ": the format");
}

void verify_convert_source_refuses_mediawiki(const Server& server) {
  constexpr std::string_view kWiki = "INPUT_FORMAT_MEDIAWIKI";
  require_refused(server.convert("Page.wiki", "== Heading ==\n'''bold'''\n"), kWiki,
                  "sources[0]", "a .wiki name");
  require_refused(server.convert("dump.xml", kExport), kWiki, "sources[0]",
                  "an export with no XML declaration, named .xml");
  require_refused(server.convert("", std::string("<?xml version=\"1.0\"?>\n") + std::string(kExport)),
                  kWiki, "sources[0]", "a nameless export");
  require_refused(server.convert("dump.xml.gz", gzip(kExport)), kWiki, "sources[0]",
                  "a gzipped export");
  require_refused(server.convert("page.wikitext.gz", gzip("== Heading ==")), kWiki, "sources[0]",
                  "a gzipped .wikitext file");
  parsev1::ConvertDocumentOptions allowed;
  allowed.add_from_formats(parsev1::INPUT_FORMAT_MEDIAWIKI);
  require_refused(server.convert("page.wiki", "text", allowed), kWiki, "sources[0]",
                  "from_formats naming MEDIAWIKI does not make it parse");
  parsev1::ConvertDocumentOptions markdown_only;
  markdown_only.add_from_formats(parsev1::INPUT_FORMAT_MD);
  require_refused(server.convert("page.wiki", "text", markdown_only), kWiki, "sources[0]",
                  "nor does from_formats leaving it out make it Markdown");
}

void verify_mediawiki_options_are_not_implemented(const Server& server) {
  parsev1::ConvertDocumentOptions options;
  options.mutable_mediawiki_backend_options()->set_reference_mode(
      parsev1::MEDIAWIKI_REFERENCE_MODE_LIST);
  const grpc::Status status = server.convert("notes.md", "# Notes\n", options);
  require_equal(static_cast<int>(status.error_code()),
                static_cast<int>(grpc::StatusCode::INVALID_ARGUMENT), status.error_message());
  const parsev1::OptionRejection rejection = rejection_of(status);
  require(rejection.option_path() == "mediawiki_backend_options" &&
              rejection.reason() == parsev1::OPTION_REJECTION_REASON_NOT_IMPLEMENTED,
          "mediawiki_backend_options is a typed NOT_IMPLEMENTED: " + status.error_message());
  const auto* field =
      parsev1::ConvertDocumentOptions::descriptor()->FindFieldByName("mediawiki_backend_options");
  require(field != nullptr && field->number() == 86 &&
              field->message_type() == parsev1::MediaWikiBackendOptions::descriptor(),
          "mediawiki_backend_options is MediaWikiBackendOptions on field 86");
  require(parsev1::INPUT_FORMAT_MEDIAWIKI == 38, "MEDIAWIKI is InputFormat 38");
}

void verify_the_stream_refuses_before_any_route(const Server& server) {
  const auto [wiki, wiki_events] = server.stream("page.wiki", "== Heading ==\n");
  require_refused(wiki, "INPUT_FORMAT_MEDIAWIKI", "data", "a streamed .wiki name");
  require_equal(wiki_events, 0, "a refused stream writes no event");
  const auto [dump, dump_events] = server.stream("dump.xml.gz", gzip(kExport));
  require_refused(dump, "INPUT_FORMAT_MEDIAWIKI", "data", "a streamed gzipped export");
  require_equal(dump_events, 0, "a refused stream writes no event");
  const auto [calendar, calendar_events] =
      server.stream("invite.ics", "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nEND:VCALENDAR\r\n");
  require_refused(calendar, "INPUT_FORMAT_CALENDAR", "data", "a streamed calendar");
  require_equal(calendar_events, 0, "a refused stream writes no event");
}

}  // namespace

int main() {
  const Server server;
  return grparse_test::run_test_main("unparsed-input-test", "ok", {
      [&] { verify_convert_source_refuses_mediawiki(server); },
      [&] { verify_mediawiki_options_are_not_implemented(server); },
      [&] { verify_the_stream_refuses_before_any_route(server); },
  });
}
