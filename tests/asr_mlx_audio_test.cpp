// Proves MLX Audio ASR parity (#321): descriptor parity for AsrEngineKind
// (MLX_AUDIO = 6) and AsrModelType (30..48), InlineAsrMlxAudioOptions wire
// round-trip, real loopback gRPC forwarding to TranscribeOptions.mlx_audio
// (tag 22) without coercing known presets into model_type_raw, UNIMPLEMENTED
// propagation, and unknown preset fallback to model_type_raw.

#include <memory>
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

class RecordingAsrService final : public asrv1::AsrService::Service {
 public:
  asrv1::TranscribeOptions last_options;
  grpc::Status return_status = grpc::Status::OK;

  grpc::Status Transcribe(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<asrv1::TranscribeResponse, asrv1::TranscribeRequest>* stream)
      override {
    asrv1::TranscribeRequest request;
    while (stream->Read(&request)) {
      if (request.has_options()) last_options = request.options();
    }
    if (!return_status.ok()) return return_status;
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

void compare_enums(const google::protobuf::EnumDescriptor* parse_enum,
                   const google::protobuf::EnumDescriptor* asr_enum) {
  require(parse_enum->value_count() == asr_enum->value_count(),
          "enum value count matches between parse and asr contracts");
  for (int i = 0; i < parse_enum->value_count(); ++i) {
    const auto* val = parse_enum->value(i);
    const auto* peer = asr_enum->FindValueByName(val->name());
    require(peer != nullptr && peer->number() == val->number(),
            "enum member matches name and number: " + std::string(val->name()));
  }
}

void verify_descriptor_parity_and_round_trip() {
  compare_enums(parsev1::AsrEngineKind_descriptor(), asrv1::AsrEngineKind_descriptor());
  compare_enums(parsev1::AsrModelType_descriptor(), asrv1::AsrModelType_descriptor());
  require(parsev1::AsrEngineKind_descriptor()->FindValueByName("ASR_ENGINE_KIND_MLX_AUDIO")->number() == 6,
          "ASR_ENGINE_KIND_MLX_AUDIO sits at 6");
  require(parsev1::AsrModelType_descriptor()->FindValueByName("ASR_MODEL_TYPE_PARAKEET_CTC_1_1B_TRANSFORMERS")->number() == 48,
          "AsrModelType spans through tag 48");

  const auto* parse_field = parsev1::AsrPipelineOptions::descriptor()->FindFieldByNumber(20);
  require(parse_field != nullptr && parse_field->name() == "mlx_audio",
          "AsrPipelineOptions.mlx_audio sits at tag 20");
  const auto* asr_field = asrv1::TranscribeOptions::descriptor()->FindFieldByNumber(22);
  require(asr_field != nullptr && asr_field->name() == "mlx_audio",
          "TranscribeOptions.mlx_audio sits at tag 22");

  parsev1::AsrPipelineOptions original;
  original.set_engine(parsev1::ASR_ENGINE_KIND_MLX_AUDIO);
  original.set_model_type(parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_5_0_2B_MLX_AUDIO);
  auto* cfg = original.mutable_mlx_audio();
  cfg->set_language("de");
  cfg->set_max_new_tokens(1024);
  cfg->set_prompt("Transcribe carefully");
  cfg->set_revision("main");
  cfg->add_supported_devices("mps");
  cfg->add_supported_devices("cpu");
  cfg->set_task(parsev1::ASR_TASK_TRANSLATE);
  cfg->set_task_raw("translate");
  cfg->set_transformers_fallback(true);
  cfg->set_trust_remote_code(true);

  std::string bytes;
  require(original.SerializeToString(&bytes), "AsrPipelineOptions serializes");
  parsev1::AsrPipelineOptions decoded;
  require(decoded.ParseFromString(bytes), "AsrPipelineOptions parses");
  require(decoded.engine() == parsev1::ASR_ENGINE_KIND_MLX_AUDIO &&
              decoded.model_type() == parsev1::ASR_MODEL_TYPE_GRANITE_SPEECH_5_0_2B_MLX_AUDIO &&
              decoded.model_type_raw().empty() && decoded.has_mlx_audio() &&
              decoded.mlx_audio().language() == "de" &&
              decoded.mlx_audio().max_new_tokens() == 1024 &&
              decoded.mlx_audio().prompt() == "Transcribe carefully" &&
              decoded.mlx_audio().revision() == "main" &&
              decoded.mlx_audio().supported_devices_size() == 2 &&
              decoded.mlx_audio().supported_devices(0) == "mps" &&
              decoded.mlx_audio().task() == parsev1::ASR_TASK_TRANSLATE &&
              decoded.mlx_audio().task_raw() == "translate" &&
              decoded.mlx_audio().has_transformers_fallback() &&
              decoded.mlx_audio().transformers_fallback() &&
              decoded.mlx_audio().has_trust_remote_code() &&
              decoded.mlx_audio().trust_remote_code(),
          "MLX Audio engine, model id, and all 9 InlineAsrMlxAudioOptions fields round-trip");
}

void verify_loopback_forwarding_and_unimplemented() {
  RecordingAsrService service;
  service.return_status = grpc::Status(
      grpc::StatusCode::UNIMPLEMENTED,
      "TranscribeOptions.engine=MLX_AUDIO is not served by this build");
  ServerFixture server(&service);

  parsev1::AsrPipelineOptions opts;
  opts.set_engine(parsev1::ASR_ENGINE_KIND_MLX_AUDIO);
  opts.set_model_type(parsev1::ASR_MODEL_TYPE_WHISPER_TINY_MLX_AUDIO);
  auto* cfg = opts.mutable_mlx_audio();
  cfg->set_language("en");
  cfg->set_max_new_tokens(1024);
  cfg->set_prompt("hints");
  cfg->set_revision("rev-sha");
  cfg->add_supported_devices("mps");
  cfg->set_task(parsev1::ASR_TASK_TRANSCRIBE);
  cfg->set_task_raw("transcribe");
  cfg->set_transformers_fallback(false);
  cfg->set_trust_remote_code(true);

  const auto outcome = grparse::collect_asr_document(
      server.channel(), "small", "clip.wav", std::string(128U, 'x'), opts);
  require(!outcome.success && outcome.code == grpc::StatusCode::UNIMPLEMENTED,
          "peer UNIMPLEMENTED surfaces cleanly on CollectorOutcome");
  require(service.last_options.model().empty() &&
              service.last_options.engine() == asrv1::ASR_ENGINE_KIND_MLX_AUDIO &&
              service.last_options.model_type() == asrv1::ASR_MODEL_TYPE_WHISPER_TINY_MLX_AUDIO &&
              service.last_options.model_type_raw().empty() &&
              service.last_options.has_mlx_audio() &&
              service.last_options.mlx_audio().language() == "en" &&
              service.last_options.mlx_audio().max_new_tokens() == 1024 &&
              service.last_options.mlx_audio().prompt() == "hints" &&
              service.last_options.mlx_audio().revision() == "rev-sha" &&
              service.last_options.mlx_audio().supported_devices_size() == 1 &&
              service.last_options.mlx_audio().task() == asrv1::TASK_TRANSCRIBE &&
              service.last_options.mlx_audio().task_raw() == "transcribe" &&
              service.last_options.mlx_audio().has_transformers_fallback() &&
              !service.last_options.mlx_audio().transformers_fallback() &&
              service.last_options.mlx_audio().trust_remote_code(),
          "MLX Audio engine, model id, and inline options reach TranscribeOptions without coercion");

  // Unknown preset name keeps model_type unset and forwards model_type_raw.
  service.last_options.Clear();
  parsev1::AsrPipelineOptions unknown;
  unknown.set_model_type_raw("custom_future_asr");
  const auto raw_outcome = grparse::collect_asr_document(
      server.channel(), "small", "clip.wav", std::string(128U, 'x'), unknown);
  require(!raw_outcome.success && raw_outcome.code == grpc::StatusCode::UNIMPLEMENTED,
          "unknown model_type_raw UNIMPLEMENTED propagates");
  require(!service.last_options.has_model_type() &&
              service.last_options.model_type_raw() == "custom_future_asr",
          "unknown preset leaves model_type unset and forwards model_type_raw verbatim");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("asr-mlx-audio-test", "ok", {
      verify_descriptor_parity_and_round_trip,
      verify_loopback_forwarding_and_unimplemented,
  });
}
