// Exercises the Document-emitting collector clients against fake in-process
// services, so the option forwarding (emit_document, the asr model, the
// ebcdic layout), the upload chunk contracts, the document capture, the
// warning surfacing, and the failure paths are proven without any collector
// binary.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <google/protobuf/util/message_differencer.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/asr/v1/asr_service.grpc.pb.h"
#include "ai/pipestream/ebcdic/v1/ebcdic_service.grpc.pb.h"
#include "ai/pipestream/email/v1/email_service.grpc.pb.h"
#include "ai/pipestream/epub/v1/epub_service.grpc.pb.h"
#include "ai/pipestream/markup/v1/markup_service.grpc.pb.h"
#include "ai/pipestream/pdf/v1/pdf_service.grpc.pb.h"
#include "ai/pipestream/xml/v1/xml_service.grpc.pb.h"
#include "calamine/v1/calamine_service.grpc.pb.h"
#include "fastwarc/v1/warc_service.grpc.pb.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_collectors.h"
#include "grparse/document_merge.h"
#include "grparse/document_parser_service.h"
#include "lolhtml/v1/lolhtml_service.grpc.pb.h"
#include "support/check.h"
#include "../src/parse_support.h"

namespace asrv1 = ai::pipestream::asr::v1;
namespace calaminev1 = calamine::v1;
namespace docv1 = ai::pipestream::document::v1;
namespace ebcdicv1 = ai::pipestream::ebcdic::v1;
namespace emailv1 = ai::pipestream::email::v1;
namespace epubv1 = ai::pipestream::epub::v1;
namespace lolv1 = lolhtml::v1;
namespace markupv1 = ai::pipestream::markup::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace pdfv1 = ai::pipestream::pdf::v1;
namespace warcv1 = fastwarc::v1;
namespace xmlv1 = ai::pipestream::xml::v1;

namespace {

using grparse_test::require;

// The one-item Document every fake serves; the clients must carry it across
// unchanged, because the fold already happened in the collector.
docv1::Document canned_document(const std::string& collector) {
  docv1::Document document;
  document.set_schema_name("docling_document_v2");
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  auto* base = document.add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_text("from " + collector);
  base->add_source()->mutable_collector()->set_collector(collector);
  document.mutable_body()->add_children()->set_ref("#/texts/0");
  return document;
}

class ServerFixture {
 public:
  explicit ServerFixture(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) {
      throw std::runtime_error("fake collector server failed to start");
    }
  }
  ~ServerFixture() {
    if (server_ != nullptr) server_->Shutdown();
  }

  std::string address() const { return "127.0.0.1:" + std::to_string(port_); }
  int port() const { return port_; }

  std::shared_ptr<grpc::Channel> channel() const {
    return grpc::CreateChannel("127.0.0.1:" + std::to_string(port_),
                               grpc::InsecureChannelCredentials());
  }

 private:
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

// ---- asr -------------------------------------------------------------------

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

// ---- email -----------------------------------------------------------------

class FakeEmailService final : public emailv1::EmailParseService::Service {
 public:
  grpc::Status ParseEmail(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<emailv1::ParseEmailResponse, emailv1::ParseEmailRequest>*
          stream) override {
    emailv1::ParseEmailRequest request;
    emailv1::ParseEmailOptions options;
    std::string bytes;
    bool complete = false;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        options = request.options();
      } else {
        bytes += request.chunk().data();
        complete = request.chunk().complete();
      }
    }
    if (!options.emit_document() || options.document_id() != "doc-9" ||
        options.filename() != "thread.eml" || options.content_type() != "message/rfc822" ||
        !complete || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake email expects identity, emit_document, and a "
                          "complete-marked upload");
    }
    emailv1::ParseEmailResponse event;
    *event.mutable_document() = canned_document("email");
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_state(emailv1::ParseStatus::STATE_PARTIAL);
    event.mutable_status()->add_warnings("rtf body skipped");
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// Sends the document but never the ParseStatus trailer.
class TruncatingEmailService final : public emailv1::EmailParseService::Service {
 public:
  grpc::Status ParseEmail(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<emailv1::ParseEmailResponse, emailv1::ParseEmailRequest>*
          stream) override {
    emailv1::ParseEmailRequest request;
    while (stream->Read(&request)) {
    }
    emailv1::ParseEmailResponse event;
    *event.mutable_document() = canned_document("email");
    stream->Write(event);
    return grpc::Status::OK;
  }
};

void verify_email_collects_document_and_warnings() {
  FakeEmailService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_email_document(
      server.channel(), nullptr, "doc-9", "thread.eml", "message/rfc822",
      std::string(300U * 1024U, 'e'));
  require(outcome.success, "email collection succeeds: " + outcome.error);
  require(outcome.document.texts(0).text().base().text() == "from email",
          "the email Document arrives unchanged");
  require(outcome.warnings.size() == 1 && outcome.warnings[0] == "rtf body skipped",
          "email trailer warnings surface verbatim");
}

void verify_missing_trailer_fails() {
  TruncatingEmailService service;
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_email_document(server.channel(), nullptr, "d", "f.eml", "", "abc");
  require(!outcome.success && outcome.code == grpc::StatusCode::UNAVAILABLE,
          "a stream without a terminal status fails the collector");
  require(outcome.error.contains("terminal status"),
          "the truncation names itself");
}

// ---- xml -------------------------------------------------------------------

class FakeXmlService final : public xmlv1::XmlParseService::Service {
 public:
  grpc::Status ParseXml(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<xmlv1::ParseXmlResponse, xmlv1::ParseXmlRequest>* stream)
      override {
    xmlv1::ParseXmlRequest request;
    bool emit_document = false;
    bool emit_inline_spans = false;
    bool emit_source_metadata = false;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        emit_document = request.options().emit_document();
        emit_inline_spans = request.options().emit_inline_spans();
        emit_source_metadata = request.options().emit_source_metadata();
      } else {
        bytes += request.chunk();
      }
    }
    if (!emit_document || !emit_inline_spans || !emit_source_metadata || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake xml expects document, inline spans, source metadata, and bytes");
    }
    xmlv1::ParseXmlResponse event;
    auto* document = event.mutable_document();
    *document = canned_document("xml");
    auto* span = document->mutable_texts(0)->mutable_text()->mutable_base()->add_spans();
    span->mutable_range()->set_start(0);
    span->mutable_range()->set_end(4);
    span->set_hyperlink("https://example.org/reference");
    span->mutable_formatting()->set_italic(true);
    document->mutable_source_meta()->mutable_license()->set_statement("CC BY 4.0");
    stream->Write(event);
    event.Clear();
    auto* warning = event.mutable_status()->add_warnings();
    warning->set_code(xmlv1::WARNING_CODE_UNMAPPED_ELEMENT);
    warning->set_message("mystery element");
    warning->set_count(3);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

class RejectingXmlService final : public xmlv1::XmlParseService::Service {
 public:
  grpc::Status ParseXml(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<xmlv1::ParseXmlResponse, xmlv1::ParseXmlRequest>* stream)
      override {
    xmlv1::ParseXmlRequest request;
    while (stream->Read(&request)) {
    }
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "sniff found nothing");
  }
};

void verify_xml_collects_document_and_formats_warnings() {
  FakeXmlService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_xml_document(server.channel(), "<a/>");
  require(outcome.success, "xml collection succeeds: " + outcome.error);
  require(outcome.document.texts(0).text().base().text() == "from xml",
          "the xml Document arrives unchanged");
  const auto& span = outcome.document.texts(0).text().base().spans(0);
  require(span.hyperlink() == "https://example.org/reference" && span.formatting().italic(),
          "XML links and inline formatting survive collection");
  require(outcome.document.source_meta().license().statement() == "CC BY 4.0",
          "XML structured source metadata survives collection");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] ==
                  "WARNING_CODE_UNMAPPED_ELEMENT: mystery element (x3)",
          "structured xml warnings flatten with code and count");
}

void verify_caller_status_classes_survive() {
  RejectingXmlService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_xml_document(server.channel(), "<a/>");
  require(!outcome.success && outcome.code == grpc::StatusCode::INVALID_ARGUMENT,
          "INVALID_ARGUMENT survives the mapping");
  require(outcome.error.contains("sniff found nothing"),
          "the collector's own message survives");
}

// Never answers: the leg's own deadline is the only thing that can end a
// call to it.
class HangingXmlService final : public xmlv1::XmlParseService::Service {
 public:
  grpc::Status ParseXml(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<xmlv1::ParseXmlResponse, xmlv1::ParseXmlRequest>* stream)
      override {
    xmlv1::ParseXmlRequest request;
    while (stream->Read(&request)) {
    }
    while (!context->IsCancelled()) {
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return grpc::Status::OK;
  }
};

// The inbound call's deadline reaches the leg's ClientContext, not just the
// helper that computes it: against a collector that never answers, the call
// ends on the caller's deadline instead of sitting out this leg's own
// five-minute ceiling.
void verify_inbound_deadline_bounds_a_hanging_collector() {
  HangingXmlService service;
  ServerFixture server(&service);
  const auto started = std::chrono::steady_clock::now();
  const auto outcome = grparse::collect_xml_document(
      server.channel(), "<a/>", std::chrono::system_clock::now() + std::chrono::milliseconds{300});
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(!outcome.success && outcome.code == grpc::StatusCode::DEADLINE_EXCEEDED,
          "a hanging collector ends on the inbound deadline");
  require(elapsed < std::chrono::seconds{30},
          "the leg answers on the inbound deadline, not on its own ceiling");
}

// A cancelled inbound call cancels the leg it started: against a collector
// that never answers, the leg ends once the hook says the caller is gone,
// not on its own five-minute ceiling.
void verify_cancellation_ends_a_hanging_collector() {
  HangingXmlService service;
  ServerFixture server(&service);
  const auto started = std::chrono::steady_clock::now();
  const auto outcome = grparse::collect_xml_document(
      server.channel(), "<a/>", grparse::kNoCollectorDeadline, [started] {
        return std::chrono::steady_clock::now() - started > std::chrono::milliseconds{200};
      });
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(!outcome.success, "a cancelled leg is not a success");
  require(elapsed < std::chrono::seconds{30},
          "the leg ends on the cancellation, not on its own ceiling");
}

// A loopback TCP relay in front of a real server that can go silent: once
// frozen it forwards nothing in either direction and closes nothing, so the
// client's connection stays open and unanswered, which is what a collector
// container that restarted behind it, or a NAT or Tailscale path that went
// dead, looks like from the coordinator. No RST, no FIN: only keepalive can
// tell. Closing the relay closes every socket it holds.
class FreezableRelay {
 public:
  explicit FreezableRelay(int upstream_port) : upstream_port_(upstream_port) {
    listener_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    if (listener_ < 0 || ::bind(listener_, reinterpret_cast<sockaddr*>(&address), length) != 0 ||
        ::listen(listener_, 16) != 0 ||
        ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) != 0 ||
        ::pipe2(wake_, O_CLOEXEC) != 0) {
      throw std::runtime_error("the relay could not listen");
    }
    port_ = ntohs(address.sin_port);
    thread_ = std::thread([this] { run(); });
  }
  FreezableRelay(const FreezableRelay&) = delete;
  FreezableRelay& operator=(const FreezableRelay&) = delete;
  ~FreezableRelay() {
    stop_.store(true);
    wake();
    thread_.join();
    for (const auto& [client, upstream] : pairs_) {
      ::close(client);
      ::close(upstream);
    }
    ::close(listener_);
    ::close(wake_[0]);
    ::close(wake_[1]);
  }

  std::string address() const { return "127.0.0.1:" + std::to_string(port_); }

  // From now on nothing is read from or written to any connection.
  void freeze() {
    frozen_.store(true);
    wake();
  }

 private:
  void wake() {
    const char byte = 0;
    if (::write(wake_[1], &byte, 1) < 0) {
      // The loop is awake already or gone; either way nothing to do.
    }
  }

  int dial_upstream() const {
    const int upstream = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<uint16_t>(upstream_port_));
    if (upstream >= 0 &&
        ::connect(upstream, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
      return upstream;
    }
    if (upstream >= 0) ::close(upstream);
    return -1;
  }

  // Copies what `from` has to `to`; false when `from` is done.
  static bool forward(int from, int to) {
    char buffer[64 * 1024];
    const ssize_t got = ::read(from, buffer, sizeof(buffer));
    if (got <= 0) return false;
    for (ssize_t sent = 0; sent < got;) {
      const ssize_t wrote = ::write(to, buffer + sent, static_cast<size_t>(got - sent));
      if (wrote <= 0) return false;
      sent += wrote;
    }
    return true;
  }

  void run() {
    while (!stop_.load()) {
      std::vector<pollfd> polled{{wake_[0], POLLIN, 0}, {listener_, POLLIN, 0}};
      const bool frozen = frozen_.load();
      if (!frozen) {
        for (const auto& [client, upstream] : pairs_) {
          polled.push_back({client, POLLIN, 0});
          polled.push_back({upstream, POLLIN, 0});
        }
      }
      if (::poll(polled.data(), polled.size(), 1000) < 0 && errno != EINTR) return;
      if ((polled[0].revents & POLLIN) != 0) {
        char drained[64];
        if (::read(wake_[0], drained, sizeof(drained)) < 0) return;
      }
      if ((polled[1].revents & POLLIN) != 0) {
        const int client = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
        if (client >= 0) {
          const int upstream = dial_upstream();
          if (upstream < 0) {
            ::close(client);
          } else {
            pairs_.emplace_back(client, upstream);
          }
        }
      }
      if (frozen) continue;
      for (size_t i = 2; i < polled.size(); i += 2) {
        const auto [client, upstream] = std::pair{polled[i].fd, polled[i + 1].fd};
        bool open = true;
        if ((polled[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
          open = forward(client, upstream);
        }
        if (open && (polled[i + 1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
          open = forward(upstream, client);
        }
        if (!open) {
          ::close(client);
          ::close(upstream);
          std::erase(pairs_, std::pair{client, upstream});
        }
      }
    }
  }

  int upstream_port_ = 0;
  int listener_ = -1;
  int port_ = 0;
  int wake_[2] = {-1, -1};
  std::atomic<bool> frozen_{false};
  std::atomic<bool> stop_{false};
  // Touched only by the relay thread until it is joined.
  std::vector<std::pair<int, int>> pairs_;
  std::thread thread_;
};

// Takes the whole upload, says so, and then never writes a byte, holding
// the call open until it is released or cancelled.
class SilentXmlService final : public xmlv1::XmlParseService::Service {
 public:
  grpc::Status ParseXml(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<xmlv1::ParseXmlResponse, xmlv1::ParseXmlRequest>* stream)
      override {
    xmlv1::ParseXmlRequest request;
    while (stream->Read(&request)) {
    }
    std::unique_lock lock(mutex_);
    accepted_ = true;
    changed_.notify_all();
    changed_.wait_for(lock, std::chrono::seconds{30},
                      [&] { return released_ || context->IsCancelled(); });
    return grpc::Status::OK;
  }

  bool wait_until_accepted(std::chrono::milliseconds patience) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, patience, [&] { return accepted_; });
  }
  void release() {
    std::lock_guard lock(mutex_);
    released_ = true;
    changed_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool accepted_ = false;
  bool released_ = false;
};

// Issue #250: a collector that accepts the stream and then goes silent at
// the transport (no reply, no RST) fails the leg UNAVAILABLE within the
// channel's keepalive time plus its keepalive timeout, not at the leg's
// deadline. The pool's channels come from CollectorEndpoints, so this is
// the production channel arguments with only the two timings shortened.
void verify_silent_collector_fails_on_keepalive() {
  SilentXmlService service;
  ServerFixture server(&service);
  FreezableRelay relay(server.port());
  grparse::CollectorTargets targets;
  targets.xml = relay.address();
  targets.channel_options.keepalive_time = std::chrono::milliseconds{1000};
  targets.channel_options.keepalive_timeout = std::chrono::milliseconds{1000};
  auto endpoints = std::make_shared<grparse::CollectorEndpoints>(targets);

  std::thread freezer([&] {
    if (service.wait_until_accepted(std::chrono::seconds{10})) relay.freeze();
  });
  const auto started = std::chrono::steady_clock::now();
  const auto deadline = std::chrono::system_clock::now() + std::chrono::seconds{12};
  const auto outcome = grparse::run_remote_collector(parsev1::COLLECTOR_XML, endpoints, "id",
                                                     "a.xml", "application/xml",
                                                     std::make_shared<const std::string>("<a/>"), {},
                                                     deadline);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  freezer.join();
  service.release();
  require(!outcome.success, "a silent collector is not a success");
  require(outcome.code == grpc::StatusCode::UNAVAILABLE,
          "a silent collector fails UNAVAILABLE, not DEADLINE_EXCEEDED: " + outcome.error);
  // Keepalive time + timeout is 2 s; a ping is throttled to one a second
  // and the timer counts from the last frame read, so allow up to 6 s,
  // still half the 12 s deadline.
  require(elapsed < std::chrono::seconds{6},
          "the leg fails on the keepalive, well before its deadline (" +
              std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed)
                                 .count()) +
              " ms)");
}

// ---- ebcdic ----------------------------------------------------------------

class FakeEbcdicService final : public ebcdicv1::EbcdicParseService::Service {
 public:
  grpc::Status ParseEbcdic(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ebcdicv1::ParseEbcdicResponse, ebcdicv1::ParseEbcdicRequest>*
          stream) override {
    ebcdicv1::ParseEbcdicRequest request;
    ebcdicv1::ParseOptions options;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        options = request.options();
      } else {
        bytes += request.chunk();
      }
    }
    const bool typed = options.has_layout() && options.layout().records_size() == 1 &&
                       options.layout().records(0).name() == "CUSTOMER";
    const bool legacy = options.layout_json() == R"({"records": []})";
    if (!(typed || legacy) || !options.emit_document() || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake ebcdic expects the layout as the request gave it");
    }
    ebcdicv1::ParseEbcdicResponse event;
    *event.mutable_document() = canned_document("ebcdic");
    stream->Write(event);
    event.Clear();
    auto* warning = event.mutable_status()->add_warnings();
    warning->set_code(ebcdicv1::WARNING_CODE_TRAILING_PARTIAL_RECORD);
    warning->set_message("7 bytes left over");
    stream->Write(event);
    return grpc::Status::OK;
  }
};

void verify_ebcdic_forwards_layout_and_collects() {
  FakeEbcdicService service;
  ServerFixture server(&service);
  ebcdicv1::ParseOptions options;
  options.mutable_layout()->add_records()->set_name("CUSTOMER");
  const auto outcome =
      grparse::collect_ebcdic_document(server.channel(), options, "\xC1\xC2\xC3");
  require(outcome.success, "ebcdic collection succeeds: " + outcome.error);
  // The deprecated JSON form still reaches the collector's own layout_json.
  ebcdicv1::ParseOptions legacy;
  legacy.set_layout_json(R"({"records": []})");
  require(grparse::collect_ebcdic_document(server.channel(), legacy, "\xC1").success,
          "the deprecated layout JSON is forwarded verbatim");
  require(outcome.document.texts(0).text().base().text() == "from ebcdic",
          "the ebcdic Document arrives unchanged");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] ==
                  "WARNING_CODE_TRAILING_PARTIAL_RECORD: 7 bytes left over",
          "structured ebcdic warnings flatten with their code");
}

void verify_ebcdic_without_layout_never_dials() {
  // No server behind the channel: the layout check must fire first.
  const auto channel = grpc::CreateChannel("127.0.0.1:1", grpc::InsecureChannelCredentials());
  const auto outcome =
      grparse::collect_ebcdic_document(channel, ebcdicv1::ParseOptions(), "\xC1");
  require(!outcome.success && outcome.code == grpc::StatusCode::INVALID_ARGUMENT,
          "a missing layout is the caller's error, reported before dialing");
  require(outcome.error.contains("ebcdic_layout"),
          "the error names the option that was missing");
}

// ---- epub ------------------------------------------------------------------

class FakeEpubService final : public epubv1::EpubParseService::Service {
 public:
  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>*
          stream) override {
    epubv1::ParseEpubRequest request;
    bool emit_document = false;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        emit_document = request.options().emit_document();
      } else {
        bytes += request.chunk();
      }
    }
    if (!emit_document || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake epub expects emit_document and bytes");
    }
    epubv1::ParseEpubResponse event;
    *event.mutable_document() = canned_document("epub");
    stream->Write(event);
    event.Clear();
    auto* warning = event.mutable_status()->add_warnings();
    warning->set_code(epubv1::PARSE_WARNING_CODE_UNSPECIFIED);
    warning->set_message("odd entry");
    warning->set_href("OEBPS/x.bin");
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// Finishes the stream with only a trailer: an epub collector that predates
// emit_document.
class DocumentlessEpubService final : public epubv1::EpubParseService::Service {
 public:
  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>*
          stream) override {
    epubv1::ParseEpubRequest request;
    while (stream->Read(&request)) {
    }
    epubv1::ParseEpubResponse event;
    event.mutable_status()->set_chapters_emitted(2);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

void verify_epub_collects_document() {
  FakeEpubService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_epub_document(server.channel(), "PK\x03\x04zip");
  require(outcome.success, "epub collection succeeds: " + outcome.error);
  require(outcome.document.texts(0).text().base().text() == "from epub",
          "the epub Document arrives unchanged");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] ==
                  "PARSE_WARNING_CODE_UNSPECIFIED: odd entry (OEBPS/x.bin)",
          "epub warnings flatten with code and href");
}

void verify_missing_document_event_fails() {
  DocumentlessEpubService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_epub_document(server.channel(), "PK\x03\x04zip");
  require(!outcome.success && outcome.code == grpc::StatusCode::UNAVAILABLE,
          "a trailer without a document event fails the collector");
  require(outcome.error.contains("emit_document"),
          "the failure explains the collector predates emit_document");
}

// Streams the epub wire the way the collector does for a two-chapter book:
// the chapters' XHTML and the image bytes as typed events, then the
// skeleton Document (empty chapter groups, a picture by reference), then
// the status trailer.
class BookEpubService final : public epubv1::EpubParseService::Service {
 public:
  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>*
          stream) override {
    epubv1::ParseEpubRequest request;
    while (stream->Read(&request)) {
    }
    epubv1::ParseEpubResponse event;
    auto* first = event.mutable_chapter();
    first->set_spine_index(0);
    first->set_href("OPS/ch01.xhtml");
    first->set_media_type("application/xhtml+xml");
    first->set_content("<html><body><h1>One</h1><img src=\"images/a.jpg\"/></body></html>");
    stream->Write(event);
    event.Clear();
    auto* image = event.mutable_resource();
    image->set_href("OPS/images/a.jpg");
    image->set_media_type("image/jpeg");
    image->set_kind(epubv1::RESOURCE_KIND_IMAGE);
    image->set_content("JPEGBYTES");
    stream->Write(event);
    event.Clear();
    auto* second = event.mutable_chapter();
    second->set_spine_index(1);
    second->set_href("OPS/ch02.xhtml");
    second->set_media_type("application/xhtml+xml");
    second->set_content("<html><body><h1>Two</h1></body></html>");
    stream->Write(event);
    event.Clear();
    auto* svg = event.mutable_chapter();
    svg->set_spine_index(2);
    svg->set_href("OPS/plate.svg");
    svg->set_media_type("image/svg+xml");
    svg->set_content("<svg/>");
    stream->Write(event);
    event.Clear();

    docv1::Document skeleton;
    skeleton.mutable_body()->set_self_ref("#/body");
    skeleton.mutable_furniture()->set_self_ref("#/furniture");
    skeleton.mutable_source_meta()->set_title("The Book");
    for (const auto* href : {"OPS/ch01.xhtml", "OPS/ch02.xhtml", "OPS/plate.svg"}) {
      auto* group = skeleton.add_groups();
      group->set_self_ref("#/groups/" + std::to_string(skeleton.groups_size() - 1));
      group->mutable_parent()->set_ref("#/body");
      group->set_label(docv1::GROUP_LABEL_CHAPTER);
      group->set_name(href);
      skeleton.mutable_body()->add_children()->set_ref(group->self_ref());
    }
    auto* picture = skeleton.add_pictures();
    picture->set_self_ref("#/pictures/0");
    picture->mutable_parent()->set_ref("#/body");
    picture->mutable_image()->set_mimetype("image/jpeg");
    picture->mutable_image()->set_uri("epub:OPS/images/a.jpg");
    picture->add_source()->mutable_collector()->set_collector("epub");
    skeleton.mutable_body()->add_children()->set_ref("#/pictures/0");
    *event.mutable_document() = skeleton;
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_chapters_emitted(3);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// Parses the XHTML the book fake hands out: expects the HTML hint, and
// projects a heading per <h1> and a picture per <img src>, so the fold's
// href resolution and placement are exercised end to end. Records every
// dial so the test can prove one leg per XHTML chapter, with the time
// each dial reached it; `delay` (by chapter bytes) holds a dial's answer back
// so the dials can be made to finish out of order.
class HtmlMarkupService final : public markupv1::MarkupParseService::Service {
 public:
  explicit HtmlMarkupService(
      size_t rendezvous_count = 0,
      std::function<std::chrono::milliseconds(const std::string&)> delay = {})
      : rendezvous_count_(rendezvous_count), delay_(std::move(delay)) {}

  grpc::Status ParseMarkup(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<markupv1::ParseMarkupResponse,
                               markupv1::ParseMarkupRequest>* stream) override {
    markupv1::ParseMarkupRequest request;
    markupv1::MarkupFormat format = markupv1::MARKUP_FORMAT_UNSPECIFIED;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        format = request.options().format();
      } else {
        bytes += request.chunk();
      }
    }
    {
      std::unique_lock<std::mutex> lock(mutex_);
      dials_.push_back(bytes);
      dial_times_.push_back(std::chrono::steady_clock::now());
      dialed_.notify_all();
      ++in_flight_;
      if (in_flight_ > peak_concurrent_) {
        peak_concurrent_ = in_flight_;
      }
      if (rendezvous_count_ > 0) {
        cv_.notify_all();
        cv_.wait_for(lock, std::chrono::seconds(2), [this] {
          return peak_concurrent_ >= rendezvous_count_;
        });
      }
    }
    struct Guard {
      HtmlMarkupService* self;
      ~Guard() {
        std::lock_guard<std::mutex> lock(self->mutex_);
        --self->in_flight_;
      }
    } guard{this};
    if (format != markupv1::MARKUP_FORMAT_HTML) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "book chapters must be dialed with the HTML hint");
    }
    if (delay_) std::this_thread::sleep_for(delay_(bytes));
    docv1::Document document;
    document.mutable_body()->set_self_ref("#/body");
    document.mutable_furniture()->set_self_ref("#/furniture");
    document.mutable_source_meta()->set_title("chapter page title");
    const size_t h1 = bytes.find("<h1>");
    if (h1 != std::string::npos) {
      auto* base = document.add_texts()->mutable_section_header()->mutable_base();
      base->set_self_ref("#/texts/0");
      base->mutable_parent()->set_ref("#/body");
      base->set_label(docv1::DOC_ITEM_LABEL_SECTION_HEADER);
      base->set_text(bytes.substr(h1 + 4, bytes.find("</h1>") - h1 - 4));
      base->add_source()->mutable_collector()->set_collector("markup");
      document.mutable_body()->add_children()->set_ref("#/texts/0");
    }
    const size_t src = bytes.find("src=\"");
    if (src != std::string::npos) {
      auto* picture = document.add_pictures();
      picture->set_self_ref("#/pictures/0");
      picture->mutable_parent()->set_ref("#/body");
      picture->mutable_image()->set_mimetype("image/unknown");
      picture->mutable_image()->set_uri(
          bytes.substr(src + 5, bytes.find('"', src + 5) - src - 5));
      picture->add_source()->mutable_collector()->set_collector("markup");
      document.mutable_body()->add_children()->set_ref("#/pictures/0");
    }
    markupv1::ParseMarkupResponse event;
    *event.mutable_document() = document;
    stream->Write(event);
    event.Clear();
    event.mutable_status();
    stream->Write(event);
    return grpc::Status::OK;
  }

  std::vector<std::string> dials() {
    std::lock_guard<std::mutex> lock(mutex_);
    return dials_;
  }

  size_t peak_concurrent() {
    std::lock_guard<std::mutex> lock(mutex_);
    return peak_concurrent_;
  }

  // Waits up to `limit` for at least `count` dials to have arrived.
  bool wait_for_dials(size_t count, std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(mutex_);
    return dialed_.wait_for(lock, limit, [this, count] { return dials_.size() >= count; });
  }

  std::vector<std::chrono::steady_clock::time_point> dial_times() {
    std::lock_guard<std::mutex> lock(mutex_);
    return dial_times_;
  }

 private:
  const size_t rendezvous_count_;
  const std::function<std::chrono::milliseconds(const std::string&)> delay_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::condition_variable dialed_;
  std::vector<std::chrono::steady_clock::time_point> dial_times_;
  size_t in_flight_ = 0;
  size_t peak_concurrent_ = 0;
  std::vector<std::string> dials_;
};

void verify_epub_book_folds_chapters_and_images() {
  BookEpubService epub;
  ServerFixture epub_server(&epub);
  HtmlMarkupService markup(/*rendezvous_count=*/2);
  ServerFixture markup_server(&markup);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(),
                                                  markup_server.channel(), "PK\x03\x04zip");
  require(outcome.success, "the book collects: " + outcome.error);
  require(markup.dials().size() == 2,
          "the markup collector is dialed once per XHTML chapter and never for the SVG");
  require(markup.peak_concurrent() == 2,
          "both XHTML chapters fan out to the markup collector concurrently");

  const auto& book = outcome.document;
  require(book.groups_size() == 3 && book.texts_size() == 2 && book.pictures_size() == 2,
          "the book holds the skeleton's groups, both headings, and two pictures");
  require(book.groups(0).children_size() == 2 && book.groups(1).children_size() == 1 &&
              book.groups(2).children_size() == 1,
          "chapter one holds its heading and picture, chapter two its heading, the SVG its "
          "picture");
  require(book.texts(0).section_header().base().text() == "One" &&
              book.texts(0).section_header().base().parent().ref() == "#/groups/0" &&
              book.texts(1).section_header().base().text() == "Two" &&
              book.texts(1).section_header().base().parent().ref() == "#/groups/1",
          "each heading sits under its own chapter group");
  const auto& picture = book.pictures(0);
  require(picture.parent().ref() == "#/groups/0",
          "the image sits in the chapter that references it, not at the body");
  require(picture.image().mimetype() == "image/jpeg" &&
              !picture.image().data().empty() && picture.image().uri().empty(),
          "the image's bytes are held under the manifest's media type, with no URI");
  // The image spine item is a picture of the bytes its chapter event
  // carried; no resource event ever named it.
  const auto& plate = book.pictures(1);
  require(plate.parent().ref() == "#/groups/2" &&
              plate.image().data() == "<svg/>" && plate.image().mimetype() == "image/svg+xml" &&
              plate.image().uri().empty() &&
              plate.source_size() == 1 && plate.source(0).collector().collector() == "epub",
          "the image spine item becomes its chapter's picture, inlined from the chapter event");
  require(book.body().children_size() == 3,
          "the body lists the three chapter groups and no orphaned picture");
  require(book.source_meta().title() == "The Book",
          "a chapter's page title never overrides the book's");
  for (const auto& warning : outcome.warnings) {
    require(!warning.message.contains("OPS/plate.svg"), "the image spine item folds cleanly: " + warning.message);
  }
}

// The chapters and images are decompressed archive entries: past the
// stream's byte cap the call is cancelled and the leg fails, instead of
// buffering whatever a small book inflates to.
void verify_epub_book_stream_has_a_byte_cap() {
  BookEpubService epub;
  ServerFixture epub_server(&epub);
  HtmlMarkupService markup;
  ServerFixture markup_server(&markup);
  const auto outcome =
      grparse::collect_epub_book(epub_server.channel(), markup_server.channel(),
                                 "PK\x03\x04zip", grparse::kNoCollectorDeadline, {}, 32);
  require(!outcome.success && outcome.code == grpc::StatusCode::RESOURCE_EXHAUSTED &&
              outcome.error.contains("32 bytes"),
          "a book past the cap fails as resource exhaustion: " + outcome.error);
  require(markup.dials().empty(), "nothing past the cap is folded");
}

// Streams a book the way grpc-epub does, one chapter event per inflated
// entry with a pause between them, and holds its document event back until
// the markup fake has seen a dial (or a few seconds have passed), recording
// which came first. A coordinator that buffers the whole stream before it
// dials never lets a dial in before the document event.
class PacedBookEpubService final : public epubv1::EpubParseService::Service {
 public:
  explicit PacedBookEpubService(HtmlMarkupService* markup) : markup_(markup) {}

  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>*
          stream) override {
    epubv1::ParseEpubRequest request;
    while (stream->Read(&request)) {
    }
    epubv1::ParseEpubResponse event;
    docv1::Document skeleton;
    skeleton.mutable_body()->set_self_ref("#/body");
    skeleton.mutable_furniture()->set_self_ref("#/furniture");
    for (int index = 0; index < 3; ++index) {
      const std::string href = "OPS/ch0" + std::to_string(index + 1) + ".xhtml";
      auto* chapter = event.mutable_chapter();
      chapter->set_spine_index(static_cast<uint32_t>(index));
      chapter->set_href(href);
      chapter->set_media_type("application/xhtml+xml");
      chapter->set_content("<html><body><h1>Paced " + std::to_string(index + 1) +
                           "</h1></body></html>");
      stream->Write(event);
      event.Clear();
      auto* group = skeleton.add_groups();
      group->set_self_ref("#/groups/" + std::to_string(index));
      group->mutable_parent()->set_ref("#/body");
      group->set_label(docv1::GROUP_LABEL_CHAPTER);
      group->set_name(href);
      skeleton.mutable_body()->add_children()->set_ref(group->self_ref());
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    dialed_before_document_.store(markup_->wait_for_dials(1, std::chrono::seconds(3)));
    document_written_at_.store(std::chrono::steady_clock::now());
    *event.mutable_document() = skeleton;
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_chapters_emitted(3);
    stream->Write(event);
    return grpc::Status::OK;
  }

  bool dialed_before_document() const { return dialed_before_document_.load(); }
  std::chrono::steady_clock::time_point document_written_at() const {
    return document_written_at_.load();
  }

 private:
  HtmlMarkupService* markup_;
  std::atomic<bool> dialed_before_document_{false};
  std::atomic<std::chrono::steady_clock::time_point> document_written_at_{};
};

// The markup dials run while the epub stream is still in flight: the first
// chapter is dialed before grpc-epub has written its document event, and
// the book still folds every chapter once the stream ends.
void verify_epub_book_dials_chapters_while_the_stream_is_in_flight() {
  HtmlMarkupService markup;
  ServerFixture markup_server(&markup);
  PacedBookEpubService epub(&markup);
  ServerFixture epub_server(&epub);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(),
                                                  markup_server.channel(), "PK\x03\x04zip");
  require(outcome.success, "the paced book collects: " + outcome.error);
  require(epub.dialed_before_document(),
          "the first chapter is dialed before the epub stream writes its document event");
  const auto dial_times = markup.dial_times();
  require(dial_times.size() == 3, "every XHTML chapter is dialed once");
  require(dial_times.front() < epub.document_written_at(),
          "the first markup dial starts before the epub stream finishes");
  require(outcome.document.texts_size() == 3 &&
              outcome.document.texts(0).section_header().base().text() == "Paced 1" &&
              outcome.document.texts(2).section_header().base().text() == "Paced 3",
          "the chapters still fold into the book");
}

// A longer book with an image spine item and a non-XHTML item between its
// chapters, whose markup dials finish in reverse order (the first chapter's
// is held longest): the fold still reads the chapters in spine order, each
// heading under its own group, exactly as when the dials ran one by one
// after the stream.
class LongBookEpubService final : public epubv1::EpubParseService::Service {
 public:
  static constexpr int kItems = 12;
  static constexpr int kImageItem = 4;
  static constexpr int kStyleItem = 7;

  static std::string href(int index) {
    if (index == kImageItem) return "OPS/plate.svg";
    if (index == kStyleItem) return "OPS/notes.txt";
    return "OPS/ch" + std::to_string(index) + ".xhtml";
  }

  grpc::Status ParseEpub(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<epubv1::ParseEpubResponse, epubv1::ParseEpubRequest>*
          stream) override {
    epubv1::ParseEpubRequest request;
    while (stream->Read(&request)) {
    }
    epubv1::ParseEpubResponse event;
    docv1::Document skeleton;
    skeleton.mutable_body()->set_self_ref("#/body");
    skeleton.mutable_furniture()->set_self_ref("#/furniture");
    for (int index = 0; index < kItems; ++index) {
      auto* chapter = event.mutable_chapter();
      chapter->set_spine_index(static_cast<uint32_t>(index));
      chapter->set_href(href(index));
      if (index == kImageItem) {
        chapter->set_media_type("image/svg+xml");
        chapter->set_content("<svg/>");
      } else if (index == kStyleItem) {
        chapter->set_media_type("text/plain");
        chapter->set_content("not a chapter");
      } else {
        chapter->set_media_type("application/xhtml+xml");
        chapter->set_content("<html><body><h1>Chapter " + std::to_string(index) +
                             "</h1></body></html>");
      }
      stream->Write(event);
      event.Clear();
      auto* group = skeleton.add_groups();
      group->set_self_ref("#/groups/" + std::to_string(index));
      group->mutable_parent()->set_ref("#/body");
      group->set_label(docv1::GROUP_LABEL_CHAPTER);
      group->set_name(href(index));
      skeleton.mutable_body()->add_children()->set_ref(group->self_ref());
    }
    *event.mutable_document() = skeleton;
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_chapters_emitted(kItems);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

void verify_epub_book_folds_chapters_in_spine_order() {
  // Chapter n is held (kItems - n) x 15 ms: the earliest chapters answer last.
  HtmlMarkupService markup(0, [](const std::string& bytes) {
    const size_t at = bytes.find("Chapter ");
    const int index = at == std::string::npos ? 0 : std::stoi(bytes.substr(at + 8));
    return std::chrono::milliseconds((LongBookEpubService::kItems - index) * 15);
  });
  ServerFixture markup_server(&markup);
  LongBookEpubService epub;
  ServerFixture epub_server(&epub);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(),
                                                  markup_server.channel(), "PK\x03\x04zip");
  require(outcome.success, "the long book collects: " + outcome.error);
  require(markup.dials().size() == LongBookEpubService::kItems - 2,
          "every XHTML chapter is dialed once, the image and the text item never");
  const auto& book = outcome.document;
  require(book.groups_size() == LongBookEpubService::kItems,
          "the skeleton's groups are all there");
  require(book.texts_size() == LongBookEpubService::kItems - 2,
          "one heading per XHTML chapter");
  int text = 0;
  for (int index = 0; index < LongBookEpubService::kItems; ++index) {
    const auto& group = book.groups(index);
    if (index == LongBookEpubService::kStyleItem) {
      require(group.children_size() == 0, "the non-XHTML item's group stays empty");
      continue;
    }
    require(group.children_size() == 1, "each chapter group holds its one item");
    if (index == LongBookEpubService::kImageItem) {
      require(group.children(0).ref() == "#/pictures/0",
              "the image spine item becomes its group's picture");
      continue;
    }
    const auto& header = book.texts(text).section_header().base();
    require(header.text() == "Chapter " + std::to_string(index),
            "the headings follow the spine, not the order the dials finished: #/texts/" +
                std::to_string(text) + " is '" + header.text() + "'");
    require(header.parent().ref() == group.self_ref() &&
                group.children(0).ref() == header.self_ref(),
            "each heading sits under its own chapter's group");
    ++text;
  }
  int not_xhtml = 0;
  for (const auto& warning : outcome.warnings) {
    if (warning.message.contains("OPS/notes.txt") && warning.message.contains("is not XHTML")) ++not_xhtml;
    require(!warning.message.contains("were not parsed"), "no chapter was cut: " + warning.message);
  }
  require(not_xhtml == 1, "the non-XHTML item is reported once");
}

void verify_epub_book_without_markup_keeps_the_skeleton() {
  BookEpubService epub;
  ServerFixture epub_server(&epub);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(), nullptr, "PK\x03\x04zip");
  require(outcome.success, "the skeleton still collects without markup: " + outcome.error);
  require(outcome.document.texts_size() == 0 && outcome.document.groups_size() == 3,
          "the chapter groups stay empty");
  require(outcome.document.pictures(0).image().uri() == "epub:OPS/images/a.jpg",
          "without the fold the picture keeps its reference");
  bool named = false;
  for (const auto& warning : outcome.warnings) {
    if (warning.message.contains("GRPARSE_MARKUP_TARGET")) named = true;
  }
  require(named, "the degradation names the variable that would fix it");
}

// ---- email HTML bodies -------------------------------------------------------

// Serves what grpc-email sends for a message whose body is HTML: the body
// part events, then a fold that maps the subject and the attachment list but
// no HTML (the fold leaves HTML to the HTML collector), then the trailer.
class HtmlEmailService final : public emailv1::EmailParseService::Service {
 public:
  explicit HtmlEmailService(bool plain_alternative) : plain_alternative_(plain_alternative) {}

  grpc::Status ParseEmail(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<emailv1::ParseEmailResponse, emailv1::ParseEmailRequest>*
          stream) override {
    emailv1::ParseEmailRequest request;
    while (stream->Read(&request)) {
    }
    emailv1::ParseEmailResponse event;
    if (plain_alternative_) {
      auto* plain = event.mutable_body_part();
      plain->set_part_id("1.1");
      plain->set_media_type(emailv1::BODY_MEDIA_TYPE_PLAIN);
      plain->set_text("Quarterly numbers");
      stream->Write(event);
      event.Clear();
    }
    auto* html = event.mutable_body_part();
    html->set_part_id(plain_alternative_ ? "1.2" : "1");
    html->set_media_type(emailv1::BODY_MEDIA_TYPE_HTML);
    html->set_text("<html><body><h1>Quarterly numbers</h1></body></html>");
    stream->Write(event);
    event.Clear();

    docv1::Document document;
    document.set_name("Q3 update");
    document.mutable_source_meta()->set_title("Q3 update");
    document.mutable_body()->set_self_ref("#/body");
    document.mutable_furniture()->set_self_ref("#/furniture");
    auto* title = document.add_texts()->mutable_title()->mutable_base();
    title->set_self_ref("#/texts/0");
    title->mutable_parent()->set_ref("#/body");
    title->set_label(docv1::DOC_ITEM_LABEL_TITLE);
    title->set_text("Q3 update");
    document.mutable_body()->add_children()->set_ref("#/texts/0");
    auto* attachments = document.add_groups();
    attachments->set_self_ref("#/groups/0");
    attachments->mutable_parent()->set_ref("#/body");
    attachments->set_name("attachments");
    attachments->set_label(docv1::GROUP_LABEL_LIST);
    document.mutable_body()->add_children()->set_ref("#/groups/0");
    *event.mutable_document() = document;
    stream->Write(event);
    event.Clear();
    event.mutable_status()->set_state(emailv1::ParseStatus::STATE_OK);
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  bool plain_alternative_;
};

void verify_email_html_body_folds_through_markup() {
  HtmlEmailService email(/*plain_alternative=*/false);
  ServerFixture email_server(&email);
  HtmlMarkupService markup;
  ServerFixture markup_server(&markup);
  const auto outcome = grparse::collect_email_document(
      email_server.channel(), markup_server.channel(), "d", "news.eml", "message/rfc822",
      "From: a@example.com\r\n");
  require(outcome.success, "the html-only message collects: " + outcome.error);
  require(markup.dials().size() == 1 && markup.dials()[0].contains("<h1>Quarterly numbers"),
          "the HTML body part is dialed through the markup collector");
  const auto& document = outcome.document;
  require(document.texts_size() == 2 &&
              document.texts(1).section_header().base().text() == "Quarterly numbers" &&
              document.texts(1).section_header().base().parent().ref() == "#/body",
          "the HTML body's heading joins the message body");
  require(document.body().children_size() == 3 &&
              document.body().children(0).ref() == "#/texts/0" &&
              document.body().children(1).ref() == "#/texts/1" &&
              document.body().children(2).ref() == "#/groups/0",
          "the body reads title, HTML body, attachments");
  require(document.name() == "Q3 update" && document.source_meta().title() == "Q3 update",
          "the HTML page's title never overrides the message's");
}

void verify_email_plain_body_skips_markup() {
  HtmlEmailService email(/*plain_alternative=*/true);
  ServerFixture email_server(&email);
  HtmlMarkupService markup;
  ServerFixture markup_server(&markup);
  const auto outcome = grparse::collect_email_document(
      email_server.channel(), markup_server.channel(), "d", "news.eml", "message/rfc822",
      "From: a@example.com\r\n");
  require(outcome.success, "the alternative message collects: " + outcome.error);
  require(markup.dials().empty(),
          "a message with a text/plain body keeps the fold's mapping of it");
  require(outcome.document.texts_size() == 1, "the fold arrives unchanged");
}

void verify_email_html_body_without_markup_warns() {
  HtmlEmailService email(/*plain_alternative=*/false);
  ServerFixture email_server(&email);
  const auto outcome = grparse::collect_email_document(
      email_server.channel(), nullptr, "d", "news.eml", "message/rfc822",
      "From: a@example.com\r\n");
  require(outcome.success, "the fold still collects without markup: " + outcome.error);
  require(outcome.document.texts_size() == 1, "the fold arrives unchanged");
  bool named = false;
  for (const auto& warning : outcome.warnings) {
    if (warning.message.contains("GRPARSE_MARKUP_TARGET")) named = true;
  }
  require(named, "the missing HTML body names the variable that would fix it");
}

// ---- markup ----------------------------------------------------------------

// Succeeds only when the client forwarded emit_document, the format hint the
// caller's filename resolves to, and the payload bytes.
class FakeMarkupService final : public markupv1::MarkupParseService::Service {
 public:
  grpc::Status ParseMarkup(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<markupv1::ParseMarkupResponse,
                               markupv1::ParseMarkupRequest>* stream) override {
    markupv1::ParseMarkupRequest request;
    markupv1::MarkupFormat format = markupv1::MARKUP_FORMAT_UNSPECIFIED;
    bool emit_document = false;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        format = request.options().format();
        emit_document = request.options().emit_document();
      } else {
        bytes += request.chunk();
      }
    }
    if (format != markupv1::MARKUP_FORMAT_MARKDOWN || !emit_document ||
        bytes.empty()) {
      return grpc::Status(
          grpc::StatusCode::INVALID_ARGUMENT,
          "fake markup expects the markdown hint, emit_document, and bytes");
    }
    markupv1::ParseMarkupResponse event;
    *event.mutable_document() = canned_document("markup");
    stream->Write(event);
    event.Clear();
    auto* warning = event.mutable_status()->add_warnings();
    warning->set_code(markupv1::WARNING_CODE_EMBEDDED_HTML_FLATTENED);
    warning->set_message("raw <div> flattened");
    warning->set_count(3);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

void verify_markup_forwards_hint_and_collects() {
  FakeMarkupService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_markup_document(
      server.channel(), "notes.md", "", "# Title\n\nBody.\n");
  require(outcome.success, "markup collection succeeds: " + outcome.error);
  require(outcome.document.texts(0).text().base().text() == "from markup",
          "the markup Document arrives unchanged");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] ==
                  "WARNING_CODE_EMBEDDED_HTML_FLATTENED: raw <div> flattened (x3)",
          "markup warnings flatten with code and count");
}

void verify_epub_book_survives_a_failing_chapter() {
  BookEpubService epub;
  ServerFixture epub_server(&epub);
  FakeMarkupService markdown_only;  // rejects the HTML hint
  ServerFixture markup_server(&markdown_only);
  const auto outcome = grparse::collect_epub_book(epub_server.channel(),
                                                  markup_server.channel(), "PK\x03\x04zip");
  require(outcome.success, "a chapter the markup collector rejects never sinks the book");
  require(outcome.document.texts_size() == 0, "the rejected chapters contribute nothing");
  int reported = 0;
  for (const auto& warning : outcome.warnings) {
    if (warning.message.contains("could not be parsed by the markup collector")) reported++;
  }
  require(reported == 2, "each rejected chapter is reported");
}

// ---- lol-html --------------------------------------------------------------

// The lol-html wire carries no document event, so unlike every other fake
// this one serves raw match events and the assertions land on the client's
// own fold.
class FakeLolHtmlService final : public lolv1::LolHtmlService::Service {
 public:
  enum class Mode { kOk, kError, kPageIdentity };
  explicit FakeLolHtmlService(Mode mode) : mode_(mode) {}

  grpc::Status Extract(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<lolv1::ExtractResponse, lolv1::ExtractRequest>*
          stream) override {
    lolv1::ExtractRequest request;
    lolv1::ExtractOptions options;
    bool options_seen = false;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_options()) {
        options = request.options();
        options_seen = true;
      } else {
        bytes += request.chunk();
      }
    }
    if (!options_seen || options.rules_size() != 2 ||
        options.rules(0).id() != "links" ||
        options.rules(0).selector() != "a[href]" ||
        options.rules(0).captures_size() != 3 || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake lol-html expects the typed rules and bytes");
    }
    lolv1::ExtractResponse event;
    event.mutable_started()->set_rule_count(2);
    stream->Write(event);
    event.Clear();
    if (mode_ == Mode::kError) {
      auto* error = event.mutable_error();
      error->set_code(lolv1::PARSE_ERROR_CODE_PARSING_AMBIGUITY);
      error->set_message("refused to guess");
      stream->Write(event);
      return grpc::Status::OK;
    }
    if (mode_ == Mode::kPageIdentity) {
      // The page's own identity, exactly as the wire types it: the html
      // language, the canonical link, two meta pairs in their two spellings,
      // the title element and its text, and an anchor whose href sits behind
      // a non-ASCII attribute value.
      write_element(stream, "page", "html", {{"lang", "en-GB"}});
      write_element(stream, "page", "link",
                    {{"rel", "alternate canonical"},
                     {"href", "https://example.com/canonical"}});
      write_element(stream, "page", "meta",
                    {{"name", "description"}, {"content", "A na\xC3\xAFve page"}});
      write_element(stream, "page", "meta",
                    {{"property", "og:title"}, {"content", "Na\xC3\xAFve"}});
      write_element(stream, "page", "title", {});
      write_text(stream, "page", "Na\xC3\xAFve Example", lolv1::TEXT_TYPE_RCDATA);
      write_element(stream, "links", "a",
                    {{"title", "na\xC3\xAFve \xE2\x98\x83"}, {"href", "/na\xC3\xAFve"}});
      write_text(stream, "links", "About us", lolv1::TEXT_TYPE_DATA);
      auto* done = event.mutable_finished();
      done->set_bytes_parsed(bytes.size());
      (*done->mutable_matches_by_rule())["links"] = 1;
      (*done->mutable_matches_by_rule())["page"] = 5;
      stream->Write(event);
      return grpc::Status::OK;
    }
    auto* element = event.mutable_element();
    element->set_rule_id("links");
    element->set_tag_name("a");
    auto* attribute = element->add_attributes();
    attribute->set_name("href");
    attribute->set_value("/about");
    stream->Write(event);
    event.Clear();
    auto* text = event.mutable_text();
    text->set_rule_id("links");
    text->set_text("About us");
    text->set_text_type(lolv1::TEXT_TYPE_DATA);
    stream->Write(event);
    event.Clear();
    auto* finished = event.mutable_finished();
    finished->set_bytes_parsed(bytes.size());
    (*finished->mutable_matches_by_rule())["links"] = 1;
    (*finished->mutable_matches_by_rule())["headings"] = 0;
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  using Writer = grpc::ServerReaderWriter<lolv1::ExtractResponse, lolv1::ExtractRequest>;

  static void write_element(
      Writer* stream, const std::string& rule, const std::string& tag,
      const std::vector<std::pair<std::string, std::string>>& attributes) {
    lolv1::ExtractResponse event;
    auto* element = event.mutable_element();
    element->set_rule_id(rule);
    element->set_tag_name(tag);
    for (const auto& [name, value] : attributes) {
      auto* attribute = element->add_attributes();
      attribute->set_name(name);
      attribute->set_name_raw(name);
      attribute->set_value(value);
    }
    stream->Write(event);
  }

  static void write_text(Writer* stream, const std::string& rule,
                         const std::string& text, lolv1::TextType type) {
    lolv1::ExtractResponse event;
    auto* node = event.mutable_text();
    node->set_rule_id(rule);
    node->set_text(text);
    node->set_text_type(type);
    node->set_last_in_node(true);
    stream->Write(event);
  }

  Mode mode_;
};

// The rules every lol-html case sends, in the collector's typed form.
std::optional<lolv1::ExtractOptions> lol_html_options() {
  lolv1::ExtractOptions options;
  auto* links = options.add_rules();
  links->set_id("links");
  links->set_selector("a[href]");
  links->add_captures(lolv1::CAPTURE_TAG_NAME);
  links->add_captures(lolv1::CAPTURE_ATTRIBUTES);
  links->add_captures(lolv1::CAPTURE_TEXT);
  auto* headings = options.add_rules();
  headings->set_id("headings");
  headings->set_selector("h2");
  headings->add_captures(lolv1::CAPTURE_TEXT);
  return options;
}

void verify_lol_html_forwards_rules_and_folds() {
  FakeLolHtmlService service(FakeLolHtmlService::Mode::kOk);
  ServerFixture server(&service);
  const auto outcome = grparse::collect_lol_html_document(
      server.channel(), lol_html_options(),
      "<a href=\"/about\">About us</a>");
  require(outcome.success, "lol-html collection succeeds: " + outcome.error);
  require(outcome.document.groups_size() == 1 &&
              outcome.document.groups(0).name() == "links" &&
              outcome.document.groups(0).parent().ref() == "#/body",
          "matches fold into one group per rule, parented to the body");
  require(outcome.document.texts_size() == 2 &&
              outcome.document.texts(0).text().base().text() ==
                  "<a href=\"/about\">" &&
              outcome.document.texts(1).text().base().text() == "About us",
          "the element match and its text fold in arrival order");
  require(outcome.document.texts(0).text().base().parent().ref() == "#/groups/0" &&
              outcome.document.groups(0).children_size() == 2,
          "folded items parent onto their rule's group reciprocally");
  require(outcome.document.texts(0).text().base().source(0).collector().collector() ==
              "lol-html",
          "folded items carry the lol-html collector source");
  const auto& anchor = outcome.document.texts(0).text().base();
  require(anchor.spans_size() == 1 && anchor.spans(0).hyperlink() == "/about" &&
              anchor.spans(0).range().start() == 9 &&
              anchor.spans(0).range().end() == 15,
          "the typed href becomes a hyperlink run over its own characters");
  require(anchor.hyperlink() == "/about",
          "the first link also fills the item's primary hyperlink slot");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] == "rule 'headings' matched nothing",
          "a zero-match rule surfaces as a warning");
}

void verify_lol_html_captures_page_identity() {
  FakeLolHtmlService service(FakeLolHtmlService::Mode::kPageIdentity);
  ServerFixture server(&service);
  const auto outcome = grparse::collect_lol_html_document(
      server.channel(), lol_html_options(), "<html lang=\"en-GB\">");
  require(outcome.success, "lol-html collection succeeds: " + outcome.error);
  require(outcome.document.origin().web().canonical_uri() ==
              "https://example.com/canonical",
          "a rel=canonical link reaches the web provenance, tokens beside it "
          "notwithstanding");
  require(outcome.document.source_meta().language() == "en-GB",
          "the html lang attribute becomes the document's declared language");
  require(outcome.document.source_meta().title() == "Na\xC3\xAFve Example" &&
              outcome.document.name() == "Na\xC3\xAFve Example",
          "the title element's text names the document");
  require(outcome.document.meta_tags_size() == 3 &&
              outcome.document.meta_tags(0).name() == "description" &&
              outcome.document.meta_tags(0).content() == "A na\xC3\xAFve page" &&
              outcome.document.meta_tags(1).name() == "og:title" &&
              outcome.document.meta_tags(2).name() == "title" &&
              outcome.document.meta_tags(2).content() == "Na\xC3\xAFve Example",
          "meta pairs land under whichever key spelling the page wrote, and "
          "the title lands beside them");

  // The anchor's pseudo-tag: `<a title="naïve ☃" href="/naïve">`. The href
  // value spans code points 25 to 31; a byte count would say 28 to 35.
  const auto& anchor = outcome.document.texts(6).text().base();
  require(anchor.text() ==
              "<a title=\"na\xC3\xAFve \xE2\x98\x83\" href=\"/na\xC3\xAFve\">",
          "the anchor folds as its verbatim pseudo-tag");
  require(anchor.spans_size() == 1 && anchor.spans(0).hyperlink() == "/na\xC3\xAFve" &&
              anchor.spans(0).link_title() == "na\xC3\xAFve \xE2\x98\x83" &&
              anchor.spans(0).range().start() == 25 &&
              anchor.spans(0).range().end() == 31,
          "hyperlink runs are code-point ranges, unshifted by a multi-byte "
          "attribute value before them, and carry the link title");
}

class FullApiLolHtmlService final : public lolv1::LolHtmlService::Service {
 public:
  explicit FullApiLolHtmlService(bool raw_chunks) : raw_chunks_(raw_chunks) {}

  grpc::Status Extract(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<lolv1::ExtractResponse, lolv1::ExtractRequest>*
          stream) override {
    lolv1::ExtractRequest request;
    while (stream->Read(&request)) {
    }

    lolv1::ExtractResponse event;
    event.mutable_started()->set_rule_count(3);
    event.mutable_started()->set_encoding("UTF-8");
    stream->Write(event);
    event.Clear();

    if (raw_chunks_) {
      auto* el = event.mutable_element();
      el->set_rule_id("body");
      el->set_tag_name("p");
      el->set_tag_name_raw("P");
      el->set_namespace_(lolv1::NAMESPACE_HTML);
      el->set_can_have_content(true);
      stream->Write(event);
      event.Clear();

      auto* t1 = event.mutable_text();
      t1->set_rule_id("body");
      t1->set_text("Tom &amp; ");
      t1->set_text_type(lolv1::TEXT_TYPE_DATA);
      t1->set_last_in_node(false);
      t1->mutable_span()->set_start(3);
      t1->mutable_span()->set_end(13);
      stream->Write(event);
      event.Clear();

      auto* t2 = event.mutable_text();
      t2->set_rule_id("body");
      t2->set_text("Jerry &#x2603;");
      t2->set_text_type(lolv1::TEXT_TYPE_DATA);
      t2->set_last_in_node(false);
      t2->mutable_span()->set_start(13);
      t2->mutable_span()->set_end(27);
      stream->Write(event);
      event.Clear();

      // lol_html frequently closes a text node with an empty final chunk.
      auto* t3 = event.mutable_text();
      t3->set_rule_id("body");
      t3->set_text("");
      t3->set_text_type(lolv1::TEXT_TYPE_DATA);
      t3->set_last_in_node(true);
      stream->Write(event);
      event.Clear();

      auto* end = event.mutable_end_tag();
      end->set_rule_id("body");
      end->set_name("p");
      end->set_name_raw("P");
      end->mutable_span()->set_start(27);
      end->mutable_span()->set_end(31);
      stream->Write(event);
      event.Clear();

      auto* done = event.mutable_finished();
      done->set_bytes_parsed(31);
      (*done->mutable_matches_by_rule())["body"] = 1;
      stream->Write(event);
      return grpc::Status::OK;
    }

    // 1. DoctypeFound with name, public_id, system_id, and span.
    auto* dt = event.mutable_doctype();
    dt->set_rule_id("doc");
    dt->set_name("html");
    dt->set_public_id("-//W3C//DTD XHTML 1.0 Strict//EN");
    dt->set_system_id("http://www.w3.org/TR/xhtml1/DTD/xhtml1-strict.dtd");
    dt->mutable_span()->set_start(0);
    dt->mutable_span()->set_end(109);
    stream->Write(event);
    event.Clear();

    // 2. CommentFound with span.
    auto* cm = event.mutable_comment();
    cm->set_rule_id("doc");
    cm->set_text(" header note ");
    cm->mutable_span()->set_start(110);
    cm->mutable_span()->set_end(130);
    stream->Write(event);
    event.Clear();

    // 3. Meta tags: charset, author, generator, keywords, subject, content-language.
    auto write_meta = [&](const std::vector<std::pair<std::string, std::string>>& attrs) {
      lolv1::ExtractResponse m;
      auto* el = m.mutable_element();
      el->set_rule_id("meta");
      el->set_tag_name("meta");
      el->set_namespace_(lolv1::NAMESPACE_HTML);
      el->set_can_have_content(false);
      for (const auto& [k, v] : attrs) {
        auto* a = el->add_attributes();
        a->set_name(k);
        a->set_value(v);
      }
      stream->Write(m);
    };
    write_meta({{"charset", "utf-8"}});
    write_meta({{"name", "Author"}, {"content", "Ada Lovelace"}});
    write_meta({{"name", "generator"}, {"content", "Hugo 0.135"}});
    write_meta({{"name", "keywords"}, {"content", "html, streaming, parser"}});
    write_meta({{"name", "subject"}, {"content", "Web Parsing"}});
    write_meta({{"http-equiv", "Content-Language"}, {"content", "en-US"}});

    // 4. SVG foreign-namespace element with case-sensitive tag/attribute names,
    // self_closing = true, element span, and attribute name/value spans.
    auto* svg = event.mutable_element();
    svg->set_rule_id("svg");
    svg->set_tag_name("lineargradient");
    svg->set_tag_name_raw("linearGradient");
    svg->set_namespace_(lolv1::NAMESPACE_SVG);
    svg->set_self_closing(true);
    svg->set_can_have_content(false);
    svg->mutable_span()->set_start(200);
    svg->mutable_span()->set_end(244);
    auto* vb = svg->add_attributes();
    vb->set_name("gradientunits");
    vb->set_name_raw("gradientUnits");
    vb->set_value("userSpaceOnUse");
    vb->mutable_name_span()->set_start(216);
    vb->mutable_name_span()->set_end(229);
    vb->mutable_value_span()->set_start(231);
    vb->mutable_value_span()->set_end(245);
    stream->Write(event);
    event.Clear();

    // 5. JSON-LD <script type="application/ld+json; charset=utf-8"> + TEXT_TYPE_SCRIPT_DATA + EndTagFound.
    auto* script = event.mutable_element();
    script->set_rule_id("ld");
    script->set_tag_name("script");
    script->set_tag_name_raw("SCRIPT");
    script->set_namespace_(lolv1::NAMESPACE_HTML);
    script->set_can_have_content(true);
    auto* stype = script->add_attributes();
    stype->set_name("type");
    stype->set_name_raw("TYPE");
    stype->set_value("application/ld+json; charset=utf-8");
    stream->Write(event);
    event.Clear();

    auto* ld_text = event.mutable_text();
    ld_text->set_rule_id("ld");
    ld_text->set_text("  {\"@context\":\"https://schema.org\",\"@type\":\"Article\"}  ");
    ld_text->set_text_type(lolv1::TEXT_TYPE_SCRIPT_DATA);
    ld_text->set_last_in_node(true);
    ld_text->mutable_span()->set_start(300);
    ld_text->mutable_span()->set_end(355);
    stream->Write(event);
    event.Clear();

    auto* script_end = event.mutable_end_tag();
    script_end->set_rule_id("ld");
    script_end->set_name("script");
    script_end->set_name_raw("SCRIPT");
    script_end->mutable_span()->set_start(355);
    script_end->mutable_span()->set_end(364);
    stream->Write(event);
    event.Clear();

    // Text arriving on rule "ld" after EndTagFound must no longer be treated as script data.
    auto* trailing = event.mutable_text();
    trailing->set_rule_id("ld");
    trailing->set_text("outside script");
    trailing->set_text_type(lolv1::TEXT_TYPE_DATA);
    trailing->set_last_in_node(true);
    stream->Write(event);
    event.Clear();

    auto* done = event.mutable_finished();
    done->set_bytes_parsed(512);
    done->set_bailed_out(true);
    done->set_bail_out_reason("budget reached");
    (*done->mutable_matches_by_rule())["doc"] = 2;
    (*done->mutable_matches_by_rule())["meta"] = 6;
    (*done->mutable_matches_by_rule())["svg"] = 1;
    (*done->mutable_matches_by_rule())["ld"] = 1;
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  bool raw_chunks_;
};

void verify_lol_html_folds_full_api_surface() {
  FullApiLolHtmlService service(/*raw_chunks=*/false);
  ServerFixture server(&service);
  const auto outcome = grparse::collect_lol_html_document(
      server.channel(), lol_html_options(), "<!DOCTYPE html>");
  require(outcome.success, "full lol-html API collection succeeds: " + outcome.error);

  // The encoding the peer decoded the page with is a fact about the source:
  // it has a typed home on the origin and rides no value map.
  require(outcome.document.origin().has_source_encoding() &&
              outcome.document.origin().source_encoding() == "UTF-8",
          "ExtractStarted.encoding lands in origin.source_encoding: " +
              outcome.document.origin().ShortDebugString());
  require(!outcome.document.body().meta().custom_fields().contains("lol_html.encoding"),
          "the encoding rides no custom field");

  // Doctype with public_id, system_id, and byte span.
  const auto& dt = outcome.document.texts(0).text().base();
  require(dt.text() ==
              "<!DOCTYPE html PUBLIC \"-//W3C//DTD XHTML 1.0 Strict//EN\" "
              "\"http://www.w3.org/TR/xhtml1/DTD/xhtml1-strict.dtd\">",
          "DoctypeFound renders name, public_id, and system_id");
  require(dt.prov_size() == 1 && dt.prov(0).byte_range().start() == 0 &&
              dt.prov(0).byte_range().end() == 109 &&
              dt.prov(0).charspan().end() == static_cast<int32_t>(dt.text().size()),
          "DoctypeFound span lands in ProvenanceItem.byte_range");

  // Comment with byte span.
  const auto& cm = outcome.document.texts(1).text().base();
  require(cm.text() == "<!-- header note -->" && cm.prov_size() == 1 &&
              cm.prov(0).byte_range().start() == 110 &&
              cm.prov(0).byte_range().end() == 130,
          "CommentFound span lands in ProvenanceItem.byte_range");

  // Promoted DocumentMeta and WebMeta fields from <meta>.
  const auto& sm = outcome.document.source_meta();
  require(sm.authors_size() == 1 && sm.authors(0) == "Ada Lovelace",
          "meta author populates source_meta.authors");
  require(sm.generator() == "Hugo 0.135",
          "meta generator populates source_meta.generator");
  require(sm.keywords_size() == 3 && sm.keywords(0) == "html" &&
              sm.keywords(1) == "streaming" && sm.keywords(2) == "parser",
          "meta keywords split into source_meta.keywords");
  require(sm.subject() == "Web Parsing",
          "meta subject populates source_meta.subject");
  require(sm.language() == "en-US" &&
              outcome.document.origin().web().content_language() == "en-US",
          "meta http-equiv Content-Language populates source_meta.language and web.content_language");
  require(outcome.document.meta_tags_size() == 6 &&
              outcome.document.meta_tags(0).name() == "charset" &&
              outcome.document.meta_tags(0).content() == "utf-8",
          "meta charset is captured alongside name/property/http-equiv pairs");

  // Foreign-namespace SVG element with raw casing, self_closing, and attribute spans.
  const auto& svg = outcome.document.texts(8).text().base();
  require(svg.text() == "<linearGradient gradientUnits=\"userSpaceOnUse\"/>" &&
              svg.orig() == "<linearGradient gradientUnits=\"userSpaceOnUse\"/>",
          "SVG foreign element preserves raw tag/attribute casing and self-closing syntax");
  require(svg.source_element_name() == "linearGradient" &&
              svg.source_namespace() == "http://www.w3.org/2000/svg",
          "SVG element stamps source_element_name and source_namespace");
  require(svg.prov_size() == 3 &&
              svg.prov(0).byte_range().start() == 200 &&
              svg.prov(0).byte_range().end() == 244 &&
              svg.prov(1).byte_range().start() == 216 &&
              svg.prov(1).charspan().start() == 16 &&
              svg.prov(1).charspan().end() == 29 &&
              svg.prov(2).byte_range().start() == 231 &&
              svg.prov(2).charspan().start() == 31 &&
              svg.prov(2).charspan().end() == 45,
          "element span, attribute name_span, and value_span map to ProvenanceItems");

  // HTML <SCRIPT TYPE="..."> normalizes text while keeping raw casing in orig.
  const auto& script_open = outcome.document.texts(9).text().base();
  require(script_open.text() ==
              "<script type=\"application/ld+json; charset=utf-8\">" &&
              script_open.orig() ==
                  "<SCRIPT TYPE=\"application/ld+json; charset=utf-8\">" &&
              script_open.source_element_name() == "script" &&
              script_open.source_namespace() == "http://www.w3.org/1999/xhtml",
          "HTML element normalizes text, keeps raw casing in orig, and stamps XHTML namespace");

  // JSON-LD text node stamps source_element_name, byte_range, and structured_data.
  const auto& ld_node = outcome.document.texts(10).text().base();
  require(ld_node.source_element_name() == "script" &&
              ld_node.source_namespace() == "http://www.w3.org/1999/xhtml" &&
              ld_node.prov_size() == 1 &&
              ld_node.prov(0).byte_range().start() == 300 &&
              ld_node.prov(0).byte_range().end() == 355,
          "text node inherits active element origin and records its byte span");
  // The script is decoded: the entry names the dialect, the vocabulary and
  // the one thing the block describes, and points at the item that holds
  // the script's text. It carries no JSON text of its own.
  docv1::StructuredData expected_ld;
  expected_ld.set_dialect(docv1::STRUCTURED_DATA_KIND_JSON_LD);
  expected_ld.add_contexts("https://schema.org");
  expected_ld.set_item_ref(ld_node.self_ref());
  expected_ld.add_items()->add_types("Article");
  require(outcome.document.structured_data_size() == 1 &&
              google::protobuf::util::MessageDifferencer::Equals(
                  outcome.document.structured_data(0), expected_ld),
          "the JSON-LD script is decoded into typed items: " +
              (outcome.document.structured_data_size() == 1
                   ? outcome.document.structured_data(0).ShortDebugString()
                   : std::string("no single entry")));

  // EndTagFound folds as closing tag and clears active element state.
  const auto& script_close = outcome.document.texts(11).text().base();
  require(script_close.text() == "</script>" &&
              script_close.orig() == "</SCRIPT>" &&
              script_close.source_element_name() == "script" &&
              script_close.source_namespace() == "http://www.w3.org/1999/xhtml" &&
              script_close.prov_size() == 1 &&
              script_close.prov(0).byte_range().start() == 355 &&
              script_close.prov(0).byte_range().end() == 364,
          "EndTagFound folds with normalized text, raw orig, element origin, and byte span");

  const auto& after_close = outcome.document.texts(12).text().base();
  require(!after_close.has_source_element_name() &&
              outcome.document.structured_data_size() == 1,
          "EndTagFound clears the active element on the rule");

  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] ==
                  "bailed out before the end of the document after 512 bytes: budget reached",
          "bail-out warning reports bytes_parsed");
}

void verify_lol_html_reassembles_raw_text_chunks() {
  FullApiLolHtmlService service(/*raw_chunks=*/true);
  ServerFixture server(&service);
  auto options = lol_html_options();
  options->set_raw_text_chunks(true);
  const auto outcome = grparse::collect_lol_html_document(
      server.channel(), options, "<P>Tom &amp; Jerry &#x2603;</P>");
  require(outcome.success, "raw_text_chunks collection succeeds: " + outcome.error);
  require(outcome.document.texts_size() == 3,
          "open tag, reassembled text node (empty final chunk dropped), and end tag");
  const auto& text = outcome.document.texts(1).text().base();
  require(text.text() == "Tom & Jerry \xE2\x98\x83" &&
              text.orig() == "Tom &amp; Jerry &#x2603;",
          "raw text chunks reassemble until last_in_node, decoding entities in text and keeping raw in orig");
  require(text.prov_size() == 1 &&
              text.prov(0).byte_range().start() == 3 &&
              text.prov(0).byte_range().end() == 27,
          "reassembled raw text chunks merge their byte span from first to last fragment");
  require(text.source_element_name() == "p" &&
              text.source_namespace() == "http://www.w3.org/1999/xhtml",
          "reassembled text node inherits the enclosing element's name and namespace");
}

class IdentityLolHtmlService final : public lolv1::LolHtmlService::Service {
 public:
  grpc::Status Extract(grpc::ServerContext*,
      grpc::ServerReaderWriter<lolv1::ExtractResponse, lolv1::ExtractRequest>* stream) override {
    lolv1::ExtractRequest request;
    while (stream->Read(&request)) {}
    const auto element = [&](uint64_t ordinal, uint32_t open, const std::string& tag) {
      lolv1::ExtractResponse event;
      auto* el = event.mutable_element();
      el->set_rule_id("links");
      el->set_match_ordinal(ordinal);
      el->set_open_matches(open);
      el->set_tag_name(tag);
      el->set_tag_name_raw(tag);
      el->set_namespace_(lolv1::NAMESPACE_HTML);
      el->set_can_have_content(tag != "img");
      if (tag == "a") {
        auto* attr = el->add_attributes();
        attr->set_name("href");
        attr->set_name_raw("HREF");
        attr->set_value("/about");
        attr->set_value_present(true);
        attr = el->add_attributes();
        attr->set_name("disabled");
        attr->set_name_raw("DISABLED");
        attr->set_value_present(false);
        attr->mutable_name_span()->set_start(3);
        attr->mutable_name_span()->set_end(11);
        attr = el->add_attributes();
        attr->set_name("data-empty");
        attr->set_value_present(true);
        attr->mutable_name_span()->set_start(12);
        attr->mutable_name_span()->set_end(22);
        attr->mutable_value_span()->set_start(24);
        attr->mutable_value_span()->set_end(24);
      }
      if (tag == "img") {
        auto* attr = el->add_attributes();
        attr->set_name("alt");
        attr->set_value("An image");
        attr->set_value_present(true);
      }
      stream->Write(event);
    };
    const auto text = [&](uint64_t ordinal, const std::string& value, bool last,
                           lolv1::TextType type = lolv1::TEXT_TYPE_DATA) {
      lolv1::ExtractResponse event;
      auto* node = event.mutable_text();
      node->set_rule_id("links");
      node->set_match_ordinal(ordinal);
      node->set_text(value);
      node->set_last_in_node(last);
      node->set_text_type(type);
      stream->Write(event);
    };
    const auto end = [&](uint64_t ordinal, const std::string& name) {
      lolv1::ExtractResponse event;
      event.mutable_end_tag()->set_rule_id("links");
      event.mutable_end_tag()->set_match_ordinal(ordinal);
      event.mutable_end_tag()->set_name(name);
      stream->Write(event);
    };
    element(1, 0, "a");
    text(1, "Abo", false);
    element(2, 1, "a");
    text(2, "Nested", true);
    // Delivery names the enclosing instance, rather than whichever match
    // happened to arrive most recently on the same rule.
    text(1, "ut &am", false);
    text(1, "p; us", true);
    end(2, "a");
    end(1, "a");
    element(3, 0, "title");
    text(3, "A ti", false, lolv1::TEXT_TYPE_RCDATA);
    element(4, 1, "img");
    text(3, "tle &copy;", true, lolv1::TEXT_TYPE_RCDATA);
    end(3, "title");
    element(5, 0, "script");
    text(5, "const x='&am", false, lolv1::TEXT_TYPE_SCRIPT_DATA);
    text(5, "p;';", true, lolv1::TEXT_TYPE_SCRIPT_DATA);
    end(5, "script");
    // Document-rule copy must not create a second body reading.
    lolv1::ExtractResponse duplicate;
    duplicate.mutable_text()->set_rule_id("document");
    duplicate.mutable_text()->set_text("About &amp; us");
    duplicate.mutable_text()->set_also_reported_by_rule(true);
    duplicate.mutable_text()->set_last_in_node(true);
    stream->Write(duplicate);
    lolv1::ExtractResponse event;
    event.mutable_finished()->set_bytes_parsed(300);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

void verify_lol_html_instance_identity_and_raw_nodes() {
  IdentityLolHtmlService service;
  ServerFixture server(&service);
  auto options = lol_html_options();
  options->set_raw_text_chunks(true);
  const auto outcome = grparse::collect_lol_html_document(server.channel(), options, "<a/>");
  require(outcome.success, "identity-aware lol-html parse succeeds: " + outcome.error);
  require(outcome.warnings.empty(), "valid identity-aware events produce no warnings");
  const docv1::TextItemBase* anchor = nullptr;
  const docv1::TextItemBase* nested = nullptr;
  bool script = false;
  bool image = false;
  int body_items = 0;
  for (const auto& item : outcome.document.texts()) {
    const auto& base = item.text().base();
    if (base.content_layer() == docv1::CONTENT_LAYER_FURNITURE) {
      require(base.label() == docv1::DOC_ITEM_LABEL_CODE && base.parent().ref() == "#/furniture",
              "tag transcripts are code in furniture");
      require(!base.text().contains("DISABLED=\"\""), "bare attributes gain no invented value");
      continue;
    }
    ++body_items;
    if (base.text() == "About & us") anchor = &base;
    if (base.text() == "Nested") nested = &base;
    script = script || base.text() == "const x='&amp;';";
    image = image || base.text() == "An image";
  }
  require(body_items == 5 && anchor && nested && script && image,
          "each match owns one visible item; raw script text stays verbatim and document copies drop");
  require(anchor->hyperlink() == "/about" && anchor->spans_size() == 1 &&
              anchor->spans(0).range().start() == 0 && anchor->spans(0).range().end() == 10,
          "anchor link range covers visible coalesced text");
  require(anchor->source_attributes_size() == 3 &&
              anchor->source_attributes(0).name_raw() == "HREF" &&
              anchor->source_attributes(1).has_name_span() &&
              !anchor->source_attributes(1).has_value_span() &&
              !anchor->source_attributes(1).value_present() &&
              !anchor->source_attributes(1).has_value() &&
              anchor->source_attributes(2).value_present() &&
              anchor->source_attributes(2).has_value() &&
              anchor->source_attributes(2).value().empty() &&
              anchor->source_attributes(2).value_span().start() == 24,
          "typed ordered attributes preserve bare vs explicit empty values and exact source spans");
  require(outcome.document.source_meta().title() == "A title ©",
          "title fragments retain their instance despite an unrelated element event");
  const auto group_index = [](const std::string& ref) { return std::stoi(ref.substr(9)); };
  const auto& nested_group = outcome.document.groups(group_index(nested->parent().ref()));
  require(nested_group.parent().ref() == anchor->parent().ref(),
          "nested match group is parented to the enclosing instance group");
}

// Three JSON-LD scripts: one that says something of every value shape, one
// that is not JSON, and one that defines its terms in an inline context.
constexpr std::string_view kArticleJsonLd = R"json({
  "@context": "https://schema.org",
  "@id": "https://example.org/a",
  "@type": "Article",
  "headline": "Parsing at scale",
  "author": {"@type": "Person", "name": "Ada"},
  "wordCount": 1200,
  "ratingValue": 4.5,
  "isAccessibleForFree": true,
  "about": ["search", {"@id": "https://example.org/topics/rag"}],
  "name": {"@value": "Analyse", "@language": "de"},
  "datePublished": {"@value": "2026-11-24", "@type": "Date"},
  "comment": null
})json";
constexpr std::string_view kBrokenJsonLd = R"json({"@type": "Article",})json";
constexpr std::string_view kInlineContextJsonLd =
    R"json({"@context": {"title": "http://purl.org/dc/terms/title"}, "@type": "Thing", "title": "T"})json";

class JsonLdLolHtmlService final : public lolv1::LolHtmlService::Service {
 public:
  grpc::Status Extract(grpc::ServerContext*,
      grpc::ServerReaderWriter<lolv1::ExtractResponse, lolv1::ExtractRequest>* stream) override {
    lolv1::ExtractRequest request;
    while (stream->Read(&request)) {}
    uint64_t ordinal = 0;
    for (const std::string_view block : {kArticleJsonLd, kBrokenJsonLd, kInlineContextJsonLd}) {
      ++ordinal;
      lolv1::ExtractResponse event;
      auto* el = event.mutable_element();
      el->set_rule_id("links");
      el->set_match_ordinal(ordinal);
      el->set_tag_name("script");
      el->set_tag_name_raw("script");
      el->set_namespace_(lolv1::NAMESPACE_HTML);
      el->set_can_have_content(true);
      auto* type = el->add_attributes();
      type->set_name("type");
      type->set_name_raw("type");
      type->set_value("application/ld+json");
      type->set_value_present(true);
      stream->Write(event);
      event.Clear();
      auto* node = event.mutable_text();
      node->set_rule_id("links");
      node->set_match_ordinal(ordinal);
      node->set_text(std::string(block));
      node->set_last_in_node(true);
      node->set_text_type(lolv1::TEXT_TYPE_SCRIPT_DATA);
      stream->Write(event);
      event.Clear();
      event.mutable_end_tag()->set_rule_id("links");
      event.mutable_end_tag()->set_match_ordinal(ordinal);
      event.mutable_end_tag()->set_name("script");
      stream->Write(event);
    }
    lolv1::ExtractResponse event;
    event.mutable_finished()->set_bytes_parsed(900);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

// A JSON-LD script is machine-readable data, so it reaches the document as
// typed items a consumer reads without parsing JSON, and a block that
// cannot be decoded says so with a typed warning on the item that holds
// its text.
void verify_lol_html_decodes_json_ld() {
  JsonLdLolHtmlService service;
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_lol_html_document(server.channel(), lol_html_options(), "<script/>");
  require(outcome.success, "lol-html collection with JSON-LD succeeds: " + outcome.error);
  const auto ref_of = [&](std::string_view text) {
    for (const auto& item : outcome.document.texts()) {
      if (item.text().base().text() == text) return item.text().base().self_ref();
    }
    return std::string("(no item holds the script text)");
  };
  require(outcome.document.structured_data_size() == 3,
          "each JSON-LD script is one structured data entry, got " +
              std::to_string(outcome.document.structured_data_size()));

  docv1::StructuredData article;
  article.set_dialect(docv1::STRUCTURED_DATA_KIND_JSON_LD);
  article.add_contexts("https://schema.org");
  article.set_item_ref(ref_of(kArticleJsonLd));
  auto* item = article.add_items();
  item->set_id("https://example.org/a");
  item->add_types("Article");
  const auto property = [&](const char* name) {
    auto* added = item->add_properties();
    added->set_name(name);
    return added;
  };
  property("headline")->add_values()->set_text("Parsing at scale");
  auto* author = property("author")->add_values()->mutable_item();
  author->add_types("Person");
  auto* author_name = author->add_properties();
  author_name->set_name("name");
  author_name->add_values()->set_text("Ada");
  property("wordCount")->add_values()->set_integer(1200);
  property("ratingValue")->add_values()->set_number(4.5);
  property("isAccessibleForFree")->add_values()->set_boolean(true);
  auto* about = property("about");
  about->add_values()->set_text("search");
  about->add_values()->set_reference("https://example.org/topics/rag");
  auto* name = property("name")->add_values();
  name->set_text("Analyse");
  name->set_language("de");
  auto* published = property("datePublished")->add_values();
  published->set_text("2026-11-24");
  published->set_datatype("Date");
  property("comment");  // Stated with no value: the name stays, no value does.
  require(google::protobuf::util::MessageDifferencer::Equals(
              outcome.document.structured_data(0), article),
          "every value shape of the block is a typed value: " +
              outcome.document.structured_data(0).ShortDebugString());

  docv1::StructuredData broken;
  broken.set_dialect(docv1::STRUCTURED_DATA_KIND_JSON_LD);
  broken.set_item_ref(ref_of(kBrokenJsonLd));
  require(google::protobuf::util::MessageDifferencer::Equals(
              outcome.document.structured_data(1), broken),
          "a block that is not JSON keeps its entry and has no items: " +
              outcome.document.structured_data(1).ShortDebugString());

  docv1::StructuredData inline_context;
  inline_context.set_dialect(docv1::STRUCTURED_DATA_KIND_JSON_LD);
  inline_context.set_item_ref(ref_of(kInlineContextJsonLd));
  auto* thing = inline_context.add_items();
  thing->add_types("Thing");
  auto* title = thing->add_properties();
  title->set_name("title");
  title->add_values()->set_text("T");
  require(google::protobuf::util::MessageDifferencer::Equals(
              outcome.document.structured_data(2), inline_context),
          "a block with an inline context keeps its items under the names it wrote: " +
              outcome.document.structured_data(2).ShortDebugString());

  std::string seen;
  for (const grparse::Warning& warning : outcome.warnings) seen += "[" + warning.message + "]";
  require(outcome.warnings.size() == 2, "the two blocks that lost something each warn: " + seen);
  require(outcome.warnings[0].code == docv1::WARNING_CODE_STRUCTURED_DATA_NOT_DECODED &&
              outcome.warnings[0].item_ref == ref_of(kBrokenJsonLd),
          "the block that is not JSON is named by a typed warning on its item: " + seen);
  require(outcome.warnings[1].code == docv1::WARNING_CODE_SOURCE_CONSTRUCT_UNMAPPED &&
              outcome.warnings[1].item_ref == ref_of(kInlineContextJsonLd) &&
              outcome.warnings[1].count == uint64_t{1},
          "the inline context that is not decoded is named too: " + seen);
}

void verify_lol_html_without_rules_never_dials() {
  const auto outcome =
      grparse::collect_lol_html_document(nullptr, std::nullopt, "<p>hi</p>");
  require(!outcome.success && outcome.code == grpc::StatusCode::INVALID_ARGUMENT &&
              outcome.error.contains("lol_html_options"),
          "missing lol_html_options degrades before dialing");
}

void verify_lol_html_in_band_error_is_terminal() {
  FakeLolHtmlService service(FakeLolHtmlService::Mode::kError);
  ServerFixture server(&service);
  const auto outcome = grparse::collect_lol_html_document(
      server.channel(), lol_html_options(), "<select><xmp><script>");
  require(!outcome.success && outcome.code == grpc::StatusCode::INVALID_ARGUMENT &&
              outcome.error.contains("PARSE_ERROR_CODE_PARSING_AMBIGUITY"),
          "the in-band terminal error fails the outcome with its typed code");
}

// ---- fastwarc --------------------------------------------------------------

// The fastwarc wire, like lol-html's, carries no document event and no
// terminal status: the fake serves canned record events and the assertions
// land on the client's own fold.
class FakeWarcService final : public warcv1::WarcService::Service {
 public:
  enum class Mode {
    kOk,
    kFramingError,
    kFramingErrorWithoutPosition,
    kNotAnArchive,
    kPayloadReadError,
    kTransportError,
    kTransportErrorMidStream,
    kTruncated,
    kCharsets,
    kContentEncoded,
    kRequestBeforeResponse
  };
  explicit FakeWarcService(Mode mode) : mode_(mode) {}

  grpc::Status ParseWarc(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<warcv1::ParseWarcResponse, warcv1::ParseWarcRequest>*
          stream) override {
    warcv1::ParseWarcRequest request;
    warcv1::ParseWarcConfig config;
    std::string bytes;
    while (stream->Read(&request)) {
      if (request.has_config()) {
        config = request.config();
      } else {
        bytes += request.chunk();
      }
    }
    if (!config.parse_http() || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake fastwarc expects http parsing and archive bytes");
    }
    // The fold leaves Content-Encoding bodies stored. Content decoding on
    // the request would hide that path, so the fake refuses it.
    if (config.decode_http_payload() == warcv1::AUTO_DECODE_CONTENT_ENCODING ||
        config.decode_http_payload() == warcv1::AUTO_DECODE_ALL) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake fastwarc expects content encodings left stored");
    }
    if (mode_ == Mode::kTransportError) {
      return grpc::Status(grpc::StatusCode::INTERNAL, "socket went away");
    }
    std::vector<warcv1::ParseWarcResponse> out;
    warcv1::ParseWarcResponse event;
    if (mode_ == Mode::kNotAnArchive) {
      // Bytes with no WARC framing at all, as fastwarc-grpc answers them:
      // one non-recoverable error with no position, then a clean end.
      auto* fatal = event.mutable_record_error();
      fatal->set_stream_pos(0);
      fatal->set_recoverable(false);
      fatal->set_message("invalid WARC version line");
      out.push_back(event);
      return send(*stream, out, config.response_batch_size());
    }
    if (mode_ == Mode::kPayloadReadError) {
      // The contract's mid-record failure: the error arrives inside the
      // record's sequence, and the record_end that follows reports the bytes
      // streamed before it.
      auto* start = event.mutable_record_start()->mutable_metadata();
      start->set_record_type(warcv1::WARC_RECORD_TYPE_RESOURCE);
      start->set_stream_pos(4096);
      start->set_content_length(23);
      out.push_back(event);
      event.Clear();
      event.mutable_payload_chunk()->set_data("half a pay");
      out.push_back(event);
      event.Clear();
      auto* fatal = event.mutable_record_error();
      fatal->set_stream_pos(4096);
      fatal->set_recoverable(false);
      fatal->set_message("failed to read record payload: unexpected end of file");
      out.push_back(event);
      event.Clear();
      event.mutable_record_end()->set_payload_length(10);
      out.push_back(event);
      return send(*stream, out, config.response_batch_size());
    }
    if (mode_ == Mode::kTruncated) {
      // One textual record past the 64 KiB fold cap, in two chunks.
      auto* start = event.mutable_record_start()->mutable_metadata();
      start->set_record_type(warcv1::WARC_RECORD_TYPE_RESPONSE);
      start->set_stream_pos(0);
      start->set_content_length(71680);
      start->set_is_http(true);
      start->set_http_content_type("text/plain");
      out.push_back(event);
      event.Clear();
      auto* chunk = event.mutable_payload_chunk();
      chunk->set_offset(0);
      chunk->set_data(std::string(65536, 'a'));
      out.push_back(event);
      event.Clear();
      chunk = event.mutable_payload_chunk();
      chunk->set_offset(65536);
      chunk->set_data(std::string(6144, 'b'));
      out.push_back(event);
      event.Clear();
      event.mutable_record_end()->set_payload_length(71680);
      out.push_back(event);
      return send(*stream, out, config.response_batch_size());
    }
    if (mode_ == Mode::kCharsets) {
      // Three payloads that are not UTF-8 as sent: GBK, declared latin-1,
      // and UTF-8 cut inside a character by the 64 KiB fold cap.
      const auto record = [&](const std::string& charset, const std::string& data,
                               uint64_t length) {
        auto* meta = event.mutable_record_start()->mutable_metadata();
        meta->set_record_type(warcv1::WARC_RECORD_TYPE_RESPONSE);
        meta->set_is_http(true);
        meta->set_http_parsed(true);
        meta->set_http_content_type("text/html");
        meta->set_http_charset(charset);
        meta->set_content_length(length);
        out.push_back(event);
        event.Clear();
        event.mutable_payload_chunk()->set_data(data);
        out.push_back(event);
        event.Clear();
        event.mutable_record_end()->set_payload_length(length);
        out.push_back(event);
        event.Clear();
      };
      record("gbk", "\xC4\xE3\xBA\xC3 ok", 7);
      record("ISO-8859-1", "caf\xE9", 4);
      record("utf-8", std::string(65535, 'a') + "\xC3\xA9", 65537);
      return send(*stream, out, config.response_batch_size());
    }
    if (mode_ == Mode::kContentEncoded) {
      // Two HTML responses as a crawler stored them: one body still gzip
      // compressed, as its Content-Encoding says, and one sent as it is.
      const auto record = [&](uint64_t position, const std::string& encoding,
                               const std::string& data) {
        auto* meta = event.mutable_record_start()->mutable_metadata();
        meta->set_record_type(warcv1::WARC_RECORD_TYPE_RESPONSE);
        meta->set_stream_pos(position);
        meta->set_is_http(true);
        meta->set_http_parsed(true);
        meta->set_http_content_type("text/html");
        meta->set_content_length(data.size());
        meta->mutable_http_headers()->set_status_line("HTTP/1.1 200 OK");
        add_header(meta->mutable_http_headers(), "Content-Type", "text/html");
        add_header(meta->mutable_http_headers(), "content-encoding", encoding);
        out.push_back(event);
        event.Clear();
        event.mutable_payload_chunk()->set_data(data);
        out.push_back(event);
        event.Clear();
        event.mutable_record_end()->set_payload_length(data.size());
        out.push_back(event);
        event.Clear();
      };
      // A gzip member's first bytes: magic, deflate, no flags, then data.
      record(0, "GZIP", std::string("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03\xcb\x48\xcd\xc9", 14));
      record(512, "identity", "<p>plain</p>");
      return send(*stream, out, config.response_batch_size());
    }
    if (mode_ == Mode::kRequestBeforeResponse) {
      // The request record precedes its response and declares the same
      // target: the fold must let the response supersede it.
      auto* asked = event.mutable_record_start()->mutable_metadata();
      asked->set_record_type(warcv1::WARC_RECORD_TYPE_REQUEST);
      asked->set_stream_pos(0);
      add_header(asked->mutable_warc_headers(), "WARC-Target-URI",
                 "https://example.com/page");
      out.push_back(event);
      event.Clear();
      event.mutable_record_end()->set_payload_length(0);
      out.push_back(event);
      event.Clear();
    }
    // The response record, with both lossless header blocks the server
    // transmits.
    auto* start = event.mutable_record_start()->mutable_metadata();
    start->set_record_type(warcv1::WARC_RECORD_TYPE_RESPONSE);
    start->set_stream_pos(0);
    start->set_content_length(23);
    start->set_is_http(true);
    start->set_http_parsed(true);
    start->set_http_content_type("text/html");
    start->set_record_id("<urn:uuid:test-1>");
    start->mutable_record_date()->set_seconds(1704164645);  // 2024-01-02T03:04:05Z
    auto* warc_headers = start->mutable_warc_headers();
    add_header(warc_headers, "WARC-Type", "response");
    add_header(warc_headers, "WARC-Target-URI", "https://example.com/page");
    add_header(warc_headers, "WARC-Payload-Digest", "sha1:PAYLOAD");
    add_header(warc_headers, "WARC-Block-Digest", "sha1:BLOCK");
    auto* http_headers = start->mutable_http_headers();
    http_headers->set_status_line("HTTP/1.1 200 OK");
    add_header(http_headers, "Content-Type", "text/html; charset=utf-8");
    add_header(http_headers, "Last-Modified", "Tue, 02 Jan 2024 03:00:00 GMT");
    add_header(http_headers, "Content-Language", "en-GB");
    add_header(http_headers, "ETag", "\"deadbeef\"");
    add_header(http_headers, "Server", "fake/1.0");
    out.push_back(event);
    event.Clear();
    auto* chunk = event.mutable_payload_chunk();
    chunk->set_offset(0);
    chunk->set_data("<html>hello");
    out.push_back(event);
    event.Clear();
    chunk = event.mutable_payload_chunk();
    chunk->set_offset(11);
    chunk->set_data(" warc</html>");
    out.push_back(event);
    event.Clear();
    event.mutable_record_end()->set_payload_length(23);
    out.push_back(event);
    event.Clear();
    if (mode_ == Mode::kRequestBeforeResponse) return send(*stream, out, config.response_batch_size());
    if (mode_ == Mode::kTransportErrorMidStream) {
      // The response record arrives whole, then the call dies.
      send(*stream, out, config.response_batch_size());
      return grpc::Status(grpc::StatusCode::INTERNAL, "socket went away");
    }
    auto* skipped = event.mutable_record_error();
    skipped->set_stream_pos(64);
    skipped->set_recoverable(true);
    skipped->set_message("bad http headers");
    out.push_back(event);
    event.Clear();
    if (mode_ == Mode::kFramingError || mode_ == Mode::kFramingErrorWithoutPosition) {
      // Terminal by contract: the server sends this last and ends OK. The
      // contract leaves the position zero when the parser exposes none.
      auto* fatal = event.mutable_record_error();
      fatal->set_stream_pos(mode_ == Mode::kFramingError ? 128 : 0);
      fatal->set_recoverable(false);
      fatal->set_message("warc framing lost");
      out.push_back(event);
      return send(*stream, out, config.response_batch_size());
    }
    // Second record: a warcinfo with no HTTP metadata and no target URI, so
    // it must not disturb the web provenance the response established.
    auto* meta = event.mutable_record_start()->mutable_metadata();
    meta->set_record_type(warcv1::WARC_RECORD_TYPE_WARCINFO);
    meta->set_stream_pos(100);
    meta->set_content_length(14);
    out.push_back(event);
    event.Clear();
    chunk = event.mutable_payload_chunk();
    chunk->set_offset(0);
    chunk->set_data("software: fake");
    out.push_back(event);
    event.Clear();
    event.mutable_record_end()->set_payload_length(14);
    out.push_back(event);
    return send(*stream, out, config.response_batch_size());
  }

 private:
  // Writes the canned events the way the server does: one per message, or
  // packed `batch_size` at a time into the batch arm when the client asked.
  static grpc::Status send(
      grpc::ServerReaderWriter<warcv1::ParseWarcResponse, warcv1::ParseWarcRequest>& stream,
      const std::vector<warcv1::ParseWarcResponse>& events, uint32_t batch_size) {
    if (batch_size == 0) {
      for (const auto& event : events) stream.Write(event);
      return grpc::Status::OK;
    }
    warcv1::ParseWarcResponse batch;
    for (const auto& event : events) {
      *batch.mutable_batch()->add_items() = event;
      if (static_cast<uint32_t>(batch.batch().items_size()) == batch_size) {
        stream.Write(batch);
        batch.Clear();
      }
    }
    if (batch.has_batch()) stream.Write(batch);
    return grpc::Status::OK;
  }

  static void add_header(warcv1::HeaderBlock* block, const std::string& name,
                         const std::string& value) {
    auto* field = block->add_fields();
    field->set_name(name);
    field->set_value(value);
  }

  Mode mode_;
};

// Answers while it reads, the way fastwarc-grpc does: every request chunk is
// echoed back as payload chunks before the next one is read, so a client
// that uploads everything before reading anything fills both directions'
// flow-control windows and stalls until the deadline.
class EchoingWarcService final : public warcv1::WarcService::Service {
 public:
  grpc::Status ParseWarc(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<warcv1::ParseWarcResponse, warcv1::ParseWarcRequest>*
          stream) override {
    warcv1::ParseWarcRequest request;
    warcv1::ParseWarcResponse event;
    auto* start = event.mutable_record_start()->mutable_metadata();
    start->set_record_type(warcv1::WARC_RECORD_TYPE_RESOURCE);
    start->set_stream_pos(0);
    if (!stream->Write(event)) return grpc::Status::OK;
    uint64_t offset = 0;
    while (stream->Read(&request)) {
      if (request.has_config()) continue;
      // Echo in 64 KiB payload chunks, like the real server's.
      for (size_t at = 0; at < request.chunk().size(); at += 65536) {
        event.Clear();
        auto* chunk = event.mutable_payload_chunk();
        chunk->set_offset(offset);
        chunk->set_data(request.chunk().substr(at, 65536));
        offset += chunk->data().size();
        if (!stream->Write(event)) return grpc::Status::OK;
      }
    }
    event.Clear();
    event.mutable_record_end()->set_payload_length(offset);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

void verify_fastwarc_streams_both_ways_without_deadlock() {
  EchoingWarcService service;
  ServerFixture server(&service);
  const std::string archive(48U * 1024U * 1024U, 'w');
  const auto started = std::chrono::steady_clock::now();
  const auto outcome = grparse::collect_fastwarc_document(
      server.channel(), archive, std::chrono::system_clock::now() + std::chrono::seconds{120});
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(outcome.success, "an echoing collector completes: " + outcome.error);
  require(outcome.document.groups_size() == 1, "the echoed record folds");
  require(elapsed < std::chrono::seconds{60},
          "the upload interleaves with the reads instead of waiting on the deadline");
}

// One record, then silence until the leg gives up.
class StallingWarcService final : public warcv1::WarcService::Service {
 public:
  grpc::Status ParseWarc(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<warcv1::ParseWarcResponse, warcv1::ParseWarcRequest>*
          stream) override {
    warcv1::ParseWarcRequest request;
    while (stream->Read(&request)) {
    }
    warcv1::ParseWarcResponse event;
    event.mutable_record_start()->mutable_metadata()->set_record_type(
        warcv1::WARC_RECORD_TYPE_WARCINFO);
    stream->Write(event);
    event.Clear();
    event.mutable_record_end()->set_payload_length(0);
    stream->Write(event);
    while (!context->IsCancelled()) {
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return grpc::Status::OK;
  }
};

// A leg cut off by its deadline is a failure, not a clipped archive: the
// records that made it are not known to be the whole archive.
void verify_fastwarc_deadline_is_a_failure() {
  StallingWarcService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_fastwarc_document(
      server.channel(), "WARC/1.0 fake bytes",
      std::chrono::system_clock::now() + std::chrono::milliseconds{500});
  require(!outcome.success && outcome.code == grpc::StatusCode::DEADLINE_EXCEEDED,
          "a deadline after some records fails the leg: " + outcome.error);
}

void verify_fastwarc_folds_records_and_warnings() {
  FakeWarcService service(FakeWarcService::Mode::kOk);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "WARC/1.0 fake bytes");
  require(outcome.success, "fastwarc collection succeeds: " + outcome.error);
  require(outcome.document.groups_size() == 2 &&
              outcome.document.groups(0).name() == "response @ 0" &&
              outcome.document.groups(0).parent().ref() == "#/body" &&
              outcome.document.groups(1).name() == "warcinfo @ 100",
          "records fold into one group per record, in stream order");
  const auto& texts = outcome.document.texts();
  require(texts.size() == 13, "every folded metadata and payload item lands");
  require(texts[0].text().base().text() == "warc-type: response" &&
              texts[0].text().base().parent().ref() == "#/groups/0" &&
              texts[0].text().base().source(0).collector().collector() == "fastwarc",
          "metadata items are source-tagged and parented to their record group");
  require(texts[2].text().base().text() == "record-id: <urn:uuid:test-1>",
          "the record id folds when declared");
  require(texts[3].text().base().text() == "record-date: 2024-01-02T03:04:05Z",
          "the record date folds as RFC 3339");
  require(texts[4].text().base().text() == "http-content-type: text/html",
          "the embedded HTTP content type folds");
  require(texts[5].text().base().text() == "content-length: 23" &&
              texts[6].text().base().text() == "payload-length: 23",
          "declared and streamed lengths fold");
  require(texts[7].text().base().text() == "<html>hello warc</html>",
          "payload chunks reassemble in offset order");
  require(outcome.document.groups(0).children_size() == 8,
          "the response group holds its items reciprocally");
  require(texts[8].text().base().text() == "warc-type: warcinfo" &&
              texts[12].text().base().text() == "software: fake",
          "a record with no HTTP metadata still folds its payload as text");
  require(outcome.warnings.size() == 1 &&
              outcome.warnings[0] ==
                  "record at stream offset 64 skipped: bad http headers",
          "a recoverable record error becomes a warning");
}

void verify_fastwarc_captures_web_provenance() {
  FakeWarcService service(FakeWarcService::Mode::kOk);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "WARC/1.0 fake bytes");
  require(outcome.success, "fastwarc collection succeeds: " + outcome.error);
  const auto& web = outcome.document.origin().web();
  require(web.target_uri() == "https://example.com/page",
          "WARC-Target-URI reaches the document's web provenance");
  require(web.crawl_time().seconds() == 1704164645 &&
              web.crawl_time_raw() == "2024-01-02T03:04:05Z",
          "the parsed WARC-Date lands typed, with the raw spelling beside it");
  require(web.http_status() == 200,
          "the status code parses out of the raw HTTP status line");
  require(web.content_language() == "en-GB",
          "the declared response language lands in its own field");
  const auto& headers = web.headers();
  require(headers.size() == 6, "only the selected response headers are kept");
  require(headers.at("content-type") == "text/html; charset=utf-8" &&
              headers.at("last-modified") == "Tue, 02 Jan 2024 03:00:00 GMT" &&
              headers.at("content-language") == "en-GB" &&
              headers.at("etag") == "\"deadbeef\"",
          "the selected response headers keep their values under lower-cased names");
  require(!headers.contains("server"),
          "a header nothing reads is not invented into the capture");
  require(headers.at("warc-payload-digest") == "sha1:PAYLOAD" &&
              headers.at("warc-block-digest") == "sha1:BLOCK",
          "the declared digests ride the header map under their WARC names");
}

void verify_fastwarc_response_supersedes_the_request_record() {
  FakeWarcService service(FakeWarcService::Mode::kRequestBeforeResponse);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "WARC/1.0 fake bytes");
  require(outcome.success, "fastwarc collection succeeds: " + outcome.error);
  const auto& web = outcome.document.origin().web();
  require(web.target_uri() == "https://example.com/page",
          "the request record's target holds until the response arrives");
  require(web.http_status() == 200 && web.headers().contains("etag"),
          "the response record supersedes the request record's provenance");
}

// The last warning of `outcome`, which must carry `code`.
grparse::Warning require_last_warning(const grparse::CollectorOutcome& outcome,
                                      docv1::WarningCode code, const std::string& what) {
  require(!outcome.warnings.empty(), what + ": no warning at all");
  const grparse::Warning& last = outcome.warnings.back();
  require(last.code == code,
          what + ": " + docv1::WarningCode_Name(last.code) + " \"" + last.message + "\"");
  return last;
}

void verify_fastwarc_framing_error_keeps_records() {
  FakeWarcService service(FakeWarcService::Mode::kFramingError);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "WARC/1.0 fake bytes");
  require(outcome.success && outcome.document.groups_size() == 1,
          "a non-recoverable framing error keeps the records already folded");
  require(outcome.warnings.size() == 2, "the skipped record and the lost framing both warn");
  const grparse::Warning truncated = require_last_warning(
      outcome, docv1::WARNING_CODE_ARCHIVE_TRUNCATED,
      "lost framing after a folded record is a typed truncation");
  require(truncated.bytes_kept == uint64_t{128} && !truncated.bytes_total.has_value(),
          "the offset the framing was lost at is typed, and the archive's size is not known");
  require(truncated.message.contains("warc framing lost"),
          "the service's own words stay in the message");
}

// fastwarc-grpc reports a framing error at position zero: its parser exposes
// no offset there. A zero after a folded record is "not known", never "kept
// nothing".
void verify_fastwarc_framing_error_without_a_position_states_no_offset() {
  FakeWarcService service(FakeWarcService::Mode::kFramingErrorWithoutPosition);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "WARC/1.0 fake bytes");
  require(outcome.success && outcome.document.groups_size() == 1,
          "the record before the lost framing is kept");
  const grparse::Warning truncated = require_last_warning(
      outcome, docv1::WARNING_CODE_ARCHIVE_TRUNCATED,
      "lost framing after a folded record is a typed truncation");
  require(!truncated.bytes_kept.has_value() && !truncated.bytes_total.has_value(),
          "an offset the service did not report is not stated");
}

// Bytes that are no archive at all end the stream OK after one framing
// error. Nothing was read, so there is no document to hand back.
void verify_fastwarc_lost_framing_without_records_is_a_failure() {
  FakeWarcService service(FakeWarcService::Mode::kNotAnArchive);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "these bytes are no archive");
  require(!outcome.success,
          "an archive that framed no record at all is not an empty success");
  require(outcome.code == grpc::StatusCode::INVALID_ARGUMENT,
          "the bytes are what failed, so the leg says INVALID_ARGUMENT");
  require(outcome.error.contains("invalid WARC version line"),
          "the service's framing error is the failure's message: " + outcome.error);
}

// A payload that could not be read to its end closes its record and ends
// the stream: the record keeps the bytes that arrived and the archive is
// typed as cut at that record.
void verify_fastwarc_payload_read_failure_keeps_the_open_record() {
  FakeWarcService service(FakeWarcService::Mode::kPayloadReadError);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "WARC/1.0 fake bytes");
  require(outcome.success && outcome.document.groups_size() == 1,
          "the record whose payload failed part way is folded: " + outcome.error);
  const auto& last_text = outcome.document.texts(outcome.document.texts_size() - 1);
  require(last_text.text().base().text() == "half a pay",
          "the payload bytes that arrived before the failure are kept");
  const grparse::Warning truncated = require_last_warning(
      outcome, docv1::WARNING_CODE_ARCHIVE_TRUNCATED,
      "a payload read failure ends the archive there, typed");
  require(truncated.bytes_kept == uint64_t{4096},
          "the cut is at the record whose payload failed");
}

void verify_fastwarc_transport_failure_without_records() {
  FakeWarcService service(FakeWarcService::Mode::kTransportError);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "WARC/1.0 fake bytes");
  require(!outcome.success && outcome.code == grpc::StatusCode::UNAVAILABLE,
          "a transport failure before any record is a failed outcome");
  require(outcome.error.contains("socket went away"),
          "the transport message survives");
}

// The records that arrived before the call died are kept, and the caller is
// told in a typed warning that the stream did not reach its end.
void verify_fastwarc_transport_failure_after_records_is_typed() {
  FakeWarcService service(FakeWarcService::Mode::kTransportErrorMidStream);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "WARC/1.0 fake bytes");
  require(outcome.success && outcome.document.groups_size() == 1,
          "the record that arrived before the failure is kept: " + outcome.error);
  const grparse::Warning incomplete = require_last_warning(
      outcome, docv1::WARNING_CODE_COLLECTOR_STREAM_INCOMPLETE,
      "a stream that failed after records is typed as incomplete");
  require(incomplete.message.contains("socket went away"),
          "the transport message stays in the warning");
}

// The cut is a typed warning on the payload's item. The text itself is the
// kept prefix and nothing else: a sentence about the cut inside it would be
// chunked and embedded as if the page had said it.
void verify_fastwarc_truncates_payload_text() {
  FakeWarcService service(FakeWarcService::Mode::kTruncated);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "WARC/1.0 fake bytes");
  require(outcome.success && outcome.document.groups_size() == 1,
          "the oversized record still folds");
  const auto& payload_item = outcome.document.texts(5).text().base();
  require(payload_item.text() == std::string(65536, 'a') &&
              payload_item.orig() == payload_item.text(),
          "the payload folds to the 64 KiB cap and holds nothing but the payload");
  for (const auto& text : outcome.document.texts()) {
    require(!text.text().base().text().contains("truncated"),
            "no item's text speaks about the truncation");
  }
  require(outcome.warnings.size() == 1, "the cut raises one warning");
  const grparse::Warning truncated = require_last_warning(
      outcome, docv1::WARNING_CODE_PAYLOAD_TRUNCATED, "a payload cut at the cap is typed");
  require(truncated.item_ref == payload_item.self_ref(),
          "the warning names the item that holds the kept prefix: " + truncated.item_ref);
  require(truncated.bytes_kept == uint64_t{65536} && truncated.bytes_total == uint64_t{71680},
          "the kept and the full payload sizes are typed");
}

void verify_fastwarc_payload_text_is_utf8() {
  FakeWarcService service(FakeWarcService::Mode::kCharsets);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "WARC/1.0 fake bytes");
  require(outcome.success && outcome.document.groups_size() == 3,
          "the three records fold: " + outcome.error);
  std::vector<std::string> payloads;
  // The payload is the last item of each record's group.
  for (const auto& group : outcome.document.groups()) {
    const std::string& ref = group.children(group.children_size() - 1).ref();
    const int index = std::stoi(ref.substr(ref.rfind('/') + 1));
    payloads.push_back(outcome.document.texts(index).text().base().text());
  }
  require(payloads[0] == "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD ok",
          "undecoded GBK bytes become U+FFFD, the ASCII around them stays");
  require(payloads[1] == "caf\xC3\xA9", "a declared latin-1 payload is transcoded");
  require(payloads[2] == std::string(65535, 'a'),
          "a character split by the cap is dropped, not replaced, and nothing is appended");
  std::string serialized;
  require(outcome.document.SerializeToString(&serialized), "the document serializes");
  require(outcome.warnings.size() == 2 && outcome.warnings[0].message.contains("charset gbk"),
          "the undecoded charset is named once");
  const grparse::Warning truncated = require_last_warning(
      outcome, docv1::WARNING_CODE_PAYLOAD_TRUNCATED, "the record cut at the cap is typed");
  require(truncated.bytes_kept == uint64_t{65535} && truncated.bytes_total == uint64_t{65537},
          "bytes_kept counts the bytes the text was made from, without the split character");
}

// A body stored under a Content-Encoding is compressed bytes, not text.
// Nothing here decodes it, so it is left out and the record says so, typed;
// it must not arrive as a run of U+FFFD that reads as the page's text.
void verify_fastwarc_leaves_an_encoded_payload_out() {
  FakeWarcService service(FakeWarcService::Mode::kContentEncoded);
  ServerFixture server(&service);
  const auto outcome =
      grparse::collect_fastwarc_document(server.channel(), "WARC/1.0 fake bytes");
  require(outcome.success && outcome.document.groups_size() == 2,
          "both records fold: " + outcome.error);
  for (const auto& text : outcome.document.texts()) {
    require(!text.text().base().text().contains("\xEF\xBF\xBD"),
            "no compressed byte reaches the document as a replacement character: " +
                text.text().base().self_ref());
  }
  const auto& encoded = outcome.document.groups(0);
  const std::string& last_ref = encoded.children(encoded.children_size() - 1).ref();
  const int last = std::stoi(last_ref.substr(last_ref.rfind('/') + 1));
  require(outcome.document.texts(last).text().base().text() == "payload-length: 14",
          "the encoded record keeps its metadata items and carries no payload text");
  require(outcome.warnings.size() == 1, "the one encoded body raises the one warning");
  const grparse::Warning not_decoded = require_last_warning(
      outcome, docv1::WARNING_CODE_PAYLOAD_NOT_DECODED,
      "a body left out for its encoding is typed");
  require(not_decoded.item_ref == "#/groups/0",
          "the warning names the record whose payload was left out: " + not_decoded.item_ref);
  require(not_decoded.message.contains("gzip"),
          "the encoding is named: " + not_decoded.message);
  const auto& plain = outcome.document.groups(1);
  const std::string& plain_ref = plain.children(plain.children_size() - 1).ref();
  require(outcome.document.texts(std::stoi(plain_ref.substr(plain_ref.rfind('/') + 1)))
                  .text()
                  .base()
                  .text() == "<p>plain</p>",
          "an identity encoding changes nothing: that body is text");
}

}  // namespace

// ---- calamine ---------------------------------------------------------------

namespace {

// The two-sheet workbook every calamine fake serves, on both wires: the
// metadata names two sheets and a defined name, and each sheet's range
// events carry typed cells. ParseWorkbook serves it on one stream; with
// `bidi` off the fake predates that RPC and answers UNIMPLEMENTED, and the
// handle lifecycle serves it instead: OpenWorkbook uploads and names the
// sheets, StreamWorksheetRange serves cells per sheet index, CloseWorkbook
// counts its calls so the tests can prove the handle is always released.
void fill_calamine_metadata(calaminev1::Metadata* metadata) {
  auto* properties = metadata->mutable_properties();
  properties->set_title("Quarterly totals");
  properties->set_creator("Example author");
  properties->set_created("2026-01-02T03:04:05Z");
  properties->set_modified("source-specific date");
  properties->set_revision("003");
  properties->set_company("Example Ltd");
  properties->set_description("Declared workbook metadata");
  calaminev1::Sheet* first = metadata->add_sheets();
  first->set_name("First");
  first->set_typ(calaminev1::SHEET_TYPE_WORKSHEET);
  first->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
  calaminev1::Sheet* second = metadata->add_sheets();
  second->set_name("Second");
  second->set_typ(calaminev1::SHEET_TYPE_WORKSHEET);
  second->set_visible(calaminev1::SHEET_VISIBLE_HIDDEN);
  calaminev1::DefinedName* name = metadata->add_defined_names();
  name->set_name("Answer");
  name->set_definition("First!$B$2");
}

std::vector<calaminev1::StreamWorksheetRangeResponse> calamine_sheet_events(uint32_t index) {
  std::vector<calaminev1::StreamWorksheetRangeResponse> events;
  calaminev1::StreamWorksheetRangeResponse event;
  event.mutable_started()->set_sheet_name(index == 0 ? "First" : "Second");
  if (index == 0) {
    auto* declared = event.mutable_started()->add_tables();
    declared->set_name("Scores");
    declared->mutable_range()->mutable_start()->set_row(0);
    declared->mutable_range()->mutable_start()->set_col(0);
    declared->mutable_range()->mutable_end()->set_row(2);
    declared->mutable_range()->mutable_end()->set_col(5);
    declared->set_header_row_count(1);
    for (const auto* name : {"Name", "Score", "Enabled", "When", "Date", "Error"}) {
      declared->add_columns(name);
    }
    auto* format = event.mutable_started()->add_number_formats();
    format->set_style_id(2);
    format->set_format_id(2);
    format->set_code("0.00");
    format->set_kind(calaminev1::NUMBER_FORMAT_KIND_OTHER);
  }
  if (index == 1) {
    // B1:C1 is merged: the ISO date at B1 spans it, C1 is covered.
    calaminev1::Dimensions* area = event.mutable_started()->add_merged_regions();
    area->mutable_start()->set_row(0);
    area->mutable_start()->set_col(1);
    area->mutable_end()->set_row(0);
    area->mutable_end()->set_col(2);
  }
  events.push_back(event);
  if (index == 0) {
    event.Clear();
    calaminev1::WorksheetRowBatch* batch = event.mutable_rows();
    calaminev1::WorksheetRow* header = batch->add_rows();
    header->set_row_index(0);
    header->add_values()->set_string_value("Name");
    header->add_values()->set_string_value("Score");
    auto* styled_empty = header->add_values();
    styled_empty->mutable_empty();
    styled_empty->set_style_id(2);
    events.push_back(event);
    // Row 1 holds nothing: the contract says so with one row_gap event
    // rather than a blank row, and the fold must not count it as data.
    event.Clear();
    calaminev1::WorksheetRowGap* gap = event.mutable_row_gap();
    gap->set_first_row_index(1);
    gap->set_row_count(1);
    events.push_back(event);
    event.Clear();
    batch = event.mutable_rows();
    calaminev1::WorksheetRow* data = batch->add_rows();
    data->set_row_index(2);
    // One past 2^53: the first integer a double cannot hold.
    data->add_values()->set_int_value(9007199254740993);
    auto* formula_cell = data->add_values();
    formula_cell->set_float_value(2.5);
    formula_cell->set_formula("5/2");
    formula_cell->set_style_id(2);
    data->add_values()->set_bool_value(true);
    // 45943.5 is 2025-10-13 12:00:00 in the 1900 date system (the
    // contract's own example); 45000 is 2023-03-15 with no time of day.
    calaminev1::CellData* when = data->add_values();
    when->mutable_date_time()->set_value(45943.5);
    calaminev1::CellData* day = data->add_values();
    day->mutable_date_time()->set_value(45000);
    data->add_values()->set_error(calaminev1::CELL_ERROR_TYPE_DIV0);
    data->add_values()->mutable_empty();
    events.push_back(event);
  } else {
    // 45000.999999 rounds up to midnight: 2023-03-16 00:00:00.
    event.Clear();
    calaminev1::WorksheetRow* row = event.mutable_rows()->add_rows();
    row->set_row_index(0);
    row->add_values()->mutable_date_time()->set_value(45000.999999);
    // ODS spells its dates as ISO text; a bare time of day stays text.
    row->add_values()->set_date_time_iso("2015-04-13");
    row->add_values()->set_date_time_iso("09:30:00");
    // An eight-digit reference keeps plain notation.
    row->add_values()->set_float_value(10412459);
    events.push_back(event);
  }
  return events;
}

class FakeCalamineService final : public calaminev1::CalamineService::Service {
 public:
  explicit FakeCalamineService(bool bidi = true) : bidi_(bidi) {}

  grpc::Status ParseWorkbook(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<calaminev1::ParseWorkbookResponse,
                               calaminev1::ParseWorkbookRequest>* stream) override {
    if (!bidi_) {
      return grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "ParseWorkbook");
    }
    calaminev1::ParseWorkbookRequest frame;
    if (!stream->Read(&frame) || !frame.has_open()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "open must come first");
    }
    const calaminev1::ParseWorkbookOpen open = frame.open();
    if (!open.emit_ranges() || !open.range_options().include_formulas()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "ranges with formulas must be requested");
    }
    while (stream->Read(&frame)) {
      if (!frame.has_chunk()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "only chunks follow open");
      }
      bytes_received_ += frame.chunk().data().size();
      if (frame.chunk().last()) break;
    }
    if (bytes_received_ == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "no bytes");
    }
    calaminev1::ParseWorkbookResponse event;
    event.mutable_metadata()->set_detected_format(calaminev1::WORKBOOK_FORMAT_XLSX);
    fill_calamine_metadata(event.mutable_metadata()->mutable_metadata());
    stream->Write(event);
    for (uint32_t index = 0; index < 2; ++index) {
      for (const auto& range : calamine_sheet_events(index)) {
        event.Clear();
        event.mutable_range()->set_sheet_index(index);
        *event.mutable_range()->mutable_event() = range;
        stream->Write(event);
      }
    }
    event.Clear();
    event.mutable_done()->set_range_sheets(2);
    stream->Write(event);
    return grpc::Status::OK;
  }

  grpc::Status OpenWorkbook(
      grpc::ServerContext*,
      grpc::ServerReader<calaminev1::OpenWorkbookRequest>* reader,
      calaminev1::OpenWorkbookResponse* response) override {
    calaminev1::OpenWorkbookRequest frame;
    bool options_seen = false;
    std::string bytes;
    while (reader->Read(&frame)) {
      if (frame.has_options()) {
        options_seen = true;
      } else {
        bytes += frame.chunk();
      }
    }
    if (!options_seen || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake calamine expects options then bytes");
    }
    response->set_workbook_id("wb-1");
    response->set_detected_format(calaminev1::WORKBOOK_FORMAT_XLSX);
    fill_calamine_metadata(response->mutable_metadata());
    return grpc::Status::OK;
  }

  grpc::Status StreamWorksheetRange(
      grpc::ServerContext*, const calaminev1::StreamWorksheetRangeRequest* request,
      grpc::ServerWriter<calaminev1::StreamWorksheetRangeResponse>* writer) override {
    if (request->workbook_id() != "wb-1") {
      return grpc::Status(grpc::StatusCode::NOT_FOUND, "unknown handle");
    }
    if (!request->include_formulas()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "formulas must be requested");
    }
    for (const auto& event : calamine_sheet_events(request->sheet().sheet_index())) {
      writer->Write(event);
    }
    return grpc::Status::OK;
  }

  grpc::Status CloseWorkbook(grpc::ServerContext*,
                             const calaminev1::CloseWorkbookRequest* request,
                             calaminev1::CloseWorkbookResponse* response) override {
    if (request->workbook_id() == "wb-1") {
      ++closed_;
      response->set_closed(true);
    }
    return grpc::Status::OK;
  }

  int closed() const { return closed_; }
  size_t bytes_received() const { return bytes_received_; }

 private:
  bool bidi_;
  int closed_ = 0;
  size_t bytes_received_ = 0;
};

// Opens the handle, then fails the only sheet's read.
class FailingSheetCalamineService final : public calaminev1::CalamineService::Service {
 public:
  grpc::Status OpenWorkbook(
      grpc::ServerContext*,
      grpc::ServerReader<calaminev1::OpenWorkbookRequest>* reader,
      calaminev1::OpenWorkbookResponse* response) override {
    calaminev1::OpenWorkbookRequest frame;
    while (reader->Read(&frame)) {
    }
    response->set_workbook_id("wb-9");
    calaminev1::Sheet* sheet = response->mutable_metadata()->add_sheets();
    sheet->set_name("Broken");
    sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    return grpc::Status::OK;
  }

  grpc::Status StreamWorksheetRange(
      grpc::ServerContext*, const calaminev1::StreamWorksheetRangeRequest*,
      grpc::ServerWriter<calaminev1::StreamWorksheetRangeResponse>*) override {
    return grpc::Status(grpc::StatusCode::INTERNAL, "sheet read blew up");
  }

  grpc::Status CloseWorkbook(grpc::ServerContext*,
                             const calaminev1::CloseWorkbookRequest*,
                             calaminev1::CloseWorkbookResponse* response) override {
    ++closed_;
    response->set_closed(true);
    return grpc::Status::OK;
  }

  int closed() const { return closed_; }

 private:
  int closed_ = 0;
};

// "row R, col C" of a table's origin, for a failure message.
std::string origin_text(const docv1::TableData& data) {
  return "row " + std::to_string(data.origin().row()) + ", col " +
         std::to_string(data.origin().col());
}

// One sheet whose cells sit at C5:E7 under a declared table of the same
// range. The row stream anchors every row at column A, so each row leads
// with two empty values.
class OffsetSheetCalamineService final : public calaminev1::CalamineService::Service {
 public:
  grpc::Status OpenWorkbook(
      grpc::ServerContext*,
      grpc::ServerReader<calaminev1::OpenWorkbookRequest>* reader,
      calaminev1::OpenWorkbookResponse* response) override {
    calaminev1::OpenWorkbookRequest frame;
    while (reader->Read(&frame)) {
    }
    response->set_workbook_id("wb-5");
    response->set_detected_format(calaminev1::WORKBOOK_FORMAT_XLSX);
    calaminev1::Sheet* sheet = response->mutable_metadata()->add_sheets();
    sheet->set_name("Stock");
    sheet->set_typ(calaminev1::SHEET_TYPE_WORKSHEET);
    sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    return grpc::Status::OK;
  }

  grpc::Status StreamWorksheetRange(
      grpc::ServerContext*, const calaminev1::StreamWorksheetRangeRequest*,
      grpc::ServerWriter<calaminev1::StreamWorksheetRangeResponse>* writer) override {
    calaminev1::StreamWorksheetRangeResponse event;
    event.mutable_started()->set_sheet_name("Stock");
    auto* declared = event.mutable_started()->add_tables();
    declared->set_name("StockList");
    declared->mutable_range()->mutable_start()->set_row(4);
    declared->mutable_range()->mutable_start()->set_col(2);
    declared->mutable_range()->mutable_end()->set_row(6);
    declared->mutable_range()->mutable_end()->set_col(4);
    declared->set_header_row_count(1);
    for (const auto* name : {"Region", "Units", "Price"}) declared->add_columns(name);
    writer->Write(event);
    event.Clear();
    calaminev1::WorksheetRowGap* gap = event.mutable_row_gap();
    gap->set_first_row_index(0);
    gap->set_row_count(4);
    writer->Write(event);
    event.Clear();
    calaminev1::WorksheetRowBatch* batch = event.mutable_rows();
    calaminev1::WorksheetRow* labels = batch->add_rows();
    labels->set_row_index(4);
    labels->add_values()->mutable_empty();
    labels->add_values()->mutable_empty();
    for (const auto* label : {"Region", "Units", "Price"}) {
      labels->add_values()->set_string_value(label);
    }
    for (uint32_t row = 5; row < 7; ++row) {
      calaminev1::WorksheetRow* line = batch->add_rows();
      line->set_row_index(row);
      line->add_values()->mutable_empty();
      line->add_values()->mutable_empty();
      line->add_values()->set_string_value(row == 5 ? "North" : "South");
      line->add_values()->set_int_value(row == 5 ? 12 : 7);
      line->add_values()->set_float_value(row == 5 ? 3.5 : 4.25);
    }
    writer->Write(event);
    return grpc::Status::OK;
  }

  grpc::Status CloseWorkbook(grpc::ServerContext*,
                             const calaminev1::CloseWorkbookRequest*,
                             calaminev1::CloseWorkbookResponse* response) override {
    response->set_closed(true);
    return grpc::Status::OK;
  }
};

// What both wires must fold the fake's workbook into.
void require_calamine_fold(const grparse::CollectorOutcome& outcome) {
  const docv1::Document& document = outcome.document;
  require(document.groups_size() == 2 && document.tables_size() == 2,
          "each sheet folds into a group holding one table");
  require(document.groups(0).label() == docv1::GROUP_LABEL_SHEET &&
              document.groups(0).name() == "First" &&
              document.groups(0).content_layer() == docv1::CONTENT_LAYER_BODY,
          "a visible sheet folds onto the body layer");
  require(document.groups(1).name() == "Second" &&
              document.groups(1).content_layer() == docv1::CONTENT_LAYER_INVISIBLE,
          "a hidden sheet folds onto the invisible layer");
  require(document.named_ranges_size() == 1 &&
              document.named_ranges(0).name() == "Answer" &&
              document.named_ranges(0).expression() == "First!$B$2" &&
              document.named_ranges(0).kind() == "named",
          "defined names fold into named ranges");

  require(document.source_meta().title() == "Quarterly totals"
              && document.source_meta().authors(0) == "Example author"
              && document.source_meta().has_created()
              && document.source_meta().created_raw() == "2026-01-02T03:04:05Z"
              && !document.source_meta().has_modified()
              && document.source_meta().modified_raw() == "source-specific date"
              && document.source_meta().revision() == "003"
              && document.source_meta().company() == "Example Ltd",
          "workbook metadata preserves typed facts and unparseable raw dates");
  const docv1::TableData& data = document.tables(0).data();
  require(document.tables(0).source(0).collector().collector() == "calamine",
          "the sheet table carries the calamine collector source");
  require(data.declared_tables_size() == 1 && data.declared_tables(0).name() == "Scores"
              && data.columns_size() == 6 && data.columns(1).name() == "Score"
              && data.table_cells(0).column_header(),
          "declared table headers and column names replace inference");
  require(data.num_rows() == 3 && data.num_cols() == 6,
          "the table sizes from the populated cells, gaps included");
  require(data.table_cells_size() == 9, "only unstyled empty cells fold to nothing");
  require(data.table_cells(2).text().empty()
              && data.table_cells(2).value().style_id() == 2
              && data.table_cells(2).value().number_format() == "0.00",
          "styled empty cells retain their source format");

  const docv1::TableCell* cells[6] = {nullptr};
  for (const auto& cell : data.table_cells()) {
    if (cell.start_row_offset_idx() == 2 &&
        cell.start_col_offset_idx() < 6) {
      cells[cell.start_col_offset_idx()] = &cell;
    }
  }
  // The source states an integer, so the cell holds that integer: a double
  // would hold 9007199254740992 and say nothing.
  require(cells[0] != nullptr && cells[0]->text() == "9007199254740993" &&
              cells[0]->value().kind_case() == docv1::CellValue::kInteger &&
              cells[0]->value().integer() == 9007199254740993,
          "an int cell folds as the exact integer, got " +
              (cells[0] != nullptr ? cells[0]->value().ShortDebugString() : std::string("no cell")));
  require(cells[1] != nullptr && cells[1]->text() == "2.5" &&
              cells[1]->value().number() == 2.5 && cells[1]->value().formula_source() == "5/2",
          "a float cell folds as a number with its shortest spelling");
  require(cells[1]->value().number_format() == "0.00"
              && cells[1]->value().style_id() == 2
              && cells[1]->value().number_format_id() == 2,
          "calamine-only cells retain format code and source style identity");
  require(cells[2] != nullptr && cells[2]->text() == "TRUE" &&
              cells[2]->value().boolean(),
          "a bool cell folds as a boolean");
  require(cells[3] != nullptr && cells[3]->text() == "2025-10-13 12:00:00" &&
              cells[3]->value().datetime().year() == 2025 &&
              cells[3]->value().datetime().month() == 10 &&
              cells[3]->value().datetime().day() == 13 &&
              cells[3]->value().datetime().hour() == 12,
          "a serial datetime folds as a civil datetime");
  require(cells[4] != nullptr && cells[4]->text() == "2023-03-15" &&
              cells[4]->value().datetime().year() == 2023 &&
              cells[4]->value().datetime().month() == 3 &&
              cells[4]->value().datetime().day() == 15,
          "a whole-day serial folds as a date without a time");
  require(cells[5] != nullptr && cells[5]->text() == "#DIV/0!" &&
              cells[5]->value().error() == "#DIV/0!",
          "an error cell folds as its error literal");
  require(data.row_prov_size() == 2 && data.row_prov(1).grid().row() == 2 &&
              data.row_prov(1).grid().sheet() == "First",
          "rows carry grid provenance in the sheet's absolute addresses");
  const docv1::TableData& second = document.tables(1).data();
  require(second.table_cells_size() == 3, "the covered cell of a merge is dropped");
  require(second.table_cells(1).text() == "2015-04-13" &&
              second.table_cells(1).value().datetime().year() == 2015 &&
              second.table_cells(1).value().datetime().day() == 13 &&
              second.table_cells(1).col_span() == 2 &&
              second.table_cells(1).end_col_offset_idx() == 3,
          "an ISO date is typed as a date and spans its merged area");
  require(second.table_cells(2).text() == "10412459" &&
              second.table_cells(2).value().number() == 10412459,
          "a large float keeps plain notation");
  require(second.table_cells(0).text() == "2023-03-16 00:00:00" &&
              second.table_cells(0).value().datetime().day() == 16 &&
              second.table_cells(0).value().datetime().hour() == 0,
          "a time that rounds up to midnight lands on the next day");
}

void verify_calamine_folds_sheets() {
  FakeCalamineService service;
  ServerFixture server(&service);
  // Large enough to prove multi-chunk uploads reassemble.
  const std::string bytes(600U * 1024U, 'c');
  const auto outcome = grparse::collect_calamine_document(server.channel(), bytes);
  require(outcome.success, "calamine collection succeeds: " + outcome.error);
  require(outcome.protocol == grparse::CollectorProtocol::kCurrent,
          "a server with ParseWorkbook is read over it");
  require(service.bytes_received() == bytes.size(),
          "every chunk of the upload reaches the stream");
  require(service.closed() == 0, "the stream leaves no handle to close");
  require(outcome.warnings.empty(), "declared headers produce no inference warning");
  require(outcome.incomplete_sheets.empty(),
          "a stream read to its done event leaves no sheet short");
  require_calamine_fold(outcome);
}

void verify_calamine_falls_back_to_handles_on_unimplemented() {
  FakeCalamineService service(/*bidi=*/false);
  ServerFixture server(&service);
  const std::string bytes(600U * 1024U, 'c');
  const auto outcome = grparse::collect_calamine_document(server.channel(), bytes);
  require(outcome.success, "the handle path succeeds: " + outcome.error);
  require(outcome.protocol == grparse::CollectorProtocol::kLegacyFallback,
          "the fallback is recorded in the outcome's protocol");
  require(outcome.warnings.size() == 1 && outcome.warnings[0].message.contains("ParseWorkbook")
              && outcome.warnings[0].message.contains("handle path"),
          "the fallback is announced as a warning, never silent");
  require(service.closed() == 1, "the workbook handle is closed on success");
  require(outcome.incomplete_sheets.empty(),
          "every sheet's stream ended OK, so none is short");
  require_calamine_fold(outcome);
}

// ParseWorkbook outcomes the fold has to survive, one script per test.
enum class CalamineScript {
  kFirstSheetFails,    // sheet 0 terminal in band, sheet 1 has a cell
  kOnlySheetFails,     // the only sheet terminal in band
  kNoDoneAfterCells,   // one cell, then the stream ends without done
  kNoDoneNoCells,      // metadata, then the stream ends without done
  kExhausted,          // metadata, then RESOURCE_EXHAUSTED
  kDiesInSecondSheet,  // three sheets: one whole, one cell of the second, UNAVAILABLE
};

class ScriptedParseWorkbookService final : public calaminev1::CalamineService::Service {
 public:
  explicit ScriptedParseWorkbookService(CalamineScript script) : script_(script) {}

  grpc::Status ParseWorkbook(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<calaminev1::ParseWorkbookResponse,
                               calaminev1::ParseWorkbookRequest>* stream) override {
    calaminev1::ParseWorkbookRequest frame;
    while (stream->Read(&frame)) {
    }
    const int sheet_count = script_ == CalamineScript::kDiesInSecondSheet ? 3
                            : script_ == CalamineScript::kFirstSheetFails ? 2
                            : 1;
    calaminev1::ParseWorkbookResponse event;
    for (const char* name : {"Alpha", "Beta", "Gamma"}) {
      if (event.metadata().metadata().sheets_size() == sheet_count) break;
      calaminev1::Sheet* sheet = event.mutable_metadata()->mutable_metadata()->add_sheets();
      sheet->set_name(name);
      sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    }
    stream->Write(event);
    auto range = [&](uint32_t index, auto fill) {
      event.Clear();
      event.mutable_range()->set_sheet_index(index);
      fill(event.mutable_range()->mutable_event());
      stream->Write(event);
    };
    auto fail = [](calaminev1::StreamWorksheetRangeResponse* inner) {
      inner->mutable_error()->set_terminal(true);
      inner->mutable_error()->mutable_error()->set_message("cell table corrupt");
    };
    auto one_cell = [](calaminev1::StreamWorksheetRangeResponse* inner) {
      calaminev1::WorksheetRow* row = inner->mutable_rows()->add_rows();
      row->set_row_index(0);
      row->add_values()->set_int_value(42);
    };
    switch (script_) {
      case CalamineScript::kFirstSheetFails:
        range(0, fail);
        range(1, one_cell);
        break;
      case CalamineScript::kOnlySheetFails:
        range(0, fail);
        break;
      case CalamineScript::kNoDoneAfterCells:
        range(0, one_cell);
        return grpc::Status::OK;
      case CalamineScript::kNoDoneNoCells:
        return grpc::Status::OK;
      case CalamineScript::kExhausted:
        return grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED, "dense-cell budget");
      case CalamineScript::kDiesInSecondSheet:
        range(0, one_cell);
        range(1, one_cell);
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "worker died");
    }
    event.Clear();
    event.mutable_done();
    stream->Write(event);
    return grpc::Status::OK;
  }

  grpc::Status OpenWorkbook(grpc::ServerContext*,
                            grpc::ServerReader<calaminev1::OpenWorkbookRequest>*,
                            calaminev1::OpenWorkbookResponse*) override {
    ++handle_calls_;
    return grpc::Status(grpc::StatusCode::INTERNAL, "the handle path must not run");
  }

  int handle_calls() const { return handle_calls_; }

 private:
  CalamineScript script_;
  std::atomic<int> handle_calls_{0};
};

bool has_calamine_warning(const grparse::CollectorOutcome& outcome, const std::string& needle) {
  for (const auto& warning : outcome.warnings) {
    if (warning.message.contains(needle)) return true;
  }
  return false;
}

// The names of the sheets the leg says it did not read to the end, in the
// order it lists them.
std::vector<std::string> incomplete_sheet_names(const grparse::CollectorOutcome& outcome) {
  std::vector<std::string> names;
  for (const auto& sheet : outcome.incomplete_sheets) names.push_back(sheet.name);
  return names;
}

grparse::CollectorOutcome run_calamine_script(CalamineScript script, int* handle_calls) {
  ScriptedParseWorkbookService service(script);
  ServerFixture server(&service);
  auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  *handle_calls = service.handle_calls();
  return outcome;
}

void verify_calamine_stream_failures() {
  int handle_calls = 0;
  auto outcome = run_calamine_script(CalamineScript::kFirstSheetFails, &handle_calls);
  require(outcome.success && outcome.document.tables_size() == 2
              && outcome.document.tables(1).data().table_cells_size() == 1,
          "a sheet after a failed one still folds: " + outcome.error);
  require(has_calamine_warning(outcome, "Alpha failed: cell table corrupt"),
          "the failed sheet is a warning naming it");
  require(incomplete_sheet_names(outcome) == std::vector<std::string>{"Alpha"} &&
              outcome.incomplete_sheets[0].reason == "cell table corrupt",
          "the failed sheet, and only it, is named as not read to the end");

  outcome = run_calamine_script(CalamineScript::kOnlySheetFails, &handle_calls);
  require(!outcome.success && outcome.code == grpc::StatusCode::INVALID_ARGUMENT
              && outcome.error.contains("cell table corrupt"),
          "a workbook whose every sheet failed is a failed leg: " + outcome.error);

  outcome = run_calamine_script(CalamineScript::kNoDoneAfterCells, &handle_calls);
  require(outcome.success && has_calamine_warning(outcome, "without its done event"),
          "a stream cut short after cells is a partial success with a warning");
  require(incomplete_sheet_names(outcome) == std::vector<std::string>{"Alpha"},
          "the sheet the stream stopped in is named as not read to the end");
  for (const auto& warning : outcome.warnings) {
    require(!warning.message.contains("without its done event") ||
                warning.code == docv1::WARNING_CODE_COLLECTOR_STREAM_INCOMPLETE,
            "the cut-short stream states its code");
  }

  outcome = run_calamine_script(CalamineScript::kNoDoneNoCells, &handle_calls);
  require(!outcome.success && outcome.code == grpc::StatusCode::UNAVAILABLE,
          "a stream cut short before any cell fails the leg: " + outcome.error);

  outcome = run_calamine_script(CalamineScript::kExhausted, &handle_calls);
  require(!outcome.success && outcome.code == grpc::StatusCode::RESOURCE_EXHAUSTED
              && outcome.protocol == grparse::CollectorProtocol::kCurrent,
          "the collector's own status class survives: " + outcome.error);
  require(handle_calls == 0, "only UNIMPLEMENTED falls back to the handle path");
}

// A terminal in-band sheet error, then a server that keeps the stream open:
// the client must cancel the call rather than wait in Finish for messages
// it will never read.
class TerminalErrorCalamineService final : public calaminev1::CalamineService::Service {
 public:
  grpc::Status OpenWorkbook(
      grpc::ServerContext*,
      grpc::ServerReader<calaminev1::OpenWorkbookRequest>* reader,
      calaminev1::OpenWorkbookResponse* response) override {
    calaminev1::OpenWorkbookRequest frame;
    while (reader->Read(&frame)) {
    }
    response->set_workbook_id("wb-7");
    calaminev1::Sheet* sheet = response->mutable_metadata()->add_sheets();
    sheet->set_name("Poisoned");
    sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    return grpc::Status::OK;
  }

  grpc::Status StreamWorksheetRange(
      grpc::ServerContext* context, const calaminev1::StreamWorksheetRangeRequest*,
      grpc::ServerWriter<calaminev1::StreamWorksheetRangeResponse>* writer) override {
    calaminev1::StreamWorksheetRangeResponse event;
    event.mutable_error()->set_terminal(true);
    event.mutable_error()->mutable_error()->set_message("cell table corrupt");
    writer->Write(event);
    while (!context->IsCancelled()) {
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return grpc::Status::OK;
  }

  grpc::Status CloseWorkbook(grpc::ServerContext*,
                             const calaminev1::CloseWorkbookRequest*,
                             calaminev1::CloseWorkbookResponse* response) override {
    response->set_closed(true);
    return grpc::Status::OK;
  }
};

void verify_calamine_terminal_error_does_not_wait_out_the_deadline() {
  TerminalErrorCalamineService service;
  ServerFixture server(&service);
  const auto started = std::chrono::steady_clock::now();
  const auto outcome = grparse::collect_calamine_document(
      server.channel(), "bytes", std::chrono::system_clock::now() + std::chrono::seconds{60});
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(!outcome.success && outcome.error.contains("cell table corrupt") &&
              outcome.code == grpc::StatusCode::INVALID_ARGUMENT,
          "the terminal in-band error is the outcome: " + outcome.error);
  require(elapsed < std::chrono::seconds{30},
          "the leg cancels the sheet call instead of waiting on its deadline");
}

void verify_calamine_sheet_failure_still_closes() {
  FailingSheetCalamineService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(!outcome.success && outcome.error.contains("Broken"),
          "a sheet that produced nothing fails the leg naming the sheet");
  require(service.closed() == 1,
          "the workbook handle is closed even when the read fails");
}

// The shared schema's TableData.origin: a sheet table holds its used range
// only, and says where grid cell (0, 0) sits in the sheet. calamine's rows
// arrive anchored at column A and at their sheet rows, so the fold used to
// write a table with four blank rows and two blank columns ahead of the
// data.
void verify_calamine_cuts_a_sheet_table_to_its_used_range() {
  OffsetSheetCalamineService service;
  ServerFixture server(&service);
  const auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.success, "calamine collection succeeds: " + outcome.error);
  require(outcome.document.tables_size() == 1, "the sheet folds into one table");
  const docv1::TableData& data = outcome.document.tables(0).data();
  require(data.has_origin() && data.origin().row() == 4 && data.origin().col() == 2,
          "the table's origin is its first cell, C5, got " + origin_text(data));
  require(data.num_rows() == 3 && data.num_cols() == 3,
          "the table holds the used range only, got " + std::to_string(data.num_rows()) +
              " x " + std::to_string(data.num_cols()));
  require(data.table_cells_size() == 9, "every cell of the range folds");
  const docv1::TableCell& first = data.table_cells(0);
  require(first.start_row_offset_idx() == 0 && first.start_col_offset_idx() == 0 &&
              first.text() == "Region" && first.column_header(),
          "grid cell (0, 0) is C5, and the declared header row is marked there");
  const docv1::TableCell& last = data.table_cells(8);
  require(last.start_row_offset_idx() == 2 && last.end_row_offset_idx() == 3 &&
              last.start_col_offset_idx() == 2 && last.end_col_offset_idx() == 3 &&
              last.value().number() == 4.25 && !last.column_header(),
          "E7 sits at its sheet address minus the origin");
  require(data.columns_size() == 3 && data.columns(1).name() == "Units",
          "a declared table across the used width names the columns");
  require(data.declared_tables(0).range().start().row() == 4 &&
              data.declared_tables(0).range().start().col() == 2,
          "the declaration keeps the sheet's own addresses");
  require(data.row_prov_size() == 3 && data.row_prov(0).grid().row() == 4,
          "row provenance keeps the sheet's own rows");
}

void verify_calamine_unreachable_endpoint_degrades() {
  const auto channel = grpc::CreateChannel("127.0.0.1:1",
                                           grpc::InsecureChannelCredentials());
  const auto outcome = grparse::collect_calamine_document(channel, "bytes");
  require(!outcome.success && outcome.code == grpc::StatusCode::UNAVAILABLE,
          "an unreachable calamine collector degrades to UNAVAILABLE");
}

const docv1::FieldSource* meta_source_of(const docv1::DocumentMeta& meta,
                                         const std::string& field) {
  for (const auto& entry : meta.field_sources()) {
    if (entry.field() == field) return &entry;
  }
  return nullptr;
}

// The base the service stamps before any collector runs, the way
// parse_source does: the origin's mimetype is what the claim ranks score
// against, and the stamp is attributed like any other claimant.
docv1::Document stamped_base(const std::string& mimetype) {
  docv1::Document base;
  base.mutable_body()->set_self_ref("#/body");
  base.mutable_body()->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base.mutable_furniture()->set_self_ref("#/furniture");
  base.mutable_furniture()->set_content_layer(docv1::CONTENT_LAYER_FURNITURE);
  base.mutable_origin()->set_filename("book.xlsx");
  base.mutable_origin()->set_mimetype(mimetype);
  docv1::CollectorSource stamp;
  stamp.set_collector("grparse");
  grparse::claim_fields(base.mutable_origin(), stamp);
  return base;
}

// The routed libreoffice primary's reading of the same bytes: a title and a
// paragraph in the body, plus its own idea of the document's title.
grparse::CollectorOutcome office_outcome() {
  grparse::CollectorOutcome outcome;
  outcome.success = true;
  outcome.document.mutable_body()->set_self_ref("#/body");
  outcome.document.mutable_furniture()->set_self_ref("#/furniture");
  outcome.document.mutable_source_meta()->set_title("Office Title");
  auto* title = outcome.document.add_texts()->mutable_title()->mutable_base();
  title->set_self_ref("#/texts/0");
  title->mutable_parent()->set_ref("#/body");
  title->set_label(docv1::DOC_ITEM_LABEL_TITLE);
  title->set_text("Converted Title");
  outcome.document.mutable_body()->add_children()->set_ref("#/texts/0");
  auto* paragraph = outcome.document.add_texts()->mutable_text()->mutable_base();
  paragraph->set_self_ref("#/texts/1");
  paragraph->mutable_parent()->set_ref("#/body");
  paragraph->set_label(docv1::DOC_ITEM_LABEL_PARAGRAPH);
  paragraph->set_text("office paragraph");
  outcome.document.mutable_body()->add_children()->set_ref("#/texts/1");
  return outcome;
}

constexpr const char* kXlsxMimetype =
    "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet";

// A routed workbook plan with calamine wired runs the leg beside the
// libreoffice default. The leg reads the same bytes, so its body reading
// must not merge on top of the primary's: the merged document carries the
// body once.
void verify_calamine_fanout_merges_without_a_second_body() {
  FakeCalamineService service;
  ServerFixture server(&service);

  std::vector<grparse::PlannedCollector> plan;
  plan.push_back({parsev1::COLLECTOR_LIBREOFFICE, [] { return office_outcome(); }});
  grparse::PlannedCollector calamine;
  calamine.id = parsev1::COLLECTOR_CALAMINE;
  calamine.office_fanout = true;
  calamine.run = [channel = server.channel()] {
    return grparse::collect_calamine_document(channel, std::string(100, 'x'));
  };
  plan.push_back(std::move(calamine));

  auto result = grparse::run_collectors(std::move(plan), stamped_base(kXlsxMimetype));
  require(result.succeeded == 2 && result.failures.empty(),
          "both the primary and the fan-out leg contribute");
  require(result.document.texts_size() == 2 &&
              result.document.texts(0).title().base().text() == "Converted Title" &&
              result.document.texts(1).text().base().text() == "office paragraph",
          "the body lands once, from the primary");
  require(result.document.tables_size() == 0 && result.document.groups_size() == 0 &&
              result.document.named_ranges_size() == 0,
          "the fan-out leg's sheet groups, tables and named ranges drop with its "
          "body reading");
  require(result.document.source_meta().title() == "Quarterly totals" &&
              meta_source_of(result.document.source_meta(), "title") != nullptr &&
              meta_source_of(result.document.source_meta(), "title")->source().collector() ==
                  "calamine",
          "source workbook metadata follows the existing spreadsheet claim rank");
  bool kept_office_title = false;
  for (const auto& claim : result.document.claims()) {
    if (claim.source().collector() == "libreoffice"
        && claim.source_meta().title() == "Office Title") kept_office_title = true;
  }
  require(kept_office_title, "the competing office title remains a typed claim");
}

// A workbook whose libreoffice leg fails still parses: the calamine leg is
// the only body the parse gets, and its full reading lands.
void verify_calamine_fanout_keeps_its_body_when_the_primary_failed() {
  FakeCalamineService service;
  ServerFixture server(&service);

  std::vector<grparse::PlannedCollector> plan;
  plan.push_back({parsev1::COLLECTOR_LIBREOFFICE, [] {
                    grparse::CollectorOutcome outcome;
                    outcome.error = "libreoffice collector: worker crashed";
                    outcome.code = grpc::StatusCode::UNAVAILABLE;
                    return outcome;
                  }});
  grparse::PlannedCollector calamine;
  calamine.id = parsev1::COLLECTOR_CALAMINE;
  calamine.office_fanout = true;
  calamine.run = [channel = server.channel()] {
    return grparse::collect_calamine_document(channel, std::string(100, 'x'));
  };
  plan.push_back(std::move(calamine));

  auto result = grparse::run_collectors(std::move(plan), stamped_base(kXlsxMimetype));
  require(result.succeeded == 1 && result.failures.size() == 1 &&
              result.failures[0].id == parsev1::COLLECTOR_LIBREOFFICE &&
              result.failures[0].code == grpc::StatusCode::UNAVAILABLE,
          "the failed primary degrades to a failure entry and the fan-out leg survives");
  require(result.document.groups_size() == 2 && result.document.tables_size() == 2 &&
              result.document.named_ranges_size() == 1,
          "with no primary body, the calamine reading is the document");
}

// The routed libreoffice primary's reading of a workbook: one sheet group
// per name, each holding a table of two rows it read in full.
grparse::CollectorOutcome office_workbook_outcome(const std::vector<std::string>& sheets) {
  grparse::CollectorOutcome outcome;
  outcome.success = true;
  docv1::Document& document = outcome.document;
  document.mutable_body()->set_self_ref("#/body");
  document.mutable_furniture()->set_self_ref("#/furniture");
  for (const std::string& name : sheets) {
    docv1::GroupItem* group = document.add_groups();
    group->set_self_ref("#/groups/" + std::to_string(document.groups_size() - 1));
    group->mutable_parent()->set_ref("#/body");
    group->set_name(name);
    group->set_label(docv1::GROUP_LABEL_SHEET);
    document.mutable_body()->add_children()->set_ref(group->self_ref());
    docv1::TableItem* table = document.add_tables();
    table->set_self_ref("#/tables/" + std::to_string(document.tables_size() - 1));
    table->mutable_parent()->set_ref(group->self_ref());
    table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
    table->add_source()->mutable_collector()->set_collector("libreoffice");
    group->add_children()->set_ref(table->self_ref());
    for (int row = 0; row < 2; ++row) {
      docv1::TableCell* cell = table->mutable_data()->add_table_cells();
      cell->set_start_row_offset_idx(row);
      cell->set_end_row_offset_idx(row + 1);
      cell->set_start_col_offset_idx(0);
      cell->set_end_col_offset_idx(1);
      cell->set_row_span(1);
      cell->set_col_span(1);
      cell->set_text("libreoffice " + name + " row " + std::to_string(row));
    }
    table->mutable_data()->set_num_rows(2);
    table->mutable_data()->set_num_cols(1);
  }
  return outcome;
}

// Runs the routed workbook plan: the libreoffice reading of `sheets`, then
// `calamine` as the fan-out leg beside it.
grparse::CoordinatorResult run_workbook_plan(const std::vector<std::string>& sheets,
                                             grparse::CollectorOutcome calamine) {
  std::vector<grparse::PlannedCollector> plan;
  plan.push_back({parsev1::COLLECTOR_LIBREOFFICE,
                  [sheets] { return office_workbook_outcome(sheets); }});
  grparse::PlannedCollector leg;
  leg.id = parsev1::COLLECTOR_CALAMINE;
  leg.office_fanout = true;
  leg.run = [calamine = std::move(calamine)] { return calamine; };
  plan.push_back(std::move(leg));
  return grparse::run_collectors(std::move(plan), stamped_base(kXlsxMimetype));
}

// The sheet table at `index` still holds the two rows libreoffice read, the
// table names libreoffice alone as its reader, and the caller is told so by
// code: a calamine warning that names the table and says its cells were
// not adopted.
void require_libreoffice_cells_stand(const grparse::CoordinatorResult& result, int index,
                                     const std::string& sheet) {
  const docv1::TableItem& table = result.document.tables(index);
  require(table.data().table_cells_size() == 2 &&
              table.data().table_cells(0).text() == "libreoffice " + sheet + " row 0" &&
              table.data().table_cells(1).text() == "libreoffice " + sheet + " row 1",
          "sheet " + sheet + " keeps the cells libreoffice read in full, found " +
              std::to_string(table.data().table_cells_size()) + " cell(s)");
  require(table.source_size() == 1 && table.source(0).collector().collector() == "libreoffice",
          "sheet " + sheet + " names libreoffice alone as the reader of its cells");
  bool told = false;
  for (const auto& [collector, warning] : result.warnings) {
    if (collector == parsev1::COLLECTOR_CALAMINE &&
        warning.code == docv1::WARNING_CODE_SHEET_CELLS_NOT_ADOPTED &&
        warning.item_ref == table.self_ref()) {
      require(warning.message.contains("'" + sheet + "'"), "the words name the sheet too");
      told = true;
    }
  }
  require(told, "sheet " + sheet + " has a SHEET_CELLS_NOT_ADOPTED warning on " +
                    table.self_ref());
}

// The sheet table at `index` took calamine's one cell, and nothing says its
// cells were held back.
void require_calamine_cells_adopted(const grparse::CoordinatorResult& result, int index,
                                    const std::string& sheet) {
  const docv1::TableItem& table = result.document.tables(index);
  require(table.data().table_cells_size() == 1 && table.data().table_cells(0).text() == "42" &&
              table.source(0).collector().collector() == "calamine",
          "sheet " + sheet + ", read to its end, takes calamine's cells");
  for (const auto& [collector, warning] : result.warnings) {
    require(warning.item_ref != table.self_ref(),
            "no warning is about sheet " + sheet + ": " + warning.message);
  }
}

// A calamine leg that reads a workbook only in part is still a successful
// leg, but a sheet it did not read to the end is not the sheet: libreoffice
// read every cell of it, and those cells must stand. Swapping them for the
// part calamine got through loses cells behind an OK status.
void verify_calamine_partial_read_keeps_libreoffice_cells() {
  int handle_calls = 0;
  // The stream dies inside the second of three sheets. Nothing marks the
  // end of a sheet's part but the next sheet's first event or the done
  // event, so the second sheet cannot be told from a complete one by its
  // cells; the third never started.
  auto outcome = run_calamine_script(CalamineScript::kDiesInSecondSheet, &handle_calls);
  require(outcome.success, "a stream cut short after cells is a partial success: " +
                               outcome.error);
  require(incomplete_sheet_names(outcome) == std::vector<std::string>{"Beta", "Gamma"},
          "the sheet the stream stopped in and the one never begun are named");
  auto result = run_workbook_plan({"Alpha", "Beta", "Gamma"}, std::move(outcome));
  require(result.succeeded == 2 && result.document.tables_size() == 3,
          "both legs contribute and the workbook keeps its three sheet tables");
  require_calamine_cells_adopted(result, 0, "Alpha");
  require_libreoffice_cells_stand(result, 1, "Beta");
  require_libreoffice_cells_stand(result, 2, "Gamma");

  // A terminal in-band error ends one sheet's part and the stream goes on:
  // the failed sheet keeps libreoffice's cells, the one after it is adopted.
  outcome = run_calamine_script(CalamineScript::kFirstSheetFails, &handle_calls);
  require(outcome.success, "a sheet after a failed one still folds: " + outcome.error);
  result = run_workbook_plan({"Alpha", "Beta"}, std::move(outcome));
  require_libreoffice_cells_stand(result, 0, "Alpha");
  require_calamine_cells_adopted(result, 1, "Beta");
}

// The handle path of a server that predates ParseWorkbook: three sheets, of
// which the first reads whole and the second fails after one cell.
class DiesInSecondSheetHandleService final : public calaminev1::CalamineService::Service {
 public:
  grpc::Status OpenWorkbook(
      grpc::ServerContext*,
      grpc::ServerReader<calaminev1::OpenWorkbookRequest>* reader,
      calaminev1::OpenWorkbookResponse* response) override {
    calaminev1::OpenWorkbookRequest frame;
    while (reader->Read(&frame)) {
    }
    response->set_workbook_id("wb-3");
    for (const char* name : {"Alpha", "Beta", "Gamma"}) {
      calaminev1::Sheet* sheet = response->mutable_metadata()->add_sheets();
      sheet->set_name(name);
      sheet->set_visible(calaminev1::SHEET_VISIBLE_VISIBLE);
    }
    return grpc::Status::OK;
  }

  grpc::Status StreamWorksheetRange(
      grpc::ServerContext*, const calaminev1::StreamWorksheetRangeRequest* request,
      grpc::ServerWriter<calaminev1::StreamWorksheetRangeResponse>* writer) override {
    calaminev1::StreamWorksheetRangeResponse event;
    calaminev1::WorksheetRow* row = event.mutable_rows()->add_rows();
    row->set_row_index(0);
    row->add_values()->set_int_value(42);
    writer->Write(event);
    if (request->sheet().sheet_index() == 1) {
      return grpc::Status(grpc::StatusCode::INTERNAL, "sheet read blew up");
    }
    return grpc::Status::OK;
  }

  grpc::Status CloseWorkbook(grpc::ServerContext*,
                             const calaminev1::CloseWorkbookRequest*,
                             calaminev1::CloseWorkbookResponse* response) override {
    response->set_closed(true);
    return grpc::Status::OK;
  }
};

// The handle path stops at the first sheet that fails, so the failed sheet
// and every sheet after it keep libreoffice's cells.
void verify_calamine_handle_partial_read_keeps_libreoffice_cells() {
  DiesInSecondSheetHandleService service;
  ServerFixture server(&service);
  auto outcome = grparse::collect_calamine_document(server.channel(), "bytes");
  require(outcome.success && outcome.protocol == grparse::CollectorProtocol::kLegacyFallback,
          "a later sheet's failure on the handle path is a partial success: " + outcome.error);
  require(incomplete_sheet_names(outcome) == std::vector<std::string>{"Beta", "Gamma"},
          "the failed sheet and the one never asked for are named");
  const auto result = run_workbook_plan({"Alpha", "Beta", "Gamma"}, std::move(outcome));
  require(result.succeeded == 2 && result.document.tables_size() == 3,
          "both legs contribute and the workbook keeps its three sheet tables");
  require_calamine_cells_adopted(result, 0, "Alpha");
  require_libreoffice_cells_stand(result, 1, "Beta");
  require_libreoffice_cells_stand(result, 2, "Gamma");
}

}  // namespace

// ---- pdf --------------------------------------------------------------------

namespace {

// Serves the routing contract: an info event with a configurable
// classification, one page event for text-bearing documents, the folded
// document (emit_document is asserted on), and the status trailer.
class FakePdfService final : public pdfv1::PdfParseService::Service {
 public:
  FakePdfService(pdfv1::PdfType type, std::vector<uint32_t> pages_needing_ocr,
                 bool encoding_issues = false)
      : type_(type),
        pages_needing_ocr_(std::move(pages_needing_ocr)),
        encoding_issues_(encoding_issues) {}

  // Sets PdfInfo.ocr_recommended on the info event.
  void set_ocr_recommended(bool recommended) { ocr_recommended_ = recommended; }
  // Sets PdfInfo.ocr_recommendation_reasons on the info event.
  void set_ocr_recommendation_reasons(std::vector<pdfv1::OcrRecommendationReason> reasons) {
    ocr_recommendation_reasons_ = std::move(reasons);
  }

  // Pages the last dial asked for (PdfOptions.pages). Empty means the
  // client left the field unset and the collector extracts every page.
  std::vector<uint32_t> last_pages() const { return last_pages_; }
  // The span the last dial asked for (PdfOptions.first_page/last_page);
  // nullopt where the client left that end unset.
  std::optional<uint32_t> first_page() const { return first_page_; }
  std::optional<uint32_t> last_page() const { return last_page_; }

  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    bool emit_document = false;
    std::string bytes;
    last_pages_.clear();
    first_page_.reset();
    last_page_.reset();
    while (stream->Read(&request)) {
      if (request.has_options()) {
        emit_document = request.options().emit_document();
        last_pages_.assign(request.options().pages().begin(),
                           request.options().pages().end());
        if (request.options().has_first_page()) first_page_ = request.options().first_page();
        if (request.options().has_last_page()) last_page_ = request.options().last_page();
      } else {
        bytes += request.chunk();
      }
    }
    if (!emit_document || bytes.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "fake pdf expects emit_document and bytes");
    }
    pdfv1::ParsePdfResponse event;
    auto* info = event.mutable_info();
    info->set_pdf_type(type_);
    info->set_confidence(0.95F);
    info->set_page_count(3);
    info->set_ocr_recommended(ocr_recommended_);
    for (const auto reason : ocr_recommendation_reasons_) info->add_ocr_recommendation_reasons(reason);
    for (const uint32_t page : pages_needing_ocr_) info->add_pages_needing_ocr(page);
    stream->Write(event);
    event.Clear();
    if (type_ == pdfv1::PDF_TYPE_TEXT_BASED || type_ == pdfv1::PDF_TYPE_MIXED) {
      auto* page = event.mutable_page();
      page->set_page_no(1);
      page->set_markdown("# page one");
      stream->Write(event);
      event.Clear();
    }
    *event.mutable_document() = canned_document("pdf");
    stream->Write(event);
    event.Clear();
    auto* status = event.mutable_status();
    status->set_pages_extracted(1);
    status->set_has_encoding_issues(encoding_issues_);
    auto* warning = status->add_warnings();
    warning->set_code(pdfv1::PARSE_WARNING_CODE_PASSWORD_FALLBACK);
    warning->set_message("extracted whole-document");
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  pdfv1::PdfType type_;
  std::vector<uint32_t> pages_needing_ocr_;
  bool encoding_issues_;
  bool ocr_recommended_ = false;
  std::vector<pdfv1::OcrRecommendationReason> ocr_recommendation_reasons_;
  std::vector<uint32_t> last_pages_;
  std::optional<uint32_t> first_page_;
  std::optional<uint32_t> last_page_;
};

class FailingPdfService final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    return grpc::Status(grpc::StatusCode::INTERNAL, "lopdf panicked");
  }
};

void verify_pdf_collects_document_classification_and_warnings() {
  FakePdfService service(pdfv1::PDF_TYPE_TEXT_BASED, {});
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), std::string(300U * 1024U, 'p'));
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.outcome.document.texts(0).text().base().text() == "from pdf",
          "the pdf Document arrives unchanged");
  require(result.classification.pdf_class == grparse::PdfClass::kTextBased,
          "the info event's classification is captured");
  require(result.classification.pages_needing_ocr.empty(),
          "a text-based document names no OCR pages");
  require(result.outcome.warnings.size() == 1 &&
              result.outcome.warnings[0] ==
                  "PARSE_WARNING_CODE_PASSWORD_FALLBACK: extracted whole-document",
          "trailer warnings flatten with their code");
  require(grparse::route_pdf_by_classification(result.classification).fast_path,
          "a fully text-based classification routes to the fast path");
}

void verify_pdf_scanned_reports_the_ocr_page_set() {
  FakePdfService service(pdfv1::PDF_TYPE_SCANNED, {1, 2, 3});
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "scanned pdf collection succeeds: " + result.outcome.error);
  require(result.classification.pdf_class == grparse::PdfClass::kScanned,
          "the scanned classification is captured");
  require(result.classification.pages_needing_ocr ==
              std::vector<int>({1, 2, 3}),
          "the OCR page set passes through 1-indexed, as on the wire");
  const auto decision = grparse::route_pdf_by_classification(result.classification);
  require(!decision.fast_path && decision.ocr_pages == std::vector<int>({1, 2, 3}),
          "a scanned document routes its page set to the CV path");
}

void verify_pdf_routing_decision_logic() {
  grparse::PdfClassification unseen;
  const auto no_answer = grparse::route_pdf_by_classification(unseen);
  require(!no_answer.fast_path && no_answer.ocr_pages.empty(),
          "no classification leaves the CV heuristic in charge");

  grparse::PdfClassification text_based;
  text_based.pdf_class = grparse::PdfClass::kTextBased;
  require(grparse::route_pdf_by_classification(text_based).fast_path,
          "text-based with no OCR pages is the fast path");
  require(grparse::route_pdf_for_request(text_based, false).fast_path,
          "a request without formula or code enrichment keeps the fast path");
  const auto enriched = grparse::route_pdf_for_request(text_based, true);
  require(!enriched.fast_path && enriched.ocr_pages.empty() && !enriched.force_ocr,
          "formula or code enrichment takes a text-based document through layout, "
          "reading its text layer");

  grparse::PdfClassification garbled_text = text_based;
  garbled_text.pages_needing_ocr = {4};
  const auto not_fast = grparse::route_pdf_by_classification(garbled_text);
  require(!not_fast.fast_path && not_fast.ocr_pages == std::vector<int>({4}),
          "a text-based document with an OCR page is not the fast path");

  grparse::PdfClassification mixed;
  mixed.pdf_class = grparse::PdfClass::kMixed;
  mixed.pages_needing_ocr = {2, 5};
  const auto mixed_decision = grparse::route_pdf_by_classification(mixed);
  require(!mixed_decision.fast_path &&
              mixed_decision.ocr_pages == std::vector<int>({2, 5}),
          "a mixed document routes exactly the named pages");

  grparse::PdfClassification incoherent;
  incoherent.pdf_class = grparse::PdfClass::kImageBased;
  const auto fallback = grparse::route_pdf_by_classification(incoherent);
  require(!fallback.fast_path && fallback.ocr_pages.empty(),
          "an OCR-needing classification with no page set falls back to the heuristic");

  // The PF2-character-sheet shape: TEXT_BASED at full confidence, no pages
  // named, but the trailer flagged the text layer as untrustworthy. The
  // extraction must not become the parse result.
  grparse::PdfClassification garbled_encoding = text_based;
  garbled_encoding.encoding_issues = true;
  const auto declined = grparse::route_pdf_by_classification(garbled_encoding);
  require(!declined.fast_path && declined.ocr_pages.empty() && declined.force_ocr,
          "text-based with encoding issues is not the fast path and forces "
          "recognition in place of the untrustworthy layer");
  require(!grparse::route_pdf_by_classification(text_based).force_ocr &&
              !mixed_decision.force_ocr,
          "without encoding issues nothing escalates to forced recognition");

  grparse::PdfClassification empty_fold = text_based;
  empty_fold.empty_body = true;
  require(!grparse::route_pdf_by_classification(empty_fold).fast_path,
          "a text-based document whose fold carried no body is not the fast path");

  grparse::PdfClassification garbled_mixed = mixed;
  garbled_mixed.encoding_issues = true;
  require(grparse::route_pdf_by_classification(garbled_mixed).force_ocr,
          "encoding issues force recognition for every classification");
}

// PdfInfo.ocr_recommended answers about the whole document, so it refuses
// the fast path and forces recognition on every page, except on a MIXED
// document that names its pages and whose only reason is SCANNED_PAGES: the
// named pages are then all the recommendation covers. Any other reason, or
// none (an inspector older than the reasons field), keeps the forced route.
void verify_pdf_ocr_recommendation_routing() {
  grparse::PdfClassification newspaper;
  newspaper.pdf_class = grparse::PdfClass::kTextBased;
  newspaper.ocr_recommended = true;
  const auto declined = grparse::route_pdf_by_classification(newspaper);
  require(!declined.fast_path && declined.ocr_pages.empty() && declined.force_ocr,
          "a text-based document recommended for OCR is not the fast path and forces "
          "recognition on every page");

  // The quickstart sample's shape: a born-digital page and a scanned one.
  grparse::PdfClassification text_beside_scan;
  text_beside_scan.pdf_class = grparse::PdfClass::kMixed;
  text_beside_scan.pages_needing_ocr = {2};
  text_beside_scan.ocr_recommended = true;
  text_beside_scan.ocr_recommendation_reasons = {grparse::OcrRecommendationReason::kScannedPages};
  const auto mixed = grparse::route_pdf_by_classification(text_beside_scan);
  require(!mixed.fast_path && !mixed.force_ocr && mixed.ocr_pages == std::vector<int>({2}),
          "a mixed document recommended for its scanned pages alone keeps the recommendation "
          "on the pages it names, and the text pages keep their layers");

  // A form whose text sits over a page-sized background image: detection
  // names the scanned page, but the recommendation also covers the others.
  grparse::PdfClassification template_form = text_beside_scan;
  template_form.ocr_recommendation_reasons = {
      grparse::OcrRecommendationReason::kScannedPages,
      grparse::OcrRecommendationReason::kTextOverPageImage};
  const auto form = grparse::route_pdf_by_classification(template_form);
  require(!form.fast_path && form.force_ocr && form.ocr_pages == std::vector<int>({2}),
          "a mixed document whose recommendation covers text over a page image forces "
          "recognition on every page");

  grparse::PdfClassification older_inspector = text_beside_scan;
  older_inspector.ocr_recommendation_reasons.clear();
  require(grparse::route_pdf_by_classification(older_inspector).force_ocr,
          "a recommendation that gives no reason, as an older inspector sends it, forces "
          "recognition on every page");

  grparse::PdfClassification ocr_layer = text_beside_scan;
  ocr_layer.ocr_recommendation_reasons = {grparse::OcrRecommendationReason::kScannedPages,
                                          grparse::OcrRecommendationReason::kScanOcrLayer};
  require(grparse::route_pdf_by_classification(ocr_layer).force_ocr,
          "a scan's own OCR layer is recommended over on every page");

  grparse::PdfClassification unknown_reason = text_beside_scan;
  unknown_reason.ocr_recommendation_reasons = {grparse::OcrRecommendationReason::kUnknown};
  require(grparse::route_pdf_by_classification(unknown_reason).force_ocr,
          "a reason this build does not know forces recognition on every page");

  grparse::PdfClassification unnamed = template_form;
  unnamed.pages_needing_ocr.clear();
  unnamed.ocr_recommendation_reasons = {grparse::OcrRecommendationReason::kScannedPages};
  const auto unnamed_route = grparse::route_pdf_by_classification(unnamed);
  require(!unnamed_route.fast_path && unnamed_route.force_ocr && unnamed_route.ocr_pages.empty(),
          "a mixed document recommended for OCR that names no page forces recognition on "
          "every page");

  grparse::PdfClassification newspaper_with_scan = newspaper;
  newspaper_with_scan.pages_needing_ocr = {2};
  require(grparse::route_pdf_by_classification(newspaper_with_scan).force_ocr,
          "a text-based document's recommendation covers every page even when it names one");

  grparse::PdfClassification garbled_beside_scan = text_beside_scan;
  garbled_beside_scan.encoding_issues = true;
  require(grparse::route_pdf_by_classification(garbled_beside_scan).force_ocr,
          "encoding issues still force recognition on a mixed document that names its pages");

  // What the info event alone settles: a forcing recommendation stays
  // forcing whatever the pages and the trailer add, and the named-scans
  // shape is left to the trailer, since its page set can still grow.
  require(grparse::pdf_info_forces_ocr(newspaper) && grparse::pdf_info_forces_ocr(template_form) &&
              grparse::pdf_info_forces_ocr(older_inspector) &&
              grparse::pdf_info_forces_ocr(ocr_layer) &&
              grparse::pdf_info_forces_ocr(unknown_reason),
          "an info event recommending OCR beyond the named scans settles the forced route");
  require(!grparse::pdf_info_forces_ocr(text_beside_scan) && !grparse::pdf_info_forces_ocr(unnamed),
          "a recommendation about scanned pages alone waits for the trailer");
  grparse::PdfClassification unrecommended = newspaper;
  unrecommended.ocr_recommended = false;
  require(!grparse::pdf_info_forces_ocr(unrecommended),
          "an info event without a recommendation settles nothing");
  for (const auto* settled : {&newspaper, &template_form, &older_inspector, &ocr_layer,
                              &unknown_reason}) {
    grparse::PdfClassification finished = *settled;
    finished.pages_needing_ocr.push_back(3);
    const auto route = grparse::route_pdf_by_classification(finished);
    require(route.force_ocr && !route.fast_path,
            "whatever pages the stream adds, an info-settled route stays forced");
  }

  FakePdfService service(pdfv1::PDF_TYPE_TEXT_BASED, {});
  service.set_ocr_recommended(true);
  service.set_ocr_recommendation_reasons({pdfv1::OCR_RECOMMENDATION_REASON_DENSE_LAYOUT});
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.classification.ocr_recommended && result.classification.pages_needing_ocr.empty(),
          "the info event's ocr_recommended rides the classification without naming pages");
  require(result.classification.ocr_recommendation_reasons ==
              std::vector<grparse::OcrRecommendationReason>(
                  {grparse::OcrRecommendationReason::kDenseLayout}),
          "the info event's reasons ride the classification");
  require(!grparse::route_pdf_by_classification(result.classification).fast_path,
          "the collected recommendation refuses the fast path");

  FakePdfService scanned(pdfv1::PDF_TYPE_MIXED, {2});
  scanned.set_ocr_recommended(true);
  scanned.set_ocr_recommendation_reasons({pdfv1::OCR_RECOMMENDATION_REASON_SCANNED_PAGES,
                                          pdfv1::OCR_RECOMMENDATION_REASON_TEXT_OVER_PAGE_IMAGE,
                                          pdfv1::OCR_RECOMMENDATION_REASON_UNSPECIFIED});
  ServerFixture scanned_server(&scanned);
  const auto mapped = grparse::collect_pdf(scanned_server.channel(), "%PDF-fake");
  require(mapped.outcome.success, "pdf collection succeeds: " + mapped.outcome.error);
  require(mapped.classification.ocr_recommendation_reasons ==
              std::vector<grparse::OcrRecommendationReason>(
                  {grparse::OcrRecommendationReason::kScannedPages,
                   grparse::OcrRecommendationReason::kTextOverPageImage,
                   grparse::OcrRecommendationReason::kUnknown}),
          "each wire reason maps to its typed reason, and an unspecified one to unknown");
  require(grparse::route_pdf_by_classification(mapped.classification).force_ocr,
          "the collected template-form recommendation forces recognition on every page");
}

void verify_pdf_encoding_issues_defeat_the_fast_path() {
  FakePdfService service(pdfv1::PDF_TYPE_TEXT_BASED, {}, /*encoding_issues=*/true);
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.classification.pdf_class == grparse::PdfClass::kTextBased,
          "the classification itself is still text-based");
  require(result.classification.encoding_issues,
          "the trailer's has_encoding_issues rides the classification");
  bool warned = false;
  for (const auto& warning : result.outcome.warnings) {
    if (warning.message.contains("encoding issues")) warned = true;
  }
  require(warned, "the untrustworthy text layer is warned about");
  const auto route = grparse::route_pdf_by_classification(result.classification);
  require(!route.fast_path,
          "a text-based classification with encoding issues does not fast-path");
  require(route.force_ocr,
          "the declined fast path escalates to forced recognition, skipping "
          "the digital extraction of the flagged layer");
}

// court/4669632 and the acm-text papers: the trailer's flag is about a few
// pages, each named by its own event. Those pages lose their layer; the
// exact text of the others stays.
void verify_encoding_issues_on_named_pages_distrust_only_those() {
  grparse::PdfClassification classification;
  classification.pdf_class = grparse::PdfClass::kTextBased;
  classification.encoding_issues = true;
  classification.encoding_pages = {4, 9};
  classification.readable_encoding_pages = {4};
  classification.pages_needing_ocr = {4, 9, 12};
  const auto route = grparse::route_pdf_by_classification(classification);
  require(!route.fast_path && !route.force_ocr, "the document goes to CV and no page is forced");
  require(route.ocr_pages == std::vector<int>{4, 9, 12} && route.distrusted_layers == std::vector<int>{4, 9} &&
              route.layers_to_check == std::vector<int>{4},
          "the named pages alone are recognized, and the readable one is checked first");
}

// Serves a scripted FULL stream for the routing guards: TEXT_BASED with no
// OCR pages on info, then the given page events, the given fold, and a
// trailer carrying the given extraction verdicts and invisible-text flag.
class ScriptedPdfService final : public pdfv1::PdfParseService::Service {
 public:
  ScriptedPdfService(std::vector<pdfv1::PageMarkdown> pages, docv1::Document document,
                     std::vector<uint32_t> extraction_ocr_pages, bool invisible_text)
      : pages_(std::move(pages)),
        document_(std::move(document)),
        extraction_ocr_pages_(std::move(extraction_ocr_pages)),
        invisible_text_(invisible_text) {}

  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    pdfv1::ParsePdfResponse event;
    event.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_TEXT_BASED);
    event.mutable_info()->set_confidence(1.0F);
    event.mutable_info()->set_page_count(static_cast<uint32_t>(pages_.size()));
    stream->Write(event);
    for (const auto& page : pages_) {
      event.Clear();
      *event.mutable_page() = page;
      stream->Write(event);
    }
    event.Clear();
    *event.mutable_document() = document_;
    stream->Write(event);
    event.Clear();
    auto* status = event.mutable_status();
    status->set_pages_extracted(static_cast<uint32_t>(pages_.size()));
    for (const uint32_t page : extraction_ocr_pages_) {
      auto* reasons = status->add_extraction_ocr_reasons();
      reasons->set_page(page);
      reasons->add_reasons(pdfv1::OCR_REASON_SUSPECTED_GARBLED);
    }
    status->set_has_invisible_text(invisible_text_);
    status->set_has_encoding_issues(std::ranges::any_of(
        pages_, [](const pdfv1::PageMarkdown& page) { return page.encoding_issues(); }));
    stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  std::vector<pdfv1::PageMarkdown> pages_;
  docv1::Document document_;
  std::vector<uint32_t> extraction_ocr_pages_;
  bool invisible_text_;
};

pdfv1::PageMarkdown pdf_page(uint32_t page_no, const std::string& markdown,
                             bool needs_ocr = false) {
  pdfv1::PageMarkdown page;
  page.set_page_no(page_no);
  page.set_markdown(markdown);
  page.set_needs_ocr(needs_ocr);
  return page;
}

// The OCRmyPDF shape: a page image behind an invisible OCR layer on every
// page. Detection counts the hidden text and says TEXT_BASED with no OCR
// pages; extraction leaves the hidden layer out, so every page is empty and
// the fold's only text sits in the invisible layer.
void verify_pdf_searchable_scan_refuses_the_fast_path() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  auto* hidden = document.add_texts()->mutable_text()->mutable_base();
  hidden->set_self_ref("#/texts/0");
  hidden->set_content_layer(docv1::CONTENT_LAYER_INVISIBLE);
  hidden->set_text("the scanned contract's OCR layer");
  ScriptedPdfService service({pdf_page(1, ""), pdf_page(2, "  \n")}, document, {},
                             /*invisible_text=*/true);
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.classification.invisible_text,
          "the trailer's has_invisible_text rides the classification");
  require(result.classification.empty_body,
          "a fold whose only text is invisible has no body");
  require(result.classification.pages_needing_ocr == std::vector<int>({1, 2}),
          "every empty page of a document that drew invisible text needs OCR");
  bool warned = false;
  for (const auto& warning : result.outcome.warnings) {
    if (warning.message.contains("invisible text")) warned = true;
  }
  require(warned, "the invisible text layer is warned about");
  const auto route = grparse::route_pdf_by_classification(result.classification);
  require(!route.fast_path && route.ocr_pages == std::vector<int>({1, 2}),
          "a searchable scan routes its pages to recognition instead of fast-pathing");
}

// A mostly-text document whose scanned page the 8-page detection sample
// missed: the empty page drew a picture, a garbled page is convicted by the
// pass that read it, and a blank page that is neither stays out.
void verify_pdf_extraction_verdicts_name_ocr_pages() {
  docv1::Document document = canned_document("pdf");
  auto* picture = document.add_pictures();
  picture->set_self_ref("#/pictures/0");
  picture->mutable_parent()->set_ref("#/body");
  picture->add_prov()->set_page_no(2);
  ScriptedPdfService service(
      {pdf_page(1, "# report"), pdf_page(2, ""), pdf_page(3, "8VceZWZTReV", /*needs_ocr=*/true),
       pdf_page(4, "body"), pdf_page(5, "")},
      document, /*extraction_ocr_pages=*/{4}, /*invisible_text=*/false);
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(!result.classification.empty_body && !result.classification.invisible_text,
          "a fold with body text is not empty");
  require(result.classification.pages_needing_ocr == std::vector<int>({2, 3, 4}),
          "the pictured empty page, the needs_ocr page, and the trailer's verdict page "
          "need OCR; the blank page does not");
  require(!grparse::route_pdf_by_classification(result.classification).fast_path,
          "a text-based document with extraction verdicts does not fast-path");
}

// The encoding verdict page by page: page 1 has a bad glyph in good words,
// page 2 is a broken font, page 3 has bad glyphs and is a scan besides, page
// 4 has good words and no verdict, page 5 is broken with no score and no
// verdict (court/2970254 page 3), and page 6 is broken by its score alone
// (court/4669632 page 29).
void verify_pdf_encoding_verdicts_are_kept_by_page() {
  auto bad_glyph = pdf_page(1, "the sum \uFFFD of");
  bad_glyph.set_encoding_issues(true);
  bad_glyph.set_garble_score(0.02);
  auto broken_font = pdf_page(2, "8VceZWZTReV", /*needs_ocr=*/true);
  broken_font.set_ocr_reason(pdfv1::OCR_REASON_SUSPECTED_GARBLED);
  broken_font.set_encoding_issues(true);
  broken_font.set_garble_score(0.47);
  auto scan = pdf_page(3, "the \uFFFD", /*needs_ocr=*/true);
  scan.set_ocr_reason(pdfv1::OCR_REASON_SCANNED);
  scan.set_encoding_issues(true);
  scan.set_garble_score(0.02);
  auto clean = pdf_page(4, "body");
  clean.set_garble_score(0.02);
  auto silent = pdf_page(5, "8VceZWZTReV");
  auto scored = pdf_page(6, "8VceZWZTReV");
  scored.set_garble_score(0.77);
  ScriptedPdfService service({bad_glyph, broken_font, scan, clean, silent, scored}, canned_document("pdf"), {},
                             /*invisible_text=*/false);
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  const auto route = grparse::route_pdf_by_classification(result.classification);
  require(!route.fast_path && !route.force_ocr, "recognition is decided page by page");
  const std::vector<int> all{1, 2, 3, 4, 5, 6};
  require(route.ocr_pages == all && route.distrusted_layers == all, "one broken page puts every layer in doubt");
  require(route.layers_to_check == std::vector<int>({1, 4}), "only the pages with good words have a layer to check");
}

// No OCR verdict anywhere, but the fold came back with nothing in it: an
// empty Document for a document with pages is not a parse result.
void verify_pdf_empty_fold_refuses_the_fast_path() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  ScriptedPdfService service({pdf_page(1, "")}, document, {}, /*invisible_text=*/false);
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.classification.empty_body && result.classification.pages_needing_ocr.empty(),
          "an empty fold is flagged without inventing OCR pages");
  const auto route = grparse::route_pdf_by_classification(result.classification);
  require(!route.fast_path && route.ocr_pages.empty(),
          "an empty fold leaves the CV path's own heuristic in charge");
}

void verify_pdf_collector_failure_is_an_outcome() {
  FailingPdfService service;
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(!result.outcome.success && result.outcome.code == grpc::StatusCode::UNAVAILABLE,
          "a collector panic surfaces as a failed, unavailable outcome");
  require(result.outcome.error.contains("lopdf panicked"),
          "the collector's own message survives");
  require(result.classification.pdf_class == grparse::PdfClass::kUnknown,
          "a failed stream carries no classification");
}

void verify_pdf_endpoint_configuration() {
  grparse::CollectorTargets targets;
  grparse::CollectorEndpoints unconfigured(targets);
  require(!unconfigured.has(parsev1::COLLECTOR_PDF),
          "an unset GRPARSE_PDF_TARGET leaves the collector unconfigured");
  targets.pdf = "pdf-inspector:50067";
  grparse::CollectorEndpoints configured(targets);
  require(configured.has(parsev1::COLLECTOR_PDF) &&
              configured.target(parsev1::COLLECTOR_PDF) == "pdf-inspector:50067",
          "the configured target resolves for the pdf collector");
  require(configured.channel(parsev1::COLLECTOR_PDF) != nullptr,
          "a configured target yields a channel");
}

void verify_pdf_plain_leg_returns_the_document() {
  FakePdfService service(pdfv1::PDF_TYPE_MIXED, {2});
  ServerFixture server(&service);
  const auto outcome = grparse::collect_pdf_document(server.channel(), "%PDF-fake");
  require(outcome.success && outcome.document.texts(0).text().base().text() == "from pdf",
          "the plain leg returns the collector's document whatever the class");
}

// Docling page_range → PdfOptions.first_page/last_page: an inclusive
// 1-indexed span costs two numbers however long it is, and never a page
// list; unset leaves the selection empty (all pages).
void verify_pdf_page_range_forwards_as_a_span() {
  FakePdfService service(pdfv1::PDF_TYPE_TEXT_BASED, {});
  ServerFixture server(&service);
  const auto unset =
      grparse::collect_pdf(server.channel(), "%PDF-fake", grparse::kNoCollectorDeadline);
  require(unset.outcome.success, "unset page_range still collects: " + unset.outcome.error);
  require(service.last_pages().empty() && !service.first_page() && !service.last_page(),
          "without page_range the collector selects no pages");

  const auto ranged = grparse::collect_pdf(server.channel(), "%PDF-fake",
                                           grparse::kNoCollectorDeadline,
                                           std::make_pair(2, 4));
  require(ranged.outcome.success, "page_range collect succeeds: " + ranged.outcome.error);
  require(service.last_pages().empty() && service.first_page() == 2U &&
              service.last_page() == 4U,
          "page_range forwards as the inclusive first_page/last_page span");

  const auto head = grparse::collect_pdf(server.channel(), "%PDF-fake",
                                         grparse::kNoCollectorDeadline, std::make_pair(1, 3));
  require(head.outcome.success, "a leading span collects: " + head.outcome.error);
  require(!service.first_page() && service.last_page() == 3U,
          "a span from page 1 leaves first_page at its default");

  // Docling's "to the end" span, (1, sys.maxsize) clamped to INT32_MAX on
  // this wire, is the whole document: no selection at all.
  const auto open_ended = grparse::collect_pdf(
      server.channel(), "%PDF-fake", grparse::kNoCollectorDeadline,
      std::make_pair(1, std::numeric_limits<int>::max()));
  require(open_ended.outcome.success, "open-ended page_range collects: " + open_ended.outcome.error);
  require(service.last_pages().empty() && !service.first_page() && !service.last_page(),
          "an open-ended span from page 1 selects nothing");

  // A tail far into a long document is still two numbers, not a list.
  const auto tail = grparse::collect_pdf(server.channel(), "%PDF-fake",
                                         grparse::kNoCollectorDeadline,
                                         std::make_pair(250000, std::numeric_limits<int>::max()));
  require(tail.outcome.success, "an open-ended tail collects: " + tail.outcome.error);
  require(service.last_pages().empty() && service.first_page() == 250000U &&
              !service.last_page(),
          "an open-ended span from a later page sends first_page alone");
}

// A trailer warning the vendored contract learned after the client was
// written still prints by its enum name, never as a bare number.
class OutOfRangePdfService final : public pdfv1::PdfParseService::Service {
 public:
  grpc::Status ParsePdf(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<pdfv1::ParsePdfResponse, pdfv1::ParsePdfRequest>* stream)
      override {
    pdfv1::ParsePdfRequest request;
    while (stream->Read(&request)) {
    }
    pdfv1::ParsePdfResponse event;
    event.mutable_info()->set_pdf_type(pdfv1::PDF_TYPE_TEXT_BASED);
    event.mutable_info()->set_page_count(2);
    stream->Write(event);
    event.Clear();
    *event.mutable_document() = canned_document("pdf");
    stream->Write(event);
    event.Clear();
    auto* warning = event.mutable_status()->add_warnings();
    warning->set_code(pdfv1::PARSE_WARNING_CODE_PAGES_OUT_OF_RANGE);
    warning->set_message("pages 7, 9 are past the end of a 2-page document");
    stream->Write(event);
    return grpc::Status::OK;
  }
};

void verify_pdf_out_of_range_warning_prints_by_name() {
  OutOfRangePdfService service;
  ServerFixture server(&service);
  const auto result = grparse::collect_pdf(server.channel(), "%PDF-fake");
  require(result.outcome.success, "pdf collection succeeds: " + result.outcome.error);
  require(result.outcome.warnings.size() == 1 &&
              result.outcome.warnings[0] ==
                  "PARSE_WARNING_CODE_PAGES_OUT_OF_RANGE: pages 7, 9 are past the end of a "
                  "2-page document",
          "the out-of-range trailer warning carries its code name");
}

}  // namespace

void verify_source_title_promotes_to_a_title_item() {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  docv1::TextItemBase* paragraph = document.add_texts()->mutable_text()->mutable_base();
  paragraph->set_self_ref("#/texts/0");
  paragraph->mutable_parent()->set_ref("#/body");
  paragraph->set_text("Byrd & Davis");
  document.mutable_body()->add_children()->set_ref("#/texts/0");
  require(!grparse::promote_source_title(&document), "no source title, nothing to promote");
  document.mutable_source_meta()->set_title("Baughman & Datron");
  require(grparse::promote_source_title(&document), "a source title becomes a title item");
  require(document.texts_size() == 2 && document.texts(1).has_title() &&
              document.texts(1).title().base().text() == "Baughman & Datron" &&
              document.texts(1).title().base().label() == docv1::DOC_ITEM_LABEL_TITLE,
          "the item carries the title text");
  require(document.body().children_size() == 2 &&
              document.body().children(0).ref() == "#/texts/1" &&
              document.body().children(1).ref() == "#/texts/0",
          "the title leads the body");
  require(document.texts(1).title().base().source(0).collector().collector() == "grparse" &&
              document.texts(1).title().base().source(0).collector().model() == "source-meta-title",
          "the item is attributed as derived from the collector's claim");
  require(!grparse::promote_source_title(&document), "a body with a title is left alone");
  require(!grparse::promote_source_title(nullptr), "a null document is a no-op");
}

int main() {
  return grparse_test::run_test_main({.on_failure = "FAILED", .on_success = "document collectors test passed"}, {
      verify_source_title_promotes_to_a_title_item,
      verify_asr_forwarded_enum_numbers_match_contract,
      verify_asr_request_model_needs_no_deployment_model,
      verify_asr_option_failure_status_survives,
      verify_asr_collects_document,
      verify_asr_surfaces_decode_warnings,
      verify_asr_forwards_pipeline_options,
      verify_transport_class_collapses_to_unavailable,
      verify_email_collects_document_and_warnings,
      verify_missing_trailer_fails,
      verify_email_html_body_folds_through_markup,
      verify_email_plain_body_skips_markup,
      verify_email_html_body_without_markup_warns,
      verify_xml_collects_document_and_formats_warnings,
      verify_caller_status_classes_survive,
      verify_inbound_deadline_bounds_a_hanging_collector,
      verify_cancellation_ends_a_hanging_collector,
      verify_silent_collector_fails_on_keepalive,
      verify_ebcdic_forwards_layout_and_collects,
      verify_ebcdic_without_layout_never_dials,
      verify_epub_collects_document,
      verify_missing_document_event_fails,
      verify_epub_book_folds_chapters_and_images,
      verify_epub_book_stream_has_a_byte_cap,
      verify_epub_book_dials_chapters_while_the_stream_is_in_flight,
      verify_epub_book_folds_chapters_in_spine_order,
      verify_epub_book_without_markup_keeps_the_skeleton,
      verify_epub_book_survives_a_failing_chapter,
      verify_markup_forwards_hint_and_collects,
      verify_lol_html_forwards_rules_and_folds,
      verify_lol_html_decodes_json_ld,
      verify_lol_html_without_rules_never_dials,
      verify_lol_html_in_band_error_is_terminal,
      verify_lol_html_captures_page_identity,
      verify_lol_html_folds_full_api_surface,
      verify_lol_html_reassembles_raw_text_chunks,
      verify_lol_html_instance_identity_and_raw_nodes,
      verify_fastwarc_folds_records_and_warnings,
      verify_fastwarc_captures_web_provenance,
      verify_fastwarc_response_supersedes_the_request_record,
      verify_fastwarc_framing_error_keeps_records,
      verify_fastwarc_framing_error_without_a_position_states_no_offset,
      verify_fastwarc_lost_framing_without_records_is_a_failure,
      verify_fastwarc_payload_read_failure_keeps_the_open_record,
      verify_fastwarc_transport_failure_without_records,
      verify_fastwarc_transport_failure_after_records_is_typed,
      verify_fastwarc_truncates_payload_text,
      verify_fastwarc_payload_text_is_utf8,
      verify_fastwarc_leaves_an_encoded_payload_out,
      verify_fastwarc_streams_both_ways_without_deadlock,
      verify_fastwarc_deadline_is_a_failure,
      verify_calamine_folds_sheets,
      verify_calamine_falls_back_to_handles_on_unimplemented,
      verify_calamine_stream_failures,
      verify_calamine_sheet_failure_still_closes,
      verify_calamine_cuts_a_sheet_table_to_its_used_range,
      verify_calamine_terminal_error_does_not_wait_out_the_deadline,
      verify_calamine_unreachable_endpoint_degrades,
      verify_calamine_fanout_merges_without_a_second_body,
      verify_calamine_fanout_keeps_its_body_when_the_primary_failed,
      verify_calamine_partial_read_keeps_libreoffice_cells,
      verify_calamine_handle_partial_read_keeps_libreoffice_cells,
      verify_pdf_collects_document_classification_and_warnings,
      verify_pdf_scanned_reports_the_ocr_page_set,
      verify_pdf_routing_decision_logic,
      verify_pdf_ocr_recommendation_routing,
      verify_pdf_encoding_issues_defeat_the_fast_path,
      verify_encoding_issues_on_named_pages_distrust_only_those,
      verify_pdf_encoding_verdicts_are_kept_by_page,
      verify_pdf_searchable_scan_refuses_the_fast_path,
      verify_pdf_extraction_verdicts_name_ocr_pages,
      verify_pdf_empty_fold_refuses_the_fast_path,
      verify_pdf_collector_failure_is_an_outcome,
      verify_pdf_endpoint_configuration,
      verify_pdf_plain_leg_returns_the_document,
      verify_pdf_page_range_forwards_as_a_span,
      verify_pdf_out_of_range_warning_prints_by_name,
  });
}
