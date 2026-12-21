// Schema 1.13 tracks (docling-core #1125, #551): TrackSource.start_time and
// end_time are presence-tracked optional doubles. An untimed cue has neither
// time and stays unset on the wire and in every emitter and reader; a cue
// timed at exactly 0.0 keeps presence; a track can mix timed and untimed cues.

#include <optional>
#include <string>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/doclang_track.h"
#include "grparse/document_render.h"
#include "grparse/track_validation.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace docv1 = ai::pipestream::document::v1;

namespace {

using grparse_test::attach;
using grparse_test::base_document;
using grparse_test::require;
using grparse_test::require_equal;

struct Times {
  double start = 0.0;
  double end = 0.0;
};

docv1::Document wire_round_trip(const docv1::Document& document) {
  std::string bytes;
  require(document.SerializeToString(&bytes), "Track Document serializes");
  docv1::Document parsed;
  require(parsed.ParseFromString(bytes), "Track Document parses");
  return parsed;
}

docv1::Document track_doc(const std::string& name) {
  docv1::Document doc = base_document(name);
  auto* track = doc.add_tracks();
  track->set_self_ref("#/tracks/0");
  track->mutable_parent()->set_ref("#/body");
  track->set_content_layer(docv1::CONTENT_LAYER_BODY);
  track->set_label(docv1::DOC_ITEM_LABEL_TRACK);
  track->set_label_raw("track");
  attach(&doc, "#/body", "#/tracks/0");
  return doc;
}

// Adds a cue. nullopt leaves both TrackSource times unset (untimed cue).
void add_cue(docv1::Document* doc, const std::string& text, const std::optional<Times>& times,
             const std::optional<std::string>& voice = std::nullopt) {
  const int index = doc->texts_size();
  const std::string ref = "#/texts/" + std::to_string(index);
  auto* base = doc->add_texts()->mutable_text()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref("#/tracks/0");
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_label_raw("text");
  base->set_text(text);
  auto* ts = base->add_source()->mutable_track();
  if (times.has_value()) {
    ts->set_start_time(times->start);
    ts->set_end_time(times->end);
  }
  if (voice.has_value()) ts->set_voice(*voice);
  doc->mutable_tracks(0)->add_children()->set_ref(ref);
}

const docv1::TrackSource& cue_source(const docv1::Document& doc, int index) {
  return doc.texts(index).text().base().source(0).track();
}

void verify_untimed_cue_round_trip() {
  docv1::Document doc = track_doc("untimed");
  add_cue(&doc, "Hello there.", std::nullopt, "user");
  add_cue(&doc, "Hi.", std::nullopt, "assistant");

  // Wire: no tag 1 or 2 is written, and the reader sees both unset.
  const docv1::TrackSource& before = cue_source(doc, 0);
  require(!before.has_start_time() && !before.has_end_time(), "untimed cue built unset");
  std::string source_bytes;
  require(before.SerializeToString(&source_bytes), "untimed TrackSource serializes");
  docv1::TrackSource voice_only;
  voice_only.set_voice("user");
  std::string voice_bytes;
  require(voice_only.SerializeToString(&voice_bytes), "voice-only TrackSource serializes");
  require_equal(source_bytes, voice_bytes, "untimed TrackSource writes no time fields");

  const docv1::Document parsed = wire_round_trip(doc);
  for (int i = 0; i < 2; ++i) {
    const docv1::TrackSource& ts = cue_source(parsed, i);
    require(!ts.has_start_time() && !ts.has_end_time(),
            "untimed cue stays unset after wire round trip");
  }
  require(!grparse::track_validation_error(parsed).has_value(), "untimed cues are valid");

  // Canonical JSON: unset times are left out (docling exclude_none), never 0.
  const std::string json = grparse::render_canonical_json(parsed);
  require(json.find("\"start_time\"") == std::string::npos &&
              json.find("\"end_time\"") == std::string::npos,
          "canonical JSON omits unset times");
  require(json.find("\"kind\": \"track\"") != std::string::npos,
          "canonical JSON keeps the untimed track source");

  // WebVTT holds only timed cues; untimed cues are left out (core #1125).
  const std::string vtt = grparse::render_vtt(parsed);
  require(vtt.find("-->") == std::string::npos, "WebVTT has no timing line for untimed cues");
  require(vtt.find("Hello there.") == std::string::npos, "WebVTT leaves untimed cues out");

  // DocLang: an untimed cue block carries no timestamp tokens and parses back
  // to untimed cues.
  const std::string xml = grparse::render_doclang(parsed);
  require(xml.find("<bdiv/>") != std::string::npos, "DocLang writes a cue block");
  require(xml.find("<seconds") == std::string::npos, "DocLang untimed block has no <seconds>");
  require(xml.find("Hello there.") != std::string::npos, "DocLang keeps untimed cue text");

  docv1::Document reparsed;
  require(!grparse::parse_doclang_tracks(xml, &reparsed).has_value(),
          "untimed DocLang track parses");
  require(reparsed.texts_size() == 2, "both untimed cues parse back");
  for (int i = 0; i < reparsed.texts_size(); ++i) {
    const docv1::TrackSource& ts = cue_source(reparsed, i);
    require(!ts.has_start_time() && !ts.has_end_time(), "parsed untimed cue stays unset");
  }
  require_equal(cue_source(reparsed, 0).voice(), std::string("user"), "untimed cue voice");
  require_equal(reparsed.texts(1).text().base().text(), std::string("Hi."), "untimed cue text");
  require_equal(grparse::render_doclang(reparsed), xml, "untimed DocLang re-renders identically");

  // A cue block without timestamps in DocLang 0.11 input is untimed, not 0.
  docv1::Document from_input;
  require(!grparse::parse_doclang_tracks(
               "<doclang><track><bdiv/><voice>Ann</voice>Untimed line.</track></doclang>",
               &from_input)
               .has_value(),
          "DocLang cue block without timestamps parses");
  require(from_input.texts_size() == 1, "one untimed cue from input");
  require(!cue_source(from_input, 0).has_start_time() && !cue_source(from_input, 0).has_end_time(),
          "cue block without timestamps is untimed");
}

void verify_timed_cue_at_zero_keeps_presence() {
  docv1::Document doc = track_doc("zero");
  add_cue(&doc, "At the origin.", Times{0.0, 0.0});
  add_cue(&doc, "From zero.", Times{0.0, 1.5});

  // Wire: a set 0 is written (presence), unlike proto3 implicit presence.
  docv1::TrackSource zero;
  zero.set_start_time(0.0);
  zero.set_end_time(0.0);
  std::string zero_bytes;
  require(zero.SerializeToString(&zero_bytes), "zero TrackSource serializes");
  require(!zero_bytes.empty(), "a set 0.0 time is written on the wire");

  const docv1::Document parsed = wire_round_trip(doc);
  const docv1::TrackSource& instant = cue_source(parsed, 0);
  require(instant.has_start_time() && instant.has_end_time(), "0.0 instant keeps presence");
  require(instant.start_time() == 0.0 && instant.end_time() == 0.0, "0.0 instant values");
  const docv1::TrackSource& from_zero = cue_source(parsed, 1);
  require(from_zero.has_start_time() && from_zero.start_time() == 0.0,
          "start 0.0 keeps presence");
  require(from_zero.has_end_time() && from_zero.end_time() == 1.5, "end 1.5 kept");
  require(!grparse::track_validation_error(parsed).has_value(), "zero-timed cues are valid");

  const std::string json = grparse::render_canonical_json(parsed);
  require(json.find("\"start_time\": 0.0") != std::string::npos,
          "canonical JSON writes start_time 0.0");

  const std::string vtt = grparse::render_vtt(parsed);
  require(vtt.find("00:00:00.000 --> 00:00:01.500") != std::string::npos,
          "WebVTT writes the cue timed from 0");

  const std::string xml = grparse::render_doclang(parsed);
  require(xml.find("<seconds value=\"0\"/>") != std::string::npos,
          "DocLang writes a 0 second timestamp");
  docv1::Document reparsed;
  require(!grparse::parse_doclang_tracks(xml, &reparsed).has_value(), "zero DocLang parses");
  require(reparsed.texts_size() == 2, "zero cues parse back");
  for (int i = 0; i < reparsed.texts_size(); ++i) {
    const docv1::TrackSource& ts = cue_source(reparsed, i);
    require(ts.has_start_time() && ts.start_time() == 0.0,
            "parsed zero-timed cue keeps start presence");
    require(ts.has_end_time(), "parsed zero-timed cue keeps end presence");
  }
}

void verify_mixed_timed_and_untimed() {
  docv1::Document doc = track_doc("mixed");
  add_cue(&doc, "Timed first.", Times{0.0, 1.0}, "A");
  add_cue(&doc, "No timing.", std::nullopt, "B");
  add_cue(&doc, "Timed later.", Times{2.0, 3.0}, "A");

  const docv1::Document parsed = wire_round_trip(doc);
  require(cue_source(parsed, 0).has_start_time(), "mixed: timed cue keeps times");
  require(!cue_source(parsed, 1).has_start_time() && !cue_source(parsed, 1).has_end_time(),
          "mixed: untimed cue stays unset");
  require(cue_source(parsed, 2).has_start_time() && cue_source(parsed, 2).start_time() == 2.0,
          "mixed: later timed cue keeps times");
  require(!grparse::track_validation_error(parsed).has_value(), "mixed cues are valid");

  const std::string vtt = grparse::render_vtt(parsed);
  require(vtt.find("Timed first.") != std::string::npos &&
              vtt.find("Timed later.") != std::string::npos,
          "WebVTT keeps the timed cues");
  require(vtt.find("No timing.") == std::string::npos, "WebVTT leaves the untimed cue out");

  // DocLang keeps document order when a cue is untimed, and only the timed
  // blocks carry timestamps.
  const std::string xml = grparse::render_doclang(parsed);
  const auto first = xml.find("Timed first.");
  const auto middle = xml.find("No timing.");
  const auto last = xml.find("Timed later.");
  require(first != std::string::npos && middle != std::string::npos && last != std::string::npos &&
              first < middle && middle < last,
          "DocLang keeps document order for a mixed track");

  docv1::Document reparsed;
  require(!grparse::parse_doclang_tracks(xml, &reparsed).has_value(), "mixed DocLang parses");
  require(reparsed.texts_size() == 3, "mixed cues parse back");
  require(cue_source(reparsed, 0).has_start_time() && cue_source(reparsed, 0).start_time() == 0.0 &&
              cue_source(reparsed, 0).end_time() == 1.0,
          "mixed: parsed timed cue from 0");
  require(!cue_source(reparsed, 1).has_start_time() && !cue_source(reparsed, 1).has_end_time(),
          "mixed: parsed untimed cue stays unset");
  require(cue_source(reparsed, 2).start_time() == 2.0 && cue_source(reparsed, 2).end_time() == 3.0,
          "mixed: parsed later timed cue");
  require_equal(grparse::render_doclang(reparsed), xml, "mixed DocLang re-renders identically");
}

void verify_one_time_only_is_rejected() {
  docv1::Document start_only = track_doc("start-only");
  add_cue(&start_only, "Half timed.", std::nullopt);
  start_only.mutable_texts(0)->mutable_text()->mutable_base()->mutable_source(0)
      ->mutable_track()->set_start_time(0.0);
  const auto start_err = grparse::track_validation_error(wire_round_trip(start_only));
  require(start_err.has_value() && start_err->contains("both start_time and end_time, or neither"),
          "start_time without end_time is rejected");

  docv1::Document end_only = track_doc("end-only");
  add_cue(&end_only, "Half timed.", std::nullopt);
  end_only.mutable_texts(0)->mutable_text()->mutable_base()->mutable_source(0)
      ->mutable_track()->set_end_time(1.5);
  const auto end_err = grparse::track_validation_error(wire_round_trip(end_only));
  require(end_err.has_value() && end_err->contains("both start_time and end_time, or neither"),
          "end_time without start_time is rejected");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("track-schema-113-test", "all checks passed", {
      verify_untimed_cue_round_trip,
      verify_timed_cue_at_zero_keeps_presence,
      verify_mixed_timed_and_untimed,
      verify_one_time_only_is_rejected,
  });
}
