#pragma once

// Folds what grpc-asr's audio models say on a Transcribe stream into the
// Document's typed slots on MediaMeta: sound event tags, speaker embeddings,
// the spoken language reading, general audio embeddings and audio captions.
//
// grpc-asr folds the transcript into the Document it sends; these five
// stay on its typed stream (a window event per stretch of audio, a summary
// on the trailer). This is where they join the Document, so a reader of
// the folded Document sees everything the stream carried.
//
// Internal to src/collectors: the public surface stays
// include/grparse/document_collectors.h.

#include <vector>

#include "ai/pipestream/asr/v1/asr_service.pb.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/warning.h"

namespace grparse {

class AsrAudioFold {
 public:
  // Takes one event of the stream, in stream order. Window events and the
  // trailer's summaries are kept; every other event is not this fold's.
  void consume(const ai::pipestream::asr::v1::TranscribeResponse& event);

  // Writes one analysis per model onto `document`'s MediaMeta, in the order
  // the models first reported, and leaves a document the stream said
  // nothing about untouched. A list the peer's own Document already fills
  // is the peer's fold of the same events and stays as it is. A trailer
  // whose window count is not the number of windows that arrived, or that
  // has no summary for windows that did, adds a
  // WARNING_CODE_COLLECTOR_COUNT_MISMATCH to `warnings`; the analysis
  // still carries what arrived and the count the trailer stated.
  void apply(ai::pipestream::document::v1::Document* document, std::vector<Warning>* warnings);

 private:
  // One model's analysis as it builds up, and whether the trailer has
  // summed it up yet.
  template <typename Analysis>
  struct Reading {
    Analysis analysis;
    bool summarized = false;
  };

  std::vector<Reading<ai::pipestream::document::v1::SoundEventAnalysis>> sound_events_;
  std::vector<Reading<ai::pipestream::document::v1::SpeakerEmbeddingAnalysis>> speaker_embeddings_;
  std::vector<Reading<ai::pipestream::document::v1::SpokenLanguageAnalysis>> spoken_languages_;
  std::vector<Reading<ai::pipestream::document::v1::AudioEmbeddingAnalysis>> audio_embeddings_;
  std::vector<Reading<ai::pipestream::document::v1::AudioCaptionAnalysis>> audio_captions_;
};

}  // namespace grparse
