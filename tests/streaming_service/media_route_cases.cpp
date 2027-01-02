// Unnamed media uploads, routed by their bytes on both surfaces.

#include "cases.h"
#include "common.h"

#include <chrono>
#include <string>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "grparse/base64.h"
#include "support/check.h"
#include "support/ebml.h"

namespace streaming_service_test {
namespace {

// No collector is configured, so the missing target names the route taken.
void require_asr_route(const grpc::Status& status, const std::string& what) {
  require(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
              status.error_message().contains("GRPARSE_ASR_TARGET"),
          what + " reaches the asr collector: " + status.error_message());
}

}  // namespace

void verify_unnamed_ebml_uploads_route_to_asr(TestServer* server) {
  namespace parsev1 = pipestream::parse::v1;
  using namespace grparse_test;
  const std::string padded = ebml::header(
      ebml::element(ebml::kVoid, "zz", 8) +
      ebml::element(ebml::kDocType, std::string("webm\0\0\0\0", 8), 8), 8);
  auto unary = server->unary_stub();
  auto streaming = server->stub();
  for (const std::string& bytes : {ebml::muxed("matroska"), ebml::muxed("webm"), padded}) {
    auto request = unary_request();
    auto* file = request.mutable_request()->mutable_sources(0)->mutable_file();
    file->set_filename("upload");
    file->set_base64_string(grparse::encode_base64(bytes.data(), bytes.size()));
    request.mutable_request()->mutable_options()->add_from_formats(parsev1::INPUT_FORMAT_VIDEO);
    grpc::ClientContext unary_context;
    unary_context.set_deadline(std::chrono::system_clock::now() + 10s);
    parsev1::ConvertSourceResponse response;
    require_asr_route(unary->ConvertSource(&unary_context, request, &response),
                      "ConvertSource");

    for (const char* declared : {"", "application/octet-stream"}) {
      grpc::ClientContext context;
      context.set_deadline(std::chrono::system_clock::now() + 10s);
      auto stream = streaming->StreamProcessDocument(&context);
      auto source = chunk(true);
      source.set_filename("upload");
      source.set_content_type(declared);
      source.set_data(bytes);
      require(stream->Write(source), "client could not write source chunk");
      stream->WritesDone();
      parsev1::DocumentStreamEvent ignored;
      while (stream->Read(&ignored)) {
      }
      require_asr_route(stream->Finish(),
                        std::string("StreamProcessDocument declared '") + declared + "'");
    }
  }
}

}  // namespace streaming_service_test
