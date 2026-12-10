// Proves the audio models beside the transcript end to end on the ASR leg:
// the five AsrPipelineOptions messages sit at their tags and reach
// grpc-asr's TranscribeOptions over a real loopback call, and what the
// stream says the models heard (window events, the trailer's summaries) is
// folded onto the Document's typed MediaMeta slots, with a count that does
// not add up reported as a typed warning.

#include <optional>
#include <string>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <grpcpp/grpcpp.h>

#include "ai/pipestream/asr/v1/asr_service.grpc.pb.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "grparse/document_collectors.h"
#include "support/asr_audio_fakes.h"
#include "support/check.h"

namespace asrv1 = ai::pipestream::asr::v1;
namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using grparse_test::AsrServerFixture;
using grparse_test::ScriptedAsrService;
using grparse_test::require;
using grparse_test::require_equal;

grparse::CollectorOutcome collect(const AsrServerFixture& server,
                                  const std::optional<parsev1::AsrPipelineOptions>& options) {
  return grparse::collect_asr_document(server.channel(), "small", "clip.wav",
                                       std::string(64U, 'x'), options);
}

void require_field(const google::protobuf::Descriptor* message, int number, const char* name,
                   const google::protobuf::Descriptor* type, bool repeated) {
  const auto* field = message->FindFieldByNumber(number);
  const std::string where = std::string(message->name()) + " tag " + std::to_string(number);
  require(field != nullptr, where + " exists");
  require_equal(std::string(field->name()), std::string(name), where + " name");
  require(field->message_type() == type, where + " carries " + std::string(type->name()));
  require(field->is_repeated() == repeated, where + " cardinality");
}

void verify_tags() {
  const auto* options = parsev1::AsrPipelineOptions::descriptor();
  const auto* transcribe = asrv1::TranscribeOptions::descriptor();
  struct Row {
    int option_tag;
    int transcribe_tag;
    const char* name;
    const google::protobuf::Descriptor* type;
  };
  const Row rows[] = {
      {21, 23, "audio_events", asrv1::AudioEventOptions::descriptor()},
      {22, 24, "speaker_embeddings", asrv1::SpeakerEmbeddingOptions::descriptor()},
      {23, 25, "language_id", asrv1::LanguageIdOptions::descriptor()},
      {24, 26, "audio_embeddings", asrv1::AudioEmbeddingOptions::descriptor()},
      {25, 27, "audio_captions", asrv1::AudioCaptionOptions::descriptor()},
  };
  for (const Row& row : rows) {
    require_field(options, row.option_tag, row.name, row.type, false);
    require_field(transcribe, row.transcribe_tag, row.name, row.type, false);
  }
  const auto* media = docv1::MediaMeta::descriptor();
  require_field(media, 10, "sound_events", docv1::SoundEventAnalysis::descriptor(), true);
  require_field(media, 11, "speaker_embeddings", docv1::SpeakerEmbeddingAnalysis::descriptor(),
                true);
  require_field(media, 12, "spoken_languages", docv1::SpokenLanguageAnalysis::descriptor(), true);
  require_field(media, 13, "audio_embeddings", docv1::AudioEmbeddingAnalysis::descriptor(), true);
  require_field(media, 14, "audio_captions", docv1::AudioCaptionAnalysis::descriptor(), true);
}

void verify_nothing_asked_nothing_sent() {
  ScriptedAsrService service;
  service.script = {grparse_test::document_event(), grparse_test::complete_event()};
  AsrServerFixture server(&service);
  for (const auto& options :
       {std::optional<parsev1::AsrPipelineOptions>(), std::optional(parsev1::AsrPipelineOptions())}) {
    const auto outcome = collect(server, options);
    require(outcome.success, "plain asr call succeeds: " + outcome.error);
    require(!service.last_options.has_audio_events() &&
                !service.last_options.has_speaker_embeddings() &&
                !service.last_options.has_language_id() &&
                !service.last_options.has_audio_embeddings() &&
                !service.last_options.has_audio_captions(),
            "no audio model is asked for unless the request names one");
    require(outcome.document.SerializeAsString() ==
                grparse_test::document_event().document().SerializeAsString(),
            "a stream without audio model events leaves the Document as grpc-asr sent it");
    require(outcome.warnings.empty(), "and adds no warning");
  }
}

void verify_options_forwarded() {
  ScriptedAsrService service;
  service.script = {grparse_test::document_event(), grparse_test::complete_event()};
  AsrServerFixture server(&service);

  parsev1::AsrPipelineOptions options;
  options.mutable_audio_events();  // empty: every field at the server default
  options.mutable_speaker_embeddings()->set_model("ecapa-voxceleb");
  options.mutable_speaker_embeddings()->set_hop_ms(1500);
  options.mutable_language_id()->set_top_k(3);
  options.mutable_audio_embeddings()->set_model("clap-htsat-unfused");
  options.mutable_audio_embeddings()->set_hop_ms(5000);
  options.mutable_audio_captions()->set_model("qwen3-omni-captioner");
  options.mutable_audio_captions()->set_window_ms(20000);
  options.mutable_audio_captions()->set_max_tokens(256);
  require(collect(server, options).success, "asr call with every audio model succeeds");
  const asrv1::TranscribeOptions& sent = service.last_options;
  require(sent.has_audio_events() && sent.audio_events().model().empty() &&
              sent.audio_events().top_k() == 0 && !sent.audio_events().has_min_score(),
          "an empty AudioEventOptions is forwarded as set and empty");
  require(sent.speaker_embeddings().model() == "ecapa-voxceleb" &&
              sent.speaker_embeddings().hop_ms() == 1500,
          "speaker_embeddings forwarded with its values");
  require(sent.has_language_id() && sent.language_id().top_k() == 3 &&
              sent.language_id().model().empty(),
          "language_id forwarded with its values");
  require(sent.audio_embeddings().model() == "clap-htsat-unfused" &&
              sent.audio_embeddings().hop_ms() == 5000,
          "audio_embeddings forwarded with its values");
  require(sent.audio_captions().model() == "qwen3-omni-captioner" &&
              sent.audio_captions().window_ms() == 20000 &&
              sent.audio_captions().max_tokens() == 256,
          "audio_captions forwarded with its values");

  parsev1::AsrPipelineOptions tags_only;
  tags_only.mutable_audio_events()->set_model("ced-base");
  tags_only.mutable_audio_events()->set_top_k(4);
  tags_only.mutable_audio_events()->set_min_score(0.0f);
  require(collect(server, tags_only).success, "asr call with tags only succeeds");
  require(service.last_options.audio_events().model() == "ced-base" &&
              service.last_options.audio_events().top_k() == 4 &&
              service.last_options.audio_events().has_min_score() &&
              service.last_options.audio_events().min_score() == 0.0f,
          "audio_events keeps an explicit zero min_score");
  require(!service.last_options.has_speaker_embeddings() &&
              !service.last_options.has_language_id() &&
              !service.last_options.has_audio_embeddings() &&
              !service.last_options.has_audio_captions(),
          "asking for one model asks for no other");
}

// Every event kind once or more, the document in the middle of the stream,
// two channels of tags: the Document carries all of it, typed.
void verify_fold() {
  ScriptedAsrService service;
  service.script = {
      grparse_test::tag_window("ced-base", 0, 0, 10120, 0, {{0, "Speech", 0.91f}, {137, "Music", 0.4f}}),
      grparse_test::tag_window("ced-base", 0, 0, 10120, 1, {}),
      grparse_test::speaker_window("ecapa-voxceleb", 0, 0, 3000, {0.5f, -1.25f, 2.0f}),
      grparse_test::document_event(),
      grparse_test::language_window("voxlingua107-ecapa", 0, 0, 3000,
                                    {{20, "en", "English", 0.8f}, {19, "de", "German", 0.15f}}),
      grparse_test::audio_window("clap-htsat-unfused", 0, 0, 10000, {0.6f, 0.8f}),
      grparse_test::tag_window("ced-base", 1, 10120, 12500, 0, {{74, "Dog", 0.33f}}),
      grparse_test::speaker_window("ecapa-voxceleb", 1, 3000, 6000, {0.25f, 0.0f, -3.5f}),
      grparse_test::tag_window("ced-base", 1, 10120, 12500, 1, {}),
      grparse_test::caption_window("qwen3-omni-captioner", 0, 0, 12500,
                                   "A woman speaks over quiet music; a dog barks once.", 163, 14,
                                   true),
  };
  asrv1::TranscribeResponse trailer = grparse_test::complete_event();
  auto* complete = trailer.mutable_complete();
  auto* tags = complete->mutable_audio_event_summary();
  tags->set_model("ced-base");
  tags->set_window_count(4);
  tags->set_tagged_duration_ms(25000);
  auto* speech = tags->add_classes();
  speech->set_class_index(0);
  speech->set_label("Speech");
  speech->set_max_score(0.91f);
  speech->set_mean_score(0.37f);
  speech->set_reported_duration_ms(10120);
  speech->set_reported_window_count(1);
  auto* speakers = complete->mutable_speaker_embedding_summary();
  speakers->set_model("ecapa-voxceleb");
  speakers->set_window_count(2);
  speakers->set_dimensions(3);
  speakers->set_embedded_duration_ms(6000);
  speakers->set_hop_ms(3000);
  auto* languages = complete->mutable_language_id_summary();
  languages->set_model("voxlingua107-ecapa");
  languages->set_window_count(1);
  languages->set_scored_duration_ms(3000);
  auto* english = languages->add_languages();
  english->set_class_index(20);
  english->set_language("en");
  english->set_name("English");
  english->set_mean_score(0.8f);
  english->set_max_score(0.8f);
  english->set_top_window_count(1);
  auto* sounds = complete->mutable_audio_embedding_summary();
  sounds->set_model("clap-htsat-unfused");
  sounds->set_window_count(1);
  sounds->set_dimensions(2);
  sounds->set_embedded_duration_ms(10000);
  sounds->set_hop_ms(10000);
  sounds->set_sample_rate_hz(48000);
  auto* captions = complete->mutable_audio_caption_summary();
  captions->set_model("qwen3-omni-captioner");
  captions->set_window_count(1);
  captions->set_captioned_duration_ms(12500);
  captions->set_window_ms(30000);
  captions->set_max_tokens(14);
  captions->set_generated_tokens(14);
  captions->set_truncated_count(1);
  service.script.push_back(trailer);
  AsrServerFixture server(&service);

  const auto outcome = collect(server, std::nullopt);
  require(outcome.success, "asr call with audio model events succeeds: " + outcome.error);
  require(outcome.warnings.empty(), "counts that add up leave no warning");
  const docv1::MediaMeta& media = outcome.document.media();
  require(media.duration_ms() == 12500.0 && media.speakers_size() == 1,
          "what grpc-asr's own fold wrote on MediaMeta is kept");

  require_equal(media.sound_events_size(), 1, "one sound event analysis per model");
  const docv1::SoundEventAnalysis& events = media.sound_events(0);
  require(events.source().collector() == "asr" && events.source().model() == "ced-base",
          "the analysis names its collector and model");
  require(events.window_count() == 4 && events.tagged_duration_ms() == 25000.0,
          "the summary's count and duration are on the analysis");
  require(events.classes_size() == 1 && events.classes(0).class_index() == 0 &&
              events.classes(0).label() == "Speech" && events.classes(0).max_score() == 0.91f &&
              events.classes(0).mean_score() == 0.37f &&
              events.classes(0).reported_duration_ms() == 10120.0 &&
              events.classes(0).reported_window_count() == 1,
          "the class summary is carried whole");
  require_equal(events.windows_size(), 4, "every tag window is on the analysis");
  const docv1::SoundEventWindow& first = events.windows(0);
  require(first.index() == 0 && first.time().start_ms() == 0.0 &&
              first.time().end_ms() == 10120.0 && first.has_channel() && first.channel() == 0 &&
              !first.time().has_track() && !first.time().has_speaker(),
          "a window keeps its index, time and channel");
  require(first.tags_size() == 2 && first.tags(0).class_index() == 0 &&
              first.tags(0).label() == "Speech" && first.tags(0).score() == 0.91f &&
              first.tags(1).class_index() == 137 && first.tags(1).label() == "Music",
          "a window keeps its tags in order");
  require(events.windows(1).channel() == 1 && events.windows(1).tags_size() == 0,
          "a window that heard nothing is kept, empty");
  require(events.windows(2).index() == 1 && events.windows(2).time().start_ms() == 10120.0 &&
              events.windows(2).time().end_ms() == 12500.0 &&
              events.windows(2).tags(0).label() == "Dog",
          "windows stay in stream order");

  require_equal(media.speaker_embeddings_size(), 1, "one speaker embedding analysis");
  const docv1::SpeakerEmbeddingAnalysis& voices = media.speaker_embeddings(0);
  require(voices.source().collector() == "asr" && voices.source().model() == "ecapa-voxceleb" &&
              voices.window_count() == 2 && voices.dimensions() == 3 &&
              voices.embedded_duration_ms() == 6000.0 && voices.hop_ms() == 3000,
          "the speaker embedding summary is carried whole");
  require(voices.windows_size() == 2 && !voices.windows(0).has_channel() &&
              voices.windows(1).index() == 1 && voices.windows(1).time().start_ms() == 3000.0 &&
              voices.windows(1).time().end_ms() == 6000.0,
          "speaker embedding windows keep index and time, and no channel when none was sent");
  require(voices.windows(0).values_size() == 3 && voices.windows(0).values(0) == 0.5f &&
              voices.windows(0).values(1) == -1.25f && voices.windows(0).values(2) == 2.0f &&
              voices.windows(1).values(2) == -3.5f,
          "speaker embedding values are bit for bit the stream's");

  require_equal(media.spoken_languages_size(), 1, "one spoken language analysis");
  const docv1::SpokenLanguageAnalysis& spoken = media.spoken_languages(0);
  require(spoken.source().model() == "voxlingua107-ecapa" && spoken.window_count() == 1 &&
              spoken.scored_duration_ms() == 3000.0 && spoken.languages_size() == 1 &&
              spoken.languages(0).class_index() == 20 && spoken.languages(0).language() == "en" &&
              spoken.languages(0).name() == "English" &&
              spoken.languages(0).mean_score() == 0.8f &&
              spoken.languages(0).max_score() == 0.8f &&
              spoken.languages(0).top_window_count() == 1,
          "the spoken language summary is carried whole");
  require(spoken.windows_size() == 1 && spoken.windows(0).scores_size() == 2 &&
              spoken.windows(0).scores(1).class_index() == 19 &&
              spoken.windows(0).scores(1).language() == "de" &&
              spoken.windows(0).scores(1).name() == "German" &&
              spoken.windows(0).scores(1).score() == 0.15f,
          "a spoken language window keeps its scores in order");

  require_equal(media.audio_embeddings_size(), 1, "one audio embedding analysis");
  const docv1::AudioEmbeddingAnalysis& audio = media.audio_embeddings(0);
  require(audio.source().model() == "clap-htsat-unfused" && audio.window_count() == 1 &&
              audio.dimensions() == 2 && audio.embedded_duration_ms() == 10000.0 &&
              audio.hop_ms() == 10000 && audio.sample_rate_hz() == 48000,
          "the audio embedding summary is carried whole");
  require(audio.windows_size() == 1 && audio.windows(0).time().end_ms() == 10000.0 &&
              audio.windows(0).values_size() == 2 && audio.windows(0).values(0) == 0.6f &&
              audio.windows(0).values(1) == 0.8f,
          "audio embedding values are bit for bit the stream's");

  require_equal(media.audio_captions_size(), 1, "one audio caption analysis");
  const docv1::AudioCaptionAnalysis& described = media.audio_captions(0);
  require(described.source().collector() == "asr" &&
              described.source().model() == "qwen3-omni-captioner" &&
              described.window_count() == 1 && described.captioned_duration_ms() == 12500.0 &&
              described.window_ms() == 30000 && described.max_tokens() == 14 &&
              described.generated_tokens() == 14 && described.truncated_count() == 1,
          "the audio caption summary is carried whole");
  require(described.windows_size() == 1 && described.windows(0).index() == 0 &&
              described.windows(0).time().start_ms() == 0.0 &&
              described.windows(0).time().end_ms() == 12500.0 &&
              !described.windows(0).has_channel() &&
              described.windows(0).text() ==
                  "A woman speaks over quiet music; a dog barks once." &&
              described.windows(0).prompt_tokens() == 163 &&
              described.windows(0).generated_tokens() == 14 && described.windows(0).truncated(),
          "a caption window keeps its text, token counts and truncation");

  require(outcome.document.texts_size() == 1 &&
              outcome.document.texts(0).text().base().text() == "spoken transcript",
          "a caption is never a text item: the transcript itself is untouched");
}

// A model that ran over media with no audio for a single window still has
// its entry: asked for and found nothing is not the same as not asked for.
void verify_summary_without_windows() {
  ScriptedAsrService service;
  asrv1::TranscribeResponse trailer = grparse_test::complete_event();
  trailer.mutable_complete()->mutable_audio_event_summary()->set_model("ced-base");
  trailer.mutable_complete()->mutable_language_id_summary()->set_model("voxlingua107-ecapa");
  service.script = {grparse_test::document_event(), trailer};
  AsrServerFixture server(&service);
  const auto outcome = collect(server, std::nullopt);
  require(outcome.success, "asr call with empty summaries succeeds: " + outcome.error);
  require(outcome.warnings.empty(), "zero windows counted and zero arrived is no warning");
  const docv1::MediaMeta& media = outcome.document.media();
  require(media.sound_events_size() == 1 && media.sound_events(0).window_count() == 0 &&
              media.sound_events(0).windows_size() == 0 &&
              media.sound_events(0).source().model() == "ced-base",
          "an empty sound event summary is an analysis with no windows");
  require(media.spoken_languages_size() == 1 && media.spoken_languages(0).languages_size() == 0,
          "an empty spoken language summary is an analysis with no languages");
  require(media.speaker_embeddings_size() == 0 && media.audio_embeddings_size() == 0 &&
              media.audio_captions_size() == 0,
          "a model that was not asked for has no entry");
}

void verify_count_mismatch_warns() {
  ScriptedAsrService service;
  asrv1::TranscribeResponse trailer = grparse_test::complete_event();
  auto* tags = trailer.mutable_complete()->mutable_audio_event_summary();
  tags->set_model("ced-base");
  tags->set_window_count(3);
  service.script = {
      grparse_test::document_event(),
      grparse_test::tag_window("ced-base", 0, 0, 10120, std::nullopt, {}),
      grparse_test::tag_window("ced-base", 1, 10120, 20240, std::nullopt, {}),
      grparse_test::speaker_window("ecapa-voxceleb", 0, 0, 3000, {1.0f}),
      trailer,
  };
  AsrServerFixture server(&service);
  const auto outcome = collect(server, std::nullopt);
  require(outcome.success, "a count that does not add up is not a failed leg: " + outcome.error);
  require_equal(outcome.warnings.size(), size_t{2}, "one warning per analysis that does not add up");
  const grparse::Warning& short_count = outcome.warnings[0];
  require(short_count.code == docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH &&
              short_count.count == 2U &&
              short_count.message ==
                  "asr: the trailer counts 3 sound event window(s) from model \"ced-base\" and "
                  "2 arrived",
          "fewer windows than the trailer counts: " + short_count.message);
  const grparse::Warning& unsummed = outcome.warnings[1];
  require(unsummed.code == docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH && unsummed.count == 1U &&
              unsummed.message ==
                  "asr: 1 speaker embedding window(s) arrived from model \"ecapa-voxceleb\" and "
                  "the trailer has no summary for them",
          "windows the trailer does not sum up: " + unsummed.message);
  const docv1::MediaMeta& media = outcome.document.media();
  require(media.sound_events(0).window_count() == 3 && media.sound_events(0).windows_size() == 2,
          "the analysis keeps the stated count beside the windows that arrived");
  require(media.speaker_embeddings(0).windows_size() == 1 &&
              media.speaker_embeddings(0).window_count() == 0 &&
              media.speaker_embeddings(0).dimensions() == 0,
          "windows without a summary are kept, and no summary is made up for them");
}

// When grpc-asr's own Document already fills a list, that is its fold of the
// same events: it stays as sent and is not doubled.
void verify_peer_fold_kept() {
  ScriptedAsrService service;
  asrv1::TranscribeResponse document = grparse_test::document_event();
  auto* theirs = document.mutable_document()->mutable_media()->add_sound_events();
  theirs->mutable_source()->set_collector("asr");
  theirs->mutable_source()->set_model("ced-base");
  theirs->set_window_count(1);
  theirs->add_windows()->mutable_time()->set_end_ms(10120.0);
  asrv1::TranscribeResponse trailer = grparse_test::complete_event();
  auto* tags = trailer.mutable_complete()->mutable_audio_event_summary();
  tags->set_model("ced-base");
  tags->set_window_count(1);
  auto* voices = trailer.mutable_complete()->mutable_speaker_embedding_summary();
  voices->set_model("ecapa-voxceleb");
  voices->set_window_count(1);
  voices->set_dimensions(1);
  service.script = {
      grparse_test::tag_window("ced-base", 0, 0, 10120, std::nullopt, {{0, "Speech", 0.9f}}),
      grparse_test::speaker_window("ecapa-voxceleb", 0, 0, 3000, {1.0f}),
      document,
      trailer,
  };
  AsrServerFixture server(&service);
  const auto outcome = collect(server, std::nullopt);
  require(outcome.success, "asr call with a peer-folded list succeeds: " + outcome.error);
  require(outcome.warnings.empty(), "no warning when both add up");
  const docv1::MediaMeta& media = outcome.document.media();
  require(media.sound_events_size() == 1 && media.sound_events(0).windows_size() == 1 &&
              media.sound_events(0).windows(0).tags_size() == 0,
          "the peer's own sound event list is kept as sent, not doubled");
  require(media.speaker_embeddings_size() == 1 &&
              media.speaker_embeddings(0).windows(0).values(0) == 1.0f,
          "a list the peer left empty is still folded from the stream");
}

// A model the server does not have fails the leg with grpc-asr's words; a
// half-made Document never comes back as a success.
void verify_refusal_fails_the_leg() {
  ScriptedAsrService service;
  service.script = {grparse_test::tag_window("ced-base", 0, 0, 10120, std::nullopt, {})};
  service.status = grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                "no audio event model is loaded on this server");
  AsrServerFixture server(&service);
  parsev1::AsrPipelineOptions options;
  options.mutable_audio_events();
  const auto outcome = collect(server, options);
  require(!outcome.success, "a refused audio model fails the asr leg");
  require(outcome.error.find("no audio event model is loaded on this server") != std::string::npos,
          "the failure carries grpc-asr's message: " + outcome.error);
  require(!outcome.document.has_media(), "and no analysis is folded from a failed stream");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("asr-audio-analysis-test", "ok", {
      verify_tags,
      verify_nothing_asked_nothing_sent,
      verify_options_forwarded,
      verify_fold,
      verify_summary_without_windows,
      verify_count_mismatch_warns,
      verify_peer_fold_kept,
      verify_refusal_fails_the_leg,
  });
}
