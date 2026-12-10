#include "asr_audio_fold.h"

#include <cstdint>
#include <string>
#include <utility>

#include <google/protobuf/repeated_ptr_field.h>

namespace asrv1 = ai::pipestream::asr::v1;
namespace docv1 = ai::pipestream::document::v1;

namespace grparse {
namespace {

// The wire name grpc-asr stamps on its items (collector_name(COLLECTOR_ASR)).
constexpr const char* kCollector = "asr";

// The reading of `model` in `readings`, added at the end when this is the
// first the stream says of it.
template <typename Reading>
Reading& reading_of(std::vector<Reading>& readings, const std::string& model) {
  for (Reading& reading : readings) {
    if (reading.analysis.source().model() == model) return reading;
  }
  Reading& added = readings.emplace_back();
  docv1::CollectorSource* source = added.analysis.mutable_source();
  source->set_collector(kCollector);
  source->set_model(model);
  return added;
}

// The index, time and channel every window event carries, on the
// Document's window of the same kind. Milliseconds are whole on the wire
// and exact as a double.
template <typename Event, typename Window>
void place_window(const Event& event, Window* window) {
  window->set_index(event.index());
  docv1::TimeSpan* time = window->mutable_time();
  time->set_start_ms(static_cast<double>(event.start_ms()));
  time->set_end_ms(static_cast<double>(event.end_ms()));
  if (event.has_channel()) window->set_channel(event.channel());
}

void on_window(const asrv1::AudioEventWindow& event, docv1::SoundEventAnalysis* analysis) {
  docv1::SoundEventWindow* window = analysis->add_windows();
  place_window(event, window);
  for (const asrv1::AudioEventTag& tag : event.tags()) {
    docv1::SoundEventTag* out = window->add_tags();
    out->set_class_index(tag.class_index());
    out->set_label(tag.label());
    out->set_score(tag.score());
  }
}

void on_window(const asrv1::LanguageIdWindow& event, docv1::SpokenLanguageAnalysis* analysis) {
  docv1::SpokenLanguageWindow* window = analysis->add_windows();
  place_window(event, window);
  for (const asrv1::LanguageScore& score : event.languages()) {
    docv1::SpokenLanguageScore* out = window->add_scores();
    out->set_class_index(score.class_index());
    out->set_language(score.language());
    out->set_name(score.name());
    out->set_score(score.score());
  }
}

void on_window(const asrv1::AudioCaptionWindow& event, docv1::AudioCaptionAnalysis* analysis) {
  docv1::AudioCaptionWindow* window = analysis->add_windows();
  place_window(event, window);
  window->set_text(event.text());
  window->set_prompt_tokens(event.prompt_tokens());
  window->set_generated_tokens(event.generated_tokens());
  window->set_truncated(event.truncated());
}

// Both embedding events have one shape and fold into one window message.
template <typename Event, typename Analysis>
void on_embedding_window(const Event& event, Analysis* analysis) {
  docv1::MediaEmbeddingWindow* window = analysis->add_windows();
  place_window(event, window);
  *window->mutable_values() = event.values();
}

void on_summary(const asrv1::AudioEventSummary& summary, docv1::SoundEventAnalysis* analysis) {
  analysis->set_window_count(summary.window_count());
  analysis->set_tagged_duration_ms(static_cast<double>(summary.tagged_duration_ms()));
  for (const asrv1::AudioEventClassSummary& heard : summary.classes()) {
    docv1::SoundEventClass* out = analysis->add_classes();
    out->set_class_index(heard.class_index());
    out->set_label(heard.label());
    out->set_max_score(heard.max_score());
    out->set_mean_score(heard.mean_score());
    out->set_reported_duration_ms(static_cast<double>(heard.reported_duration_ms()));
    out->set_reported_window_count(heard.reported_window_count());
  }
}

void on_summary(const asrv1::SpeakerEmbeddingSummary& summary,
                docv1::SpeakerEmbeddingAnalysis* analysis) {
  analysis->set_window_count(summary.window_count());
  analysis->set_dimensions(summary.dimensions());
  analysis->set_embedded_duration_ms(static_cast<double>(summary.embedded_duration_ms()));
  analysis->set_hop_ms(summary.hop_ms());
}

void on_summary(const asrv1::LanguageIdSummary& summary,
                docv1::SpokenLanguageAnalysis* analysis) {
  analysis->set_window_count(summary.window_count());
  analysis->set_scored_duration_ms(static_cast<double>(summary.scored_duration_ms()));
  for (const asrv1::LanguageSummary& language : summary.languages()) {
    docv1::SpokenLanguage* out = analysis->add_languages();
    out->set_class_index(language.class_index());
    out->set_language(language.language());
    out->set_name(language.name());
    out->set_mean_score(language.mean_score());
    out->set_max_score(language.max_score());
    out->set_top_window_count(language.top_window_count());
  }
}

void on_summary(const asrv1::AudioEmbeddingSummary& summary,
                docv1::AudioEmbeddingAnalysis* analysis) {
  analysis->set_window_count(summary.window_count());
  analysis->set_dimensions(summary.dimensions());
  analysis->set_embedded_duration_ms(static_cast<double>(summary.embedded_duration_ms()));
  analysis->set_hop_ms(summary.hop_ms());
  analysis->set_sample_rate_hz(summary.sample_rate_hz());
}

void on_summary(const asrv1::AudioCaptionSummary& summary,
                docv1::AudioCaptionAnalysis* analysis) {
  analysis->set_window_count(summary.window_count());
  analysis->set_captioned_duration_ms(static_cast<double>(summary.captioned_duration_ms()));
  analysis->set_window_ms(summary.window_ms());
  analysis->set_max_tokens(summary.max_tokens());
  analysis->set_generated_tokens(summary.generated_tokens());
  analysis->set_truncated_count(summary.truncated_count());
}

// Moves the readings of one kind onto their MediaMeta list, checking each
// against the trailer's count on the way. `kind` names the windows in a
// warning ("sound event").
template <typename Reading, typename Analysis>
void place_readings(std::vector<Reading>& readings, const char* kind,
                    google::protobuf::RepeatedPtrField<Analysis>* slot,
                    std::vector<Warning>* warnings) {
  if (!slot->empty()) return;
  for (Reading& reading : readings) {
    const uint64_t arrived = static_cast<uint64_t>(reading.analysis.windows_size());
    const std::string model = "\"" + reading.analysis.source().model() + "\"";
    if (!reading.summarized) {
      Warning warning(docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH,
                      std::string("asr: ") + std::to_string(arrived) + " " + kind +
                          " window(s) arrived from model " + model +
                          " and the trailer has no summary for them");
      warning.count = arrived;
      warnings->push_back(std::move(warning));
    } else if (reading.analysis.window_count() != arrived) {
      Warning warning(docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH,
                      std::string("asr: the trailer counts ") +
                          std::to_string(reading.analysis.window_count()) + " " + kind +
                          " window(s) from model " + model + " and " + std::to_string(arrived) +
                          " arrived");
      warning.count = arrived;
      warnings->push_back(std::move(warning));
    }
    *slot->Add() = std::move(reading.analysis);
  }
  readings.clear();
}

}  // namespace

void AsrAudioFold::consume(const asrv1::TranscribeResponse& event) {
  switch (event.event_case()) {
    case asrv1::TranscribeResponse::kAudioEvents:
      on_window(event.audio_events(),
                &reading_of(sound_events_, event.audio_events().model()).analysis);
      return;
    case asrv1::TranscribeResponse::kSpeakerEmbedding:
      on_embedding_window(
          event.speaker_embedding(),
          &reading_of(speaker_embeddings_, event.speaker_embedding().model()).analysis);
      return;
    case asrv1::TranscribeResponse::kLanguageId:
      on_window(event.language_id(),
                &reading_of(spoken_languages_, event.language_id().model()).analysis);
      return;
    case asrv1::TranscribeResponse::kAudioEmbedding:
      on_embedding_window(
          event.audio_embedding(),
          &reading_of(audio_embeddings_, event.audio_embedding().model()).analysis);
      return;
    case asrv1::TranscribeResponse::kAudioCaption:
      on_window(event.audio_caption(),
                &reading_of(audio_captions_, event.audio_caption().model()).analysis);
      return;
    case asrv1::TranscribeResponse::kComplete: {
      // A summary is set only for a model that was asked for, and it is
      // there even when the media had no audio for a single window.
      const asrv1::TranscriptComplete& complete = event.complete();
      if (complete.has_audio_event_summary()) {
        auto& reading = reading_of(sound_events_, complete.audio_event_summary().model());
        on_summary(complete.audio_event_summary(), &reading.analysis);
        reading.summarized = true;
      }
      if (complete.has_speaker_embedding_summary()) {
        auto& reading =
            reading_of(speaker_embeddings_, complete.speaker_embedding_summary().model());
        on_summary(complete.speaker_embedding_summary(), &reading.analysis);
        reading.summarized = true;
      }
      if (complete.has_language_id_summary()) {
        auto& reading = reading_of(spoken_languages_, complete.language_id_summary().model());
        on_summary(complete.language_id_summary(), &reading.analysis);
        reading.summarized = true;
      }
      if (complete.has_audio_embedding_summary()) {
        auto& reading =
            reading_of(audio_embeddings_, complete.audio_embedding_summary().model());
        on_summary(complete.audio_embedding_summary(), &reading.analysis);
        reading.summarized = true;
      }
      if (complete.has_audio_caption_summary()) {
        auto& reading = reading_of(audio_captions_, complete.audio_caption_summary().model());
        on_summary(complete.audio_caption_summary(), &reading.analysis);
        reading.summarized = true;
      }
      return;
    }
    default:
      return;
  }
}

void AsrAudioFold::apply(docv1::Document* document, std::vector<Warning>* warnings) {
  if (sound_events_.empty() && speaker_embeddings_.empty() && spoken_languages_.empty() &&
      audio_embeddings_.empty() && audio_captions_.empty()) {
    return;
  }
  docv1::MediaMeta* media = document->mutable_media();
  place_readings(sound_events_, "sound event", media->mutable_sound_events(), warnings);
  place_readings(speaker_embeddings_, "speaker embedding", media->mutable_speaker_embeddings(),
                 warnings);
  place_readings(spoken_languages_, "spoken language", media->mutable_spoken_languages(),
                 warnings);
  place_readings(audio_embeddings_, "audio embedding", media->mutable_audio_embeddings(),
                 warnings);
  place_readings(audio_captions_, "audio caption", media->mutable_audio_captions(), warnings);
}

}  // namespace grparse
