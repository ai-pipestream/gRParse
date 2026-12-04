// Proves AsrPipelineOptions.keep_media (#392): descriptor tags, wire
// round-trip with presence, real loopback gRPC forwarding to TranscribeOptions,
// and typed skips for unimplemented slide media conversion, VideoPipelineOptions,
// and ParseEmailOptions.

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

#include <google/protobuf/descriptor.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/asr/v1/asr_service.grpc.pb.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "grparse/document_collectors.h"
#include "support/check.h"

namespace asrv1 = ai::pipestream::asr::v1;
namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using grparse_test::require;

docv1::Document canned_document() {
  docv1::Document document;
  document.set_schema_name("docling_document_v2");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  auto* base = document.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_text("spoken transcript");
  base->add_source()->mutable_collector()->set_collector("asr");
  document.mutable_body()->add_children()->set_ref("#/texts/0");
  return document;
}

class FakeAsrService final : public asrv1::AsrService::Service {
 public:
  asrv1::TranscribeOptions last_options;

  grpc::Status Transcribe(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<asrv1::TranscribeResponse, asrv1::TranscribeRequest>* stream)
      override {
    asrv1::TranscribeRequest request;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        last_options = request.options();
      } else {
        bytes += request.chunk().data();
      }
    }
    if (last_options.model().empty() || !last_options.emit_document() || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake asr expects model, emit_document, and media bytes");
    }
    asrv1::TranscribeResponse event;
    *event.mutable_document() = canned_document();
    stream->Write(event);
    event.Clear();
    event.mutable_complete()->set_language("en");
    stream->Write(event);
    return grpc::Status::OK;
  }
};

class ServerFixture {
 public:
  explicit ServerFixture(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) {
      throw std::runtime_error("fake asr server failed to start");
    }
  }
  ~ServerFixture() {
    if (server_ != nullptr) server_->Shutdown();
  }

  std::shared_ptr<grpc::Channel> channel() const {
    return grpc::CreateChannel("127.0.0.1:" + std::to_string(port_),
                               grpc::InsecureChannelCredentials());
  }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

void verify_proto_wire_round_trip() {
  const auto* asr_field = parsev1::AsrPipelineOptions::descriptor()->FindFieldByNumber(19);
  require(asr_field != nullptr && asr_field->name() == "keep_media",
          "AsrPipelineOptions.keep_media sits at tag 19");
  const auto* transcribe_field = asrv1::TranscribeOptions::descriptor()->FindFieldByNumber(21);
  require(transcribe_field != nullptr && transcribe_field->name() == "keep_media",
          "TranscribeOptions.keep_media sits at tag 21");

  parsev1::AsrPipelineOptions unset;
  std::string bytes;
  require(unset.SerializeToString(&bytes), "unset AsrPipelineOptions serializes");
  parsev1::AsrPipelineOptions decoded_unset;
  require(decoded_unset.ParseFromString(bytes), "unset AsrPipelineOptions parses");
  require(!decoded_unset.has_keep_media() && !decoded_unset.keep_media(),
          "unset keep_media stays unset with false default");

  for (const bool flag : {true, false}) {
    parsev1::AsrPipelineOptions opts;
    opts.set_keep_media(flag);
    require(opts.SerializeToString(&bytes), "AsrPipelineOptions serializes");
    parsev1::AsrPipelineOptions decoded;
    require(decoded.ParseFromString(bytes), "AsrPipelineOptions parses");
    require(decoded.has_keep_media() && decoded.keep_media() == flag,
            "keep_media presence and value round-trip over protobuf");
  }
}

void verify_loopback_forwarding() {
  FakeAsrService service;
  ServerFixture server(&service);

  {
    const auto outcome = grparse::collect_asr_document(server.channel(), "small", "clip.wav",
                                                       std::string(256U, 'x'));
    require(outcome.success, "unset asr call succeeds: " + outcome.error);
    require(!service.last_options.has_keep_media(),
            "unset AsrPipelineOptions leaves TranscribeOptions.keep_media unset");
  }
  {
    parsev1::AsrPipelineOptions opts;
    opts.set_keep_media(true);
    const auto outcome = grparse::collect_asr_document(server.channel(), "small", "clip.wav",
                                                       std::string(256U, 'x'), opts);
    require(outcome.success, "keep_media=true asr call succeeds: " + outcome.error);
    require(service.last_options.has_keep_media() && service.last_options.keep_media(),
            "keep_media=true forwards to TranscribeOptions");
  }
  {
    parsev1::AsrPipelineOptions opts;
    opts.set_keep_media(false);
    const auto outcome = grparse::collect_asr_document(server.channel(), "small", "clip.wav",
                                                       std::string(256U, 'x'), opts);
    require(outcome.success, "keep_media=false asr call succeeds: " + outcome.error);
    require(service.last_options.has_keep_media() && !service.last_options.keep_media(),
            "keep_media=false preserves explicit false on TranscribeOptions");
  }
}

void verify_typed_skips() {
  const auto* opts_desc = parsev1::ConvertDocumentOptions::descriptor();
  const auto* file_desc = opts_desc->file();
  require(file_desc->FindMessageTypeByName("VideoPipelineOptions") == nullptr,
          "typed skip: video uses AsrPipelineOptions, no separate VideoPipelineOptions");
  require(opts_desc->FindFieldByName("do_media_conversion") == nullptr &&
              opts_desc->FindFieldByName("media_asr_options") == nullptr,
          "typed skip: slide media conversion options absent without slide media pipeline");
  require(file_desc->FindMessageTypeByName("ParseEmailOptions") == nullptr,
          "typed skip: ParseEmailOptions deferred while calendar parsing is unimplemented");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("asr-keep-media-test", "ok", {
      verify_proto_wire_round_trip,
      verify_loopback_forwarding,
      verify_typed_skips,
  });
}
