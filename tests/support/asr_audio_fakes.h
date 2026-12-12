// A scripted grpc-asr for the audio model tests: it reads the request,
// keeps the options it was sent, then plays back the events a test staged
// and ends with the status the test chose.  The event builders make one
// stream event each, the way grpc-asr shapes them (asr_service.proto).
// Header only, and test-only: nothing under src/ or include/ may include it.
#ifndef GRPARSE_TESTS_SUPPORT_ASR_AUDIO_FAKES_H
#define GRPARSE_TESTS_SUPPORT_ASR_AUDIO_FAKES_H

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/asr/v1/asr_service.grpc.pb.h"
#include "ai/pipestream/document/v1/document.pb.h"

namespace grparse_test {

class ScriptedAsrService final : public ai::pipestream::asr::v1::AsrService::Service {
 public:
  // The events to play back, in order, and the status that ends the call.
  std::vector<ai::pipestream::asr::v1::TranscribeResponse> script;
  grpc::Status status = grpc::Status::OK;
  // The options of the last call.
  ai::pipestream::asr::v1::TranscribeOptions last_options;

  grpc::Status Transcribe(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<ai::pipestream::asr::v1::TranscribeResponse,
                               ai::pipestream::asr::v1::TranscribeRequest>* stream) override {
    ai::pipestream::asr::v1::TranscribeRequest request;
    while (stream->Read(&request)) {
      if (request.has_options()) last_options = request.options();
    }
    for (const auto& event : script) stream->Write(event);
    return status;
  }
};

class AsrServerFixture {
 public:
  explicit AsrServerFixture(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(service);
    server_ = builder.BuildAndStart();
    if (server_ == nullptr || port_ == 0) {
      throw std::runtime_error("scripted asr server failed to start");
    }
  }
  ~AsrServerFixture() {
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

// The Document grpc-asr folds for a short clip: one transcript text and the
// media facts its own fold writes.
inline ai::pipestream::asr::v1::TranscribeResponse document_event() {
  namespace docv1 = ai::pipestream::document::v1;
  ai::pipestream::asr::v1::TranscribeResponse event;
  docv1::Document* document = event.mutable_document();
  document->mutable_body()->set_self_ref("#/body");
  document->mutable_furniture()->set_self_ref("#/furniture");
  auto* base = document->add_texts()->mutable_text()->mutable_base();
  base->set_self_ref("#/texts/0");
  base->mutable_parent()->set_ref("#/body");
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_text("spoken transcript");
  base->add_source()->mutable_collector()->set_collector("asr");
  document->mutable_body()->add_children()->set_ref("#/texts/0");
  document->mutable_media()->set_duration_ms(12500.0);
  document->mutable_media()->add_speakers("S1");
  return event;
}

// A bare trailer; a test adds the summaries it needs.
inline ai::pipestream::asr::v1::TranscribeResponse complete_event() {
  ai::pipestream::asr::v1::TranscribeResponse event;
  event.mutable_complete()->set_language("en");
  return event;
}

struct Tag {
  uint32_t class_index;
  const char* label;
  float score;
};

inline ai::pipestream::asr::v1::TranscribeResponse tag_window(
    const char* model, uint32_t index, uint64_t start_ms, uint64_t end_ms,
    std::optional<uint32_t> channel, std::initializer_list<Tag> tags) {
  ai::pipestream::asr::v1::TranscribeResponse event;
  auto* window = event.mutable_audio_events();
  window->set_model(model);
  window->set_index(index);
  window->set_start_ms(start_ms);
  window->set_end_ms(end_ms);
  if (channel.has_value()) window->set_channel(*channel);
  for (const Tag& tag : tags) {
    auto* out = window->add_tags();
    out->set_class_index(tag.class_index);
    out->set_label(tag.label);
    out->set_score(tag.score);
  }
  return event;
}

struct Language {
  uint32_t class_index;
  const char* language;
  const char* name;
  float score;
};

inline ai::pipestream::asr::v1::TranscribeResponse language_window(
    const char* model, uint32_t index, uint64_t start_ms, uint64_t end_ms,
    std::initializer_list<Language> languages) {
  ai::pipestream::asr::v1::TranscribeResponse event;
  auto* window = event.mutable_language_id();
  window->set_model(model);
  window->set_index(index);
  window->set_start_ms(start_ms);
  window->set_end_ms(end_ms);
  for (const Language& language : languages) {
    auto* out = window->add_languages();
    out->set_class_index(language.class_index);
    out->set_language(language.language);
    out->set_name(language.name);
    out->set_score(language.score);
  }
  return event;
}

inline ai::pipestream::asr::v1::TranscribeResponse speaker_window(
    const char* model, uint32_t index, uint64_t start_ms, uint64_t end_ms,
    std::initializer_list<float> values) {
  ai::pipestream::asr::v1::TranscribeResponse event;
  auto* window = event.mutable_speaker_embedding();
  window->set_model(model);
  window->set_index(index);
  window->set_start_ms(start_ms);
  window->set_end_ms(end_ms);
  for (const float value : values) window->add_values(value);
  return event;
}

inline ai::pipestream::asr::v1::TranscribeResponse audio_window(
    const char* model, uint32_t index, uint64_t start_ms, uint64_t end_ms,
    std::initializer_list<float> values) {
  ai::pipestream::asr::v1::TranscribeResponse event;
  auto* window = event.mutable_audio_embedding();
  window->set_model(model);
  window->set_index(index);
  window->set_start_ms(start_ms);
  window->set_end_ms(end_ms);
  for (const float value : values) window->add_values(value);
  return event;
}

inline ai::pipestream::asr::v1::TranscribeResponse caption_window(
    const char* model, uint32_t index, uint64_t start_ms, uint64_t end_ms, const char* text,
    uint32_t prompt_tokens, uint32_t generated_tokens, bool truncated) {
  ai::pipestream::asr::v1::TranscribeResponse event;
  auto* window = event.mutable_audio_caption();
  window->set_model(model);
  window->set_index(index);
  window->set_start_ms(start_ms);
  window->set_end_ms(end_ms);
  window->set_text(text);
  window->set_prompt_tokens(prompt_tokens);
  window->set_generated_tokens(generated_tokens);
  window->set_truncated(truncated);
  return event;
}

}  // namespace grparse_test

#endif
