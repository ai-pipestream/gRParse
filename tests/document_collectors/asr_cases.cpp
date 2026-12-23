// The asr collector: the model and pipeline options it is sent, its warnings
// and its failures.

#include "cases.h"
#include "common.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/asr/v1/asr_service.grpc.pb.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse.pb.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_collectors.h"
#include "grparse/document_parser_service.h"
#include "../../src/parse_support.h"
#include "support/check.h"

namespace document_collectors_test {

namespace asrv1 = ai::pipestream::asr::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

class FakeAsrService final : public asrv1::AsrService::Service {
 public:
  asrv1::TranscribeOptions last_options;
  // What the decoder met, sent on the trailer as grpc-asr sends it.
  std::vector<asrv1::DecodeWarning> decode_warnings;

  grpc::Status Transcribe(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<asrv1::TranscribeResponse, asrv1::TranscribeRequest>*
          stream) override {
    asrv1::TranscribeRequest request;
    std::string model;
    bool emit_document = false;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        last_options = request.options();
        model = request.options().model();
        emit_document = request.options().emit_document();
      } else {
        bytes += request.chunk().data();
      }
    }
    if ((model.empty() && !last_options.has_model_type()) || !emit_document || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake asr expects model, emit_document, and media bytes");
    }
    asrv1::TranscribeResponse event;
    event.mutable_final_segment()->set_text("typed segment");
    stream->Write(event);
    event.Clear();
    *event.mutable_document() = canned_document("asr");
    stream->Write(event);
    event.Clear();
    event.mutable_complete()->set_language("en");
    for (const asrv1::DecodeWarning& warning : decode_warnings) {
      *event.mutable_complete()->add_decode_warnings() = warning;
    }
    stream->Write(event);
    return grpc::Status::OK;
  }
};

class FailingAsrService final : public asrv1::AsrService::Service {
 public:
  grpc::StatusCode code = grpc::StatusCode::INTERNAL;
  grpc::Status Transcribe(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<asrv1::TranscribeResponse, asrv1::TranscribeRequest>*
          stream) override {
    asrv1::TranscribeRequest request;
    while (stream->Read(&request)) {
    }
    return grpc::Status(code, "decoder blew up");
  }
};

}  // namespace

void verify_asr_forwarded_enum_numbers_match_contract() {
  const auto compare = [](const google::protobuf::EnumDescriptor* parse,
                          const google::protobuf::EnumDescriptor* asr) {
    for (int i = 0; i < parse->value_count(); ++i) {
      const auto* value = parse->value(i);
      const auto* peer = asr->FindValueByName(value->name());
      require(peer != nullptr && peer->number() == value->number(),
              "ASR enum numeric forwarding must match the owning service contract");
    }
  };
  compare(parsev1::AsrModelType_descriptor(), asrv1::AsrModelType_descriptor());
  compare(parsev1::AsrEngineKind_descriptor(), asrv1::AsrEngineKind_descriptor());
  compare(parsev1::AsrModelFamily_descriptor(), asrv1::AsrModelFamily_descriptor());
}

void verify_asr_collects_document() {
  FakeAsrService service;
  ServerFixture server(&service);
  // Large enough to prove multi-chunk uploads reassemble.
  const auto outcome =
      grparse::collect_asr_document(server.channel(), "small", "clip.wav",
                                    std::string(600U * 1024U, 'x'));
  require(outcome.success, "asr collection succeeds: " + outcome.error);
  require(outcome.document.texts_size() == 1 &&
              outcome.document.texts(0).text().base().text() == "from asr",
          "the collector's own Document arrives unchanged");
  require(outcome.warnings.empty(), "asr has no trailer warnings to surface");
}

// grpc-asr ends a transcript OK when the decoder skipped over errors or
// decoded less audio than the media says it holds, and says so only on its
// trailer. Each finding has to reach the document as a typed warning, or a
// transcript of two thirds of a recording reads as a whole one.
void verify_asr_surfaces_decode_warnings() {
  FakeAsrService service;
  asrv1::DecodeWarning errors;
  errors.set_code(asrv1::DECODE_WARNING_CODE_DECODER_ERRORS);
  errors.set_message("[mp3 @ 0x1] Header missing");
  errors.set_error_count(3);
  service.decode_warnings.push_back(errors);
  asrv1::DecodeWarning cut;
  cut.set_code(asrv1::DECODE_WARNING_CODE_SHORTER_THAN_DECLARED);
  cut.set_message("decoded 41.000 s of 60.000 s");
  cut.set_declared_duration_ms(60000);
  cut.set_decoded_duration_ms(41000);
  service.decode_warnings.push_back(cut);
  asrv1::DecodeWarning unknown;
  unknown.set_code(static_cast<asrv1::DecodeWarningCode>(99));
  unknown.set_message("a finding this build does not know");
  service.decode_warnings.push_back(unknown);
  ServerFixture server(&service);
  const auto outcome = grparse::collect_asr_document(server.channel(), "small", "clip.mp3",
                                                     std::string(1024U, 'x'));
  require(outcome.success, "a transcript with decode warnings still succeeds: " + outcome.error);
  std::string seen;
  for (const grparse::Warning& warning : outcome.warnings) seen += "[" + warning.message + "]";
  require(outcome.warnings.size() == 3, "each decode warning is one warning, got " + seen);

  const grparse::Warning& first = outcome.warnings[0];
  require(first.code == docv1::WARNING_CODE_SOURCE_STRUCTURE_MALFORMED,
          "decoder errors are a malformed source the decoder recovered from: " + seen);
  require(first.count == uint64_t{3}, "the warning stands for the decoder's three error lines");
  require(first.message.find("Header missing") != std::string::npos,
          "the decoder's own line stays in the words: " + first.message);

  const grparse::Warning& second = outcome.warnings[1];
  require(second.code == docv1::WARNING_CODE_SOURCE_INPUT_INCOMPLETE,
          "less audio than the media states is an incomplete source: " + seen);
  require(second.duration_kept_ms == uint64_t{41000} &&
              second.duration_total_ms == uint64_t{60000},
          "the decoded and the stated length are typed, not only in the words");

  // A code this build does not know is still a finding: it keeps the
  // peer's words and no typed meaning it does not have.
  const grparse::Warning& third = outcome.warnings[2];
  require(third.code == docv1::WARNING_CODE_UNSPECIFIED &&
              third.message.find("a finding this build does not know") != std::string::npos,
          "an unknown decode warning code passes its words on: " + seen);
}

void verify_asr_forwards_pipeline_options() {
  FakeAsrService service;
  ServerFixture server(&service);
  parsev1::AsrPipelineOptions asr;
  asr.set_language("de");
  asr.set_task(parsev1::ASR_TASK_TRANSLATE);
  asr.set_task_raw("translate");
  asr.set_word_timestamps(true);
  asr.set_diarize(false);
  asr.set_model_type(parsev1::ASR_MODEL_TYPE_WHISPER_TINY_MLX);
  asr.set_engine(parsev1::ASR_ENGINE_KIND_MLX_WHISPER);
  asr.mutable_mlx_whisper()->set_condition_on_previous_text(false);
  asr.mutable_mlx_whisper()->set_hallucination_silence_threshold(2.0);
  asr.mutable_mlx_whisper()->set_initial_prompt("names");
  asr.set_window_seconds(15);
  asr.mutable_decoding()->set_strategy(asrv1::SAMPLING_STRATEGY_BEAM_SEARCH);
  asr.mutable_decoding()->set_beam_size(4);
  asr.mutable_decoding()->set_best_of(3);
  asr.mutable_decoding()->set_initial_prompt("domain glossary");
  asr.mutable_decoding()->set_no_speech_threshold(0.7f);
  asr.mutable_decoding()->set_suppress_non_speech_tokens(true);
  asr.set_channel_mode(asrv1::CHANNEL_MODE_PER_CHANNEL);
  const auto outcome = grparse::collect_asr_document(
      server.channel(), "small", "clip.wav", "abc", asr);
  require(outcome.success, "asr with pipeline options succeeds: " + outcome.error);
  require(service.last_options.language() == "de", "language forwarded");
  require(service.last_options.task() == asrv1::TASK_TRANSLATE, "task forwarded");
  require(service.last_options.task_raw() == "translate", "task_raw forwarded");
  require(service.last_options.word_timestamps(), "word_timestamps forwarded");
  require(!service.last_options.diarize(), "diarize override forwarded");
  require(service.last_options.model_type() == asrv1::ASR_MODEL_TYPE_WHISPER_TINY_MLX,
          "model_type forwarded");
  require(service.last_options.engine() == asrv1::ASR_ENGINE_KIND_MLX_WHISPER,
          "engine forwarded");
  require(service.last_options.has_mlx_whisper() &&
              service.last_options.mlx_whisper().condition_on_previous_text() == false &&
              service.last_options.mlx_whisper().hallucination_silence_threshold() == 2.0 &&
              service.last_options.mlx_whisper().initial_prompt() == "names",
          "mlx_whisper slim 2.145.0 fields forwarded typed");
  require(service.last_options.window_seconds() == 15, "window_seconds forwarded");
  require(service.last_options.has_decoding() &&
              service.last_options.decoding().strategy() == asrv1::SAMPLING_STRATEGY_BEAM_SEARCH &&
              service.last_options.decoding().beam_size() == 4 &&
              service.last_options.decoding().best_of() == 3 &&
              service.last_options.decoding().initial_prompt() == "domain glossary" &&
              service.last_options.decoding().no_speech_threshold() == 0.7f &&
              service.last_options.decoding().suppress_non_speech_tokens(),
          "decoding options forwarded typed");
  require(service.last_options.channel_mode() == asrv1::CHANNEL_MODE_PER_CHANNEL,
          "channel_mode forwarded");
  require(service.last_options.model().empty(),
          "request preset must not be overridden by deployment model");
  asr.set_model("tiny.en");
  require(grparse::collect_asr_document(server.channel(), "small", "clip.wav", "abc", asr).success,
          "explicit model request succeeds");
  require(service.last_options.model() == "tiny.en", "explicit model wins");
  asr.Clear();
  asr.set_task(static_cast<parsev1::AsrTask>(12345));
  asr.set_task_raw("summarize");
  asr.set_channel_mode(static_cast<asrv1::ChannelMode>(54321));
  require(grparse::collect_asr_document(server.channel(), "small", "clip.wav", "abc", asr).success,
          "fake accepts unknown task for forwarding inspection");
  require(static_cast<int>(service.last_options.task()) == 12345,
          "unknown task must reach ASR validation without becoming unspecified");
  require(service.last_options.task_raw() == "summarize",
          "task_raw reaches ASR validation verbatim");
  require(static_cast<int>(service.last_options.channel_mode()) == 54321,
          "unknown channel_mode reaches ASR validation without becoming unspecified");
  require(service.last_options.model() == "small", "partial request retains deployment model");
}

void verify_asr_request_model_needs_no_deployment_model() {
  FakeAsrService service;
  ServerFixture server(&service);
  grparse::CollectorTargets targets;
  targets.asr = server.address();
  auto endpoints = std::make_shared<grparse::CollectorEndpoints>(targets);
  grparse::CollectorRules rules;
  rules.asr_options.emplace().set_model_type(parsev1::ASR_MODEL_TYPE_WHISPER_TINY);
  const auto outcome = grparse::run_remote_collector(parsev1::COLLECTOR_ASR, endpoints,
      "id", "clip.wav", "audio/wav", std::make_shared<const std::string>("abc"), rules,
      grparse::kNoCollectorDeadline);
  require(outcome.success, "request preset must work without GRPARSE_ASR_MODEL: " + outcome.error);
  require(service.last_options.model().empty(), "no deployment model fabricated");
}

void verify_transport_class_collapses_to_unavailable() {
  FailingAsrService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_asr_document(server.channel(), "small", "clip.wav", "abc");
  require(!outcome.success, "an INTERNAL collector failure is an outcome");
  require(outcome.code == grpc::StatusCode::UNAVAILABLE,
          "non-caller status classes collapse to UNAVAILABLE");
  require(outcome.error.contains("decoder blew up"),
          "the collector's own message survives");
}

void verify_asr_option_failure_status_survives() {
  for (const auto code : {grpc::StatusCode::UNIMPLEMENTED, grpc::StatusCode::INVALID_ARGUMENT}) {
    FailingAsrService service;
    service.code = code;
    ServerFixture server(&service);
    const auto outcome = grparse::collect_asr_document(server.channel(), "small", "clip.wav", "abc");
    require(!outcome.success && outcome.code == code,
            "ASR option rejection must remain explicit at the coordinator");
  }
}

}  // namespace document_collectors_test

