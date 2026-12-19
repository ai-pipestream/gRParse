// The WebVTT export, unit by unit: the header and its title, which items
// become cues, the timestamp field widths and rounding, voice spans,
// identifiers, and the rules that merge consecutive items into one cue.
// Whole-document parity for the same renderer lives in
// document_render_test.cpp; these cases pin the pieces that file does not
// reach.

#include <string>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "grparse/document_render.h"
#include "../src/conversion_outputs.h"
#include "../src/parse_support.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

using grparse::render_vtt;
using grparse_test::add_collector_source;
using grparse_test::add_group;
using grparse_test::add_paragraph;
using grparse_test::add_text;
using grparse_test::base_document;
using grparse_test::require;
using grparse_test::require_equal;

namespace {

// Appends a text item carrying one TrackSource, the only thing that turns a
// body item into a cue.
void add_cue(docv1::Document* document, const std::string& parent, const std::string& text,
             double start, double end, const std::string& voice = "",
             const std::string& identifier = "") {
  add_paragraph(document, parent, text);
  auto* base = document->mutable_texts(document->texts_size() - 1)
                   ->mutable_text()
                   ->mutable_base();
  auto* track = base->add_source()->mutable_track();
  track->set_start_time(start);
  track->set_end_time(end);
  if (!voice.empty()) track->set_voice(voice);
  if (!identifier.empty()) track->set_identifier(identifier);
}

// A track cue without timing (schema 1.13): a TrackSource with neither time.
std::string add_untimed_cue(docv1::Document* document, const std::string& parent,
                            const std::string& text, const std::string& voice = "") {
  const std::string ref = add_paragraph(document, parent, text);
  auto* track = document->mutable_texts(document->texts_size() - 1)
                    ->mutable_text()
                    ->mutable_base()
                    ->add_source()
                    ->mutable_track();
  if (!voice.empty()) track->set_voice(voice);
  return ref;
}

// A formatted turn: a cue with empty text whose words are the runs of an
// inline group under it (docling-core _formatted_turn). runs == 0 leaves
// the inline group empty.
std::string add_formatted_turn(docv1::Document* document, bool timed, int runs = 1) {
  const std::string turn = timed ? (add_cue(document, "#/body", "", 1.0, 2.0),
                                    document->texts(document->texts_size() - 1).text().base().self_ref())
                                 : add_untimed_cue(document, "#/body", "", "user");
  const int turn_index = document->texts_size() - 1;
  const std::string group_ref = "#/groups/" + std::to_string(document->groups_size());
  auto* group = document->add_groups();
  group->set_self_ref(group_ref);
  group->mutable_parent()->set_ref(turn);
  group->set_label(docv1::GROUP_LABEL_INLINE);
  group->set_content_layer(docv1::CONTENT_LAYER_BODY);
  document->mutable_texts(turn_index)->mutable_text()->mutable_base()->add_children()->set_ref(
      group_ref);
  for (int run = 0; run < runs; ++run) {
    const std::string run_ref = "#/texts/" + std::to_string(document->texts_size());
    auto* base = document->add_texts()->mutable_text()->mutable_base();
    base->set_self_ref(run_ref);
    base->mutable_parent()->set_ref(group_ref);
    base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    base->set_content_layer(docv1::CONTENT_LAYER_BODY);
    base->set_text("formatted cue");
    document->mutable_groups(document->groups_size() - 1)->add_children()->set_ref(run_ref);
  }
  return turn;
}

void verify_a_document_with_no_timed_items_is_the_bare_header() {
  require_equal(render_vtt(base_document("silence.wav")), "WEBVTT",
                "an empty document renders the bare header");

  docv1::Document untimed = base_document("prose.txt");
  add_paragraph(&untimed, "#/body", "no timing at all");
  require_equal(render_vtt(untimed), "WEBVTT",
                "a body item with no track source produces no cue");
}

void verify_the_title_item_names_the_header() {
  docv1::Document document = base_document("meeting.wav");
  add_text(&document, "#/body", docv1::BaseTextItem::kTitle, docv1::DOC_ITEM_LABEL_TITLE,
           "  Weekly sync  ");
  require_equal(render_vtt(document), "WEBVTT Weekly sync",
                "the title item's trimmed text rides the header line");

  docv1::Document labelled = base_document("meeting.wav");
  add_text(&labelled, "#/body", docv1::BaseTextItem::kText, docv1::DOC_ITEM_LABEL_TITLE,
           "Labelled");
  require_equal(render_vtt(labelled), "WEBVTT Labelled",
                "a plain text item labelled as the title names the header too");

  docv1::Document empty_title = base_document("meeting.wav");
  add_text(&empty_title, "#/body", docv1::BaseTextItem::kTitle, docv1::DOC_ITEM_LABEL_TITLE, "");
  require_equal(render_vtt(empty_title), "WEBVTT",
                "an empty title leaves the header bare");
}

void verify_timestamps_pad_their_fields_and_round_to_milliseconds() {
  docv1::Document document = base_document("clock.wav");
  add_cue(&document, "#/body", "start", 0.0, 0.001);
  add_cue(&document, "#/body", "rounded", 1.0004, 1.9996);
  add_cue(&document, "#/body", "hours", 3661.0, 3723.25);

  require_equal(render_vtt(document),
                "WEBVTT\n"
                "\n"
                "00:00:00.000 --> 00:00:00.001\n"
                "start\n"
                "\n"
                "00:00:01.000 --> 00:00:02.000\n"
                "rounded\n"
                "\n"
                "01:01:01.000 --> 01:02:03.250\n"
                "hours",
                "every field is two digits and the fractional part rounds into milliseconds");
}

void verify_a_cue_shorter_than_one_millisecond_is_lengthened() {
  docv1::Document document = base_document("clock.wav");
  add_cue(&document, "#/body", "zero", 1.0, 1.0);
  add_cue(&document, "#/body", "negative", 2.0, 1.5);
  add_cue(&document, "#/body", "same millisecond", 3.0001, 3.0004);
  add_cue(&document, "#/body", "kept", 4.0, 4.002);

  require_equal(render_vtt(document),
                "WEBVTT\n"
                "\n"
                "00:00:01.000 --> 00:00:01.001\n"
                "zero\n"
                "\n"
                "00:00:02.000 --> 00:00:02.001\n"
                "negative\n"
                "\n"
                "00:00:03.000 --> 00:00:03.001\n"
                "same millisecond\n"
                "\n"
                "00:00:04.000 --> 00:00:04.002\n"
                "kept",
                "a cue whose end is not after its start gains the 1 ms floor");
}

void verify_a_negative_start_reads_as_zero() {
  docv1::Document document = base_document("clock.wav");
  add_cue(&document, "#/body", "before the start", -5.0, 1.0);
  require_equal(render_vtt(document),
                "WEBVTT\n\n00:00:00.000 --> 00:00:01.000\nbefore the start",
                "a negative timestamp floors at zero rather than printing a sign");
}

void verify_a_voice_wraps_the_cue_text() {
  docv1::Document document = base_document("meeting.wav");
  add_cue(&document, "#/body", "Hello", 1.0, 2.0, "Alice");
  require_equal(render_vtt(document),
                "WEBVTT\n\n00:00:01.000 --> 00:00:02.000\n<v Alice>Hello</v>",
                "a named voice wraps the cue payload in its span");
}

// Cue text is escaped and its blank lines collapse: an unescaped "<" opens a
// span and a blank line ends the cue, letting the rest parse as timing.
void verify_cue_text_is_escaped_and_keeps_its_cue_together() {
  docv1::Document document = base_document("meeting.wav");
  add_cue(&document, "#/body", "a < b && c > d\n\n00:00:09.000 --> 00:00:10.000\r\nend\n",
          1.0, 2.0, "Bob <host>");
  require_equal(render_vtt(document),
                "WEBVTT\n\n00:00:01.000 --> 00:00:02.000\n<v Bob &lt;host&gt;>"
                "a &lt; b &amp;&amp; c &gt; d\n00:00:09.000 --&gt; 00:00:10.000\nend</v>",
                "cue text escapes & < > and collapses blank lines");
}

// The header title and a cue identifier stay on their own line: a line
// break in either would let the rest parse as a cue, and an identifier with
// "-->" would read as the timing line.
void verify_title_and_identifier_cannot_inject_cues() {
  docv1::Document document = base_document("meeting.wav");
  add_text(&document, "#/body", docv1::BaseTextItem::kTitle, docv1::DOC_ITEM_LABEL_TITLE,
           "Sync\n\n00:00:09.000 --> 00:00:10.000\nforged");
  add_cue(&document, "#/body", "one", 1.0, 2.0, "", "intro\nline");
  add_cue(&document, "#/body", "two", 2.0, 3.0, "", "00:00:05.000 --> 00:00:06.000");
  require_equal(render_vtt(document),
                "WEBVTT Sync  00:00:09.000 --> 00:00:10.000 forged\n"
                "\n"
                "intro line\n"
                "00:00:01.000 --> 00:00:02.000\n"
                "one\n"
                "\n"
                "00:00:02.000 --> 00:00:03.000\n"
                "two",
                "line breaks fold to spaces and an arrow identifier is dropped");
}

void verify_an_identifier_takes_the_line_above_the_timing() {
  docv1::Document document = base_document("meeting.wav");
  add_cue(&document, "#/body", "Hello", 1.0, 2.0, "", "cue-1");
  require_equal(render_vtt(document),
                "WEBVTT\n\ncue-1\n00:00:01.000 --> 00:00:02.000\nHello",
                "an identifier stands on its own line before the timing");
}

void verify_consecutive_items_with_the_same_cue_merge() {
  docv1::Document document = base_document("meeting.wav");
  add_cue(&document, "#/body", "line one", 10.0, 12.0, "", "cue-3");
  add_cue(&document, "#/body", "line two", 10.0, 12.0, "", "cue-3");
  require_equal(render_vtt(document),
                "WEBVTT\n\ncue-3\n00:00:10.000 --> 00:00:12.000\nline one\nline two",
                "two items sharing an identifier and a timing become one multi-line cue");
}

void verify_a_different_timing_or_identifier_opens_a_new_cue() {
  docv1::Document timing = base_document("meeting.wav");
  add_cue(&timing, "#/body", "one", 10.0, 12.0, "", "cue-3");
  add_cue(&timing, "#/body", "two", 10.0, 12.5, "", "cue-3");
  require_equal(render_vtt(timing),
                "WEBVTT\n"
                "\n"
                "cue-3\n00:00:10.000 --> 00:00:12.000\none\n"
                "\n"
                "cue-3\n00:00:10.000 --> 00:00:12.500\ntwo",
                "the same identifier with a different timing is a second cue");

  docv1::Document identifier = base_document("meeting.wav");
  add_cue(&identifier, "#/body", "one", 10.0, 12.0, "", "a");
  add_cue(&identifier, "#/body", "two", 10.0, 12.0, "", "b");
  require_equal(render_vtt(identifier),
                "WEBVTT\n"
                "\n"
                "a\n00:00:10.000 --> 00:00:12.000\none\n"
                "\n"
                "b\n00:00:10.000 --> 00:00:12.000\ntwo",
                "the same timing under a different identifier is a second cue");
}

void verify_an_untimed_item_between_two_cues_does_not_merge_them() {
  docv1::Document document = base_document("meeting.wav");
  add_cue(&document, "#/body", "one", 1.0, 2.0);
  add_paragraph(&document, "#/body", "not a cue");
  add_cue(&document, "#/body", "two", 1.0, 2.0);
  require_equal(render_vtt(document),
                "WEBVTT\n"
                "\n"
                "00:00:01.000 --> 00:00:02.000\none\n"
                "two",
                "an item with no track source is skipped, so the cues around it still merge");
}

void verify_attribution_sources_do_not_hide_the_track() {
  docv1::Document document = base_document("meeting.wav");
  add_cue(&document, "#/body", "spoken", 1.0, 2.0);
  auto* base = document.mutable_texts(0)->mutable_text()->mutable_base();
  const docv1::TrackSource track = base->source(0).track();
  base->clear_source();
  add_collector_source(base->mutable_source(), "asr");
  *base->add_source()->mutable_track() = track;

  require_equal(render_vtt(document),
                "WEBVTT\n\n00:00:01.000 --> 00:00:02.000\nspoken",
                "the scan looks past collector attribution for the track source");
}

void verify_cues_inside_a_group_are_reached() {
  docv1::Document document = base_document("meeting.wav");
  const std::string chapter = add_group(&document, "#/body", docv1::GROUP_LABEL_CHAPTER);
  add_cue(&document, chapter, "inside", 1.0, 2.0);
  require_equal(render_vtt(document),
                "WEBVTT\n\n00:00:01.000 --> 00:00:02.000\ninside",
                "the walk descends into groups to find timed items");
}


// docling-core #1127 test_webvtt_export_fails_on_cues_out_of_order: the
// error names the cue positions and the two start times, never the text,
// and an untimed cue in between does not count.
void verify_cues_out_of_order_fail_with_positions_and_times() {
  docv1::Document document = base_document("meeting.wav");
  add_cue(&document, "#/body", "Later", 4.0, 5.0);
  add_untimed_cue(&document, "#/body", "Untimed");
  add_cue(&document, "#/body", "Earlier", 3.0, 4.0);
  bool thrown = false;
  try {
    render_vtt(document);
  } catch (const grparse::VttCueOrderError& error) {
    thrown = true;
    require_equal(std::string(error.what()),
                  "Cannot export to WebVTT: cue 2 starts at 00:00:03.000, after cue 1 at "
                  "00:00:04.000",
                  "the message is docling-core's, word for word");
    require(std::string(error.what()).find("Earlier") == std::string::npos &&
                std::string(error.what()).find("Later") == std::string::npos,
            "the message quotes no cue text");
    require(error.position() == 2 && error.start_ms() == 3000 &&
                error.previous_start_ms() == 4000,
            "the positions and times are typed on the error");
  }
  require(thrown, "a track out of start order is not exported");

  // The service answers it as INVALID_ARGUMENT with the same words.
  try {
    render_vtt(document);
  } catch (...) {
    const grpc::Status status = grparse::status_from_exception(std::current_exception());
    require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
                status.error_message().starts_with("Cannot export to WebVTT: cue 2"),
            "the out-of-order error maps to INVALID_ARGUMENT: " + status.error_message());
  }

  // Merged cues count once: the position is among the cues written.
  docv1::Document merged = base_document("meeting.wav");
  add_cue(&merged, "#/body", "a", 5.0, 6.0);
  add_cue(&merged, "#/body", "b", 5.0, 6.0);
  add_cue(&merged, "#/body", "c", 7.0, 8.0);
  add_cue(&merged, "#/body", "d", 6.5, 7.0);
  try {
    render_vtt(merged);
    require(false, "a later cue that starts earlier fails");
  } catch (const grparse::VttCueOrderError& error) {
    require_equal(std::string(error.what()),
                  "Cannot export to WebVTT: cue 3 starts at 00:00:06.500, after cue 2 at "
                  "00:00:07.000",
                  "positions count the merged cues as written");
  }
}

// test_webvtt_export_keeps_cues_with_the_same_start.
void verify_cues_with_the_same_start_are_kept_in_order() {
  docv1::Document document = base_document("meeting.wav");
  add_cue(&document, "#/body", "One", 4.0, 5.0);
  add_cue(&document, "#/body", "Two", 4.0, 6.0);
  const std::string out = render_vtt(document);
  require(out.find("One") < out.find("Two") && out.find("Two") != std::string::npos,
          "cues may share a start; WebVTT only forbids an earlier one");
}

// test_webvtt_export_skips_untimed_cues_with_a_warning.
void verify_untimed_cues_are_left_out_and_counted() {
  docv1::Document document = base_document("meeting.wav");
  add_cue(&document, "#/body", "First", 4.0, 5.0);
  const std::string untimed = add_untimed_cue(&document, "#/body", "Untimed", "Ann");
  add_cue(&document, "#/body", "Second", 6.0, 7.0, "Bob");
  parsev1::RenderOmissions omissions;
  const std::string out = render_vtt(document, &omissions);
  require(out.find("Untimed") == std::string::npos, "an untimed cue is not written");
  require(out.find("First") < out.find("Second"), "the timed cues keep their order");
  require(omissions.untimed_cues() == 1 && omissions.untimed_cue_refs_size() == 1 &&
              omissions.untimed_cue_refs(0) == untimed,
          "the untimed cue is counted and named");
  require_equal(render_vtt(document), out, "the overload without omissions renders the same");
}

// test_webvtt_export_reports_untimed_formatted_turns.
void verify_an_untimed_formatted_turn_is_counted() {
  docv1::Document document = base_document("meeting.wav");
  const std::string turn = add_formatted_turn(&document, /*timed=*/false);
  parsev1::RenderOmissions omissions;
  const std::string out = render_vtt(document, &omissions);
  require(out.find("formatted cue") == std::string::npos, "the formatted turn is not written");
  require(omissions.untimed_cues() == 1 && omissions.untimed_cue_refs(0) == turn,
          "a turn whose words are inline runs is counted as left out");
}

// test_webvtt_export_reports_only_cues_that_hold_text.
void verify_only_cues_that_hold_text_are_counted() {
  docv1::Document document = base_document("meeting.wav");
  add_untimed_cue(&document, "#/body", "");
  add_cue(&document, "#/body", "", 1.0, 2.0);
  add_formatted_turn(&document, /*timed=*/false, /*runs=*/0);
  add_formatted_turn(&document, /*timed=*/true);
  parsev1::RenderOmissions omissions;
  render_vtt(document, &omissions);
  require(omissions.untimed_cues() == 0 && omissions.untimed_cue_refs_size() == 0 &&
              !grparse::left_something_out(omissions),
          "no cue without text, and no timed cue, is reported");
}

// test_webvtt_export_counts_the_cues_of_its_own_pass.
void verify_each_render_counts_its_own_cues() {
  docv1::Document document = base_document("meeting.wav");
  add_untimed_cue(&document, "#/body", "untimed");
  parsev1::RenderOmissions first;
  parsev1::RenderOmissions second;
  render_vtt(document, &first);
  render_vtt(document, &second);
  require(first.untimed_cues() == 1 && second.untimed_cues() == 1,
          "a pass does not add to a later one");
}

// The conversion reports the count on the wire: one ExportOmissions entry
// for OUTPUT_FORMAT_VTT, typed, and none when nothing was left out.
void verify_the_export_carries_the_untimed_count() {
  docv1::Document document = base_document("meeting.wav");
  add_cue(&document, "#/body", "kept", 1.0, 2.0);
  const std::string untimed = add_untimed_cue(&document, "#/body", "left out");
  parsev1::ConvertDocumentOptions options;
  options.add_to_formats(parsev1::OUTPUT_FORMAT_VTT);
  parsev1::DocumentExports exports;
  grparse::render_exports(options, document, &exports);
  require(exports.vtt().find("kept") != std::string::npos, "the vtt export is written");
  require(exports.omissions_size() == 1 &&
              exports.omissions(0).format() == parsev1::OUTPUT_FORMAT_VTT &&
              exports.omissions(0).omissions().untimed_cues() == 1 &&
              exports.omissions(0).omissions().untimed_cue_refs(0) == untimed,
          "the untimed cue rides the VTT ExportOmissions entry");
  parsev1::DocumentExports wire;
  require(wire.ParseFromString(exports.SerializeAsString()) &&
              wire.omissions(0).omissions().untimed_cues() == 1,
          "the count survives the wire");

  docv1::Document clean = base_document("meeting.wav");
  add_cue(&clean, "#/body", "kept", 1.0, 2.0);
  parsev1::DocumentExports clean_exports;
  grparse::render_exports(options, clean, &clean_exports);
  require(clean_exports.omissions_size() == 0, "a complete export carries no omissions entry");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("vtt-renderer-test", "ok", {
      verify_a_document_with_no_timed_items_is_the_bare_header,
      verify_the_title_item_names_the_header,
      verify_timestamps_pad_their_fields_and_round_to_milliseconds,
      verify_a_cue_shorter_than_one_millisecond_is_lengthened,
      verify_a_negative_start_reads_as_zero,
      verify_a_voice_wraps_the_cue_text,
      verify_cue_text_is_escaped_and_keeps_its_cue_together,
      verify_an_identifier_takes_the_line_above_the_timing,
      verify_title_and_identifier_cannot_inject_cues,
      verify_consecutive_items_with_the_same_cue_merge,
      verify_a_different_timing_or_identifier_opens_a_new_cue,
      verify_an_untimed_item_between_two_cues_does_not_merge_them,
      verify_attribution_sources_do_not_hide_the_track,
      verify_cues_inside_a_group_are_reached,
      verify_cues_out_of_order_fail_with_positions_and_times,
      verify_cues_with_the_same_start_are_kept_in_order,
      verify_untimed_cues_are_left_out_and_counted,
      verify_an_untimed_formatted_turn_is_counted,
      verify_only_cues_that_hold_text_are_counted,
      verify_each_render_counts_its_own_cues,
      verify_the_export_carries_the_untimed_count,
  });
}
