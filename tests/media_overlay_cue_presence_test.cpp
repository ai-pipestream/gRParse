// MediaOverlayCue.start_time and end_time are presence-tracked optional
// doubles (collectors/epub_types.proto fields 3 and 4). Unset means the
// overlay stated no readable clipBegin/clipEnd; a set 0.0 is a real offset
// at the start of the audio file. has_start_time() / has_end_time() must
// distinguish those two after a wire round-trip.

#include <string>

#include "ai/pipestream/epub/v1/types.pb.h"
#include "support/check.h"

namespace epubv1 = ai::pipestream::epub::v1;

namespace {

using grparse_test::require;

epubv1::MediaOverlayCue wire_round_trip(const epubv1::MediaOverlayCue& cue) {
  std::string bytes;
  require(cue.SerializeToString(&bytes), "MediaOverlayCue serializes");
  epubv1::MediaOverlayCue parsed;
  require(parsed.ParseFromString(bytes), "MediaOverlayCue parses");
  return parsed;
}

void verify_unset_times_stay_unset() {
  epubv1::MediaOverlayCue cue;
  cue.set_text_href("OEBPS/text/chap1.xhtml#s1");
  cue.set_audio_href("OEBPS/audio/chap1.mp3");
  require(!cue.has_start_time() && !cue.has_end_time(),
          "default MediaOverlayCue leaves both times unset");
  require(cue.start_time() == 0.0 && cue.end_time() == 0.0,
          "unset times still read as 0");

  const auto parsed = wire_round_trip(cue);
  require(!parsed.has_start_time() && !parsed.has_end_time(),
          "unset times stay unset after a wire round-trip");
  require(parsed.start_time() == 0.0 && parsed.end_time() == 0.0,
          "unset times still read as 0 after a wire round-trip");
}

void verify_zero_keeps_presence() {
  epubv1::MediaOverlayCue cue;
  cue.set_start_time(0.0);
  cue.set_end_time(0.0);
  require(cue.has_start_time() && cue.has_end_time(),
          "set 0.0 keeps presence on both times");

  const auto parsed = wire_round_trip(cue);
  require(parsed.has_start_time() && parsed.start_time() == 0.0,
          "start_time 0.0 keeps presence after a wire round-trip");
  require(parsed.has_end_time() && parsed.end_time() == 0.0,
          "end_time 0.0 keeps presence after a wire round-trip");
}

void verify_unset_differs_from_zero() {
  epubv1::MediaOverlayCue unset;
  epubv1::MediaOverlayCue zero;
  zero.set_start_time(0.0);
  zero.set_end_time(0.0);

  const auto parsed_unset = wire_round_trip(unset);
  const auto parsed_zero = wire_round_trip(zero);
  require(!parsed_unset.has_start_time() && parsed_zero.has_start_time(),
          "has_start_time distinguishes unset from 0");
  require(!parsed_unset.has_end_time() && parsed_zero.has_end_time(),
          "has_end_time distinguishes unset from 0");
}

void verify_nonzero_times_round_trip() {
  epubv1::MediaOverlayCue cue;
  cue.set_start_time(12.5);
  cue.set_end_time(20.0);
  const auto parsed = wire_round_trip(cue);
  require(parsed.has_start_time() && parsed.start_time() == 12.5,
          "start_time 12.5 round-trips with presence");
  require(parsed.has_end_time() && parsed.end_time() == 20.0,
          "end_time 20.0 round-trips with presence");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("media-overlay-cue-presence-test",
                                     "all checks passed", {
                                         verify_unset_times_stay_unset,
                                         verify_zero_keeps_presence,
                                         verify_unset_differs_from_zero,
                                         verify_nonzero_times_round_trip,
                                     });
}
