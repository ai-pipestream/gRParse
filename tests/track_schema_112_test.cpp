// Schema 1.12 tracks (#389): TrackItem, MediaRef, MediaMimeType,
// DOC_ITEM_LABEL_TRACK (35), Document.tracks (33), instant TrackSource
// (end_time == start_time), validation rejections, DocLang <track> serialize
// and parse round-trips, merge, exports, chunking, and loopback gRPC.

#include <chrono>
#include <cmath>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "../src/chunking/chunker.h"
#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/email/v1/email_service.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse.grpc.pb.h"
#include "ai/pipestream/parse/v1/parse_stream.grpc.pb.h"
#include "ai/pipestream/xml/v1/xml_service.grpc.pb.h"
#include "grparse/base64.h"
#include "grparse/collector_coordinator.h"
#include "grparse/doclang_track.h"
#include "grparse/document_merge.h"
#include "grparse/document_parser_service.h"
#include "grparse/document_render.h"
#include "grparse/page_scheduler.h"
#include "grparse/track_validation.h"
#include "support/check.h"
#include "support/document_builder.h"

namespace docv1 = ai::pipestream::document::v1;
namespace emailv1 = ai::pipestream::email::v1;
namespace parsev1 = ai::pipestream::parse::v1;
namespace xmlv1 = ai::pipestream::xml::v1;

namespace {

using grparse_test::attach;
using grparse_test::base_document;
using grparse_test::require;
using grparse_test::require_equal;

docv1::Document wire_round_trip(const docv1::Document& document) {
  std::string bytes;
  require(document.SerializeToString(&bytes), "Track Document serializes");
  docv1::Document parsed;
  require(parsed.ParseFromString(bytes), "Track Document parses");
  return parsed;
}

std::string add_track_text(docv1::Document* doc, const std::string& track_ref,
                           const std::string& text, double start_time, double end_time,
                           const std::optional<std::string>& voice = std::nullopt) {
  const int index = doc->texts_size();
  const std::string ref = "#/texts/" + std::to_string(index);
  auto* base = doc->add_texts()->mutable_text()->mutable_base();
  base->set_self_ref(ref);
  base->mutable_parent()->set_ref(track_ref);
  base->set_content_layer(docv1::CONTENT_LAYER_BODY);
  base->set_label(docv1::DOC_ITEM_LABEL_TEXT);
  base->set_label_raw("text");
  base->set_text(text);
  auto* ts = base->add_source()->mutable_track();
  ts->set_start_time(start_time);
  ts->set_end_time(end_time);
  if (voice.has_value()) ts->set_voice(*voice);
  doc->mutable_tracks(0)->add_children()->set_ref(ref);
  return ref;
}

std::string add_track_frame(docv1::Document* doc, const std::string& track_ref,
                            const std::string& uri, double start_time) {
  const int index = doc->pictures_size();
  const std::string ref = "#/pictures/" + std::to_string(index);
  auto* pic = doc->add_pictures();
  pic->set_self_ref(ref);
  pic->mutable_parent()->set_ref(track_ref);
  pic->set_content_layer(docv1::CONTENT_LAYER_BODY);
  pic->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
  pic->set_label_raw("picture");
  pic->mutable_image()->set_uri(uri);
  auto* ts = pic->add_source()->mutable_track();
  ts->set_start_time(start_time);
  ts->set_end_time(start_time);
  doc->mutable_tracks(0)->add_children()->set_ref(ref);
  return ref;
}

docv1::Document build_acceptance_track_doc() {
  docv1::Document doc = base_document("track-acceptance");
  auto* track = doc.add_tracks();
  track->set_self_ref("#/tracks/0");
  track->mutable_parent()->set_ref("#/body");
  track->set_content_layer(docv1::CONTENT_LAYER_BODY);
  track->set_label(docv1::DOC_ITEM_LABEL_TRACK);
  track->set_label_raw("track");
  track->mutable_audio()->set_mimetype(docv1::MEDIA_MIME_TYPE_MP3);
  track->mutable_audio()->set_file_path("audio/interview.mp3");
  attach(&doc, "#/body", "#/tracks/0");
  add_track_text(&doc, "#/tracks/0", "Instant bookmark.", 12.5, 12.5, "Host");
  return doc;
}

docv1::Document build_rich_track_doc() {
  docv1::Document doc = base_document("slide_with_video");
  auto* track = doc.add_tracks();
  track->set_self_ref("#/tracks/0");
  track->mutable_parent()->set_ref("#/body");
  track->set_content_layer(docv1::CONTENT_LAYER_BODY);
  track->set_label(docv1::DOC_ITEM_LABEL_TRACK);
  track->set_label_raw("track");
  track->mutable_image()->set_uri("https://example.com/poster.png");
  track->mutable_video()->set_mimetype(docv1::MEDIA_MIME_TYPE_MP4);
  track->mutable_video()->set_url("https://cdn.example.com/video/review.mp4");
  attach(&doc, "#/body", "#/tracks/0");

  add_track_frame(&doc, "#/tracks/0", "https://example.com/frame_0.png", 0.0);
  add_track_text(&doc, "#/tracks/0", "Welcome to the quarterly review.", 0.0, 2.12, "Alice");
  add_track_text(&doc, "#/tracks/0", "Thanks, Alice & team.", 0.0, 2.12, "Bob");
  add_track_text(&doc, "#/tracks/0", " Revenue grew by 12% this quarter.", 3.1, 5.36);
  add_track_text(&doc, "#/tracks/0", "Costs stayed flat.", 3.1, 5.36);
  add_track_text(&doc, "#/tracks/0", "Thank you.", 3725.5, 3726.0);
  return doc;
}

class UnusedPageSource final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  cv::Mat render_page(int /*page_number*/) const override {
    return cv::Mat(1, 1, CV_8UC1, cv::Scalar(0));
  }
};

class UnusedRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat& /*image*/) override { return {10, 10, {}}; }
};

struct BoundService {
  std::unique_ptr<grpc::Server> server;
  int port = 0;

  explicit BoundService(grpc::Service* service) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(service);
    server = builder.BuildAndStart();
    if (!server || port == 0) throw std::runtime_error("failed to start fake service");
  }

  ~BoundService() {
    if (server) server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  }

  std::string target() const { return "127.0.0.1:" + std::to_string(port); }
};

class FakeXmlCollector final : public xmlv1::XmlParseService::Service {
 public:
  explicit FakeXmlCollector(docv1::Document doc) : doc_(std::move(doc)) {}

  grpc::Status ParseXml(
      grpc::ServerContext* /*context*/,
      grpc::ServerReaderWriter<xmlv1::ParseXmlResponse, xmlv1::ParseXmlRequest>* stream) override {
    xmlv1::ParseXmlRequest req;
    while (stream->Read(&req)) {
    }
    xmlv1::ParseXmlResponse doc_event;
    *doc_event.mutable_document() = doc_;
    stream->Write(doc_event);

    xmlv1::ParseXmlResponse trailer;
    trailer.mutable_status()->set_dialect(xmlv1::XML_DIALECT_DOCLANG);
    stream->Write(trailer);
    return grpc::Status::OK;
  }

 private:
  docv1::Document doc_;
};

class FakeEmailCollector final : public emailv1::EmailParseService::Service {
 public:
  explicit FakeEmailCollector(docv1::Document doc) : doc_(std::move(doc)) {}

  grpc::Status ParseEmail(
      grpc::ServerContext* /*context*/,
      grpc::ServerReaderWriter<emailv1::ParseEmailResponse, emailv1::ParseEmailRequest>* stream)
      override {
    emailv1::ParseEmailRequest req;
    while (stream->Read(&req)) {
    }
    emailv1::ParseEmailResponse info;
    info.mutable_email_info()->set_format(emailv1::EMAIL_FORMAT_EML);
    stream->Write(info);

    emailv1::ParseEmailResponse doc_event;
    *doc_event.mutable_document() = doc_;
    stream->Write(doc_event);

    emailv1::ParseEmailResponse trailer;
    trailer.mutable_status()->set_state(emailv1::ParseStatus::STATE_OK);
    stream->Write(trailer);
    return grpc::Status::OK;
  }

 private:
  docv1::Document doc_;
};

void verify_proto_tags_and_media_mimetypes() {
  require_equal(static_cast<int>(docv1::DOC_ITEM_LABEL_SEAL), 31, "SEAL keeps 31");
  require_equal(static_cast<int>(docv1::DOC_ITEM_LABEL_QUOTE), 34, "QUOTE keeps 34");
  require_equal(static_cast<int>(docv1::DOC_ITEM_LABEL_TRACK), 35,
                "DOC_ITEM_LABEL_TRACK is 35, not 31 or 34");
  require_equal(static_cast<int>(docv1::Document::kTracksFieldNumber), 33,
                "Document.tracks is tag 33");

  const struct {
    docv1::MediaMimeType tag;
    std::string_view short_name;
    std::string_view mime;
    bool audio;
  } kSpecs[] = {
      {docv1::MEDIA_MIME_TYPE_MP3, "mp3", "audio/mpeg", true},
      {docv1::MEDIA_MIME_TYPE_M4A, "m4a", "audio/mp4", true},
      {docv1::MEDIA_MIME_TYPE_AAC, "aac", "audio/aac", true},
      {docv1::MEDIA_MIME_TYPE_OGG, "ogg", "audio/ogg", true},
      {docv1::MEDIA_MIME_TYPE_WAV, "wav", "audio/wav", true},
      {docv1::MEDIA_MIME_TYPE_FLAC, "flac", "audio/flac", true},
      {docv1::MEDIA_MIME_TYPE_WMA, "wma", "audio/x-ms-wma", true},
      {docv1::MEDIA_MIME_TYPE_AIFF, "aiff", "audio/x-aiff", true},
      {docv1::MEDIA_MIME_TYPE_MP4, "mp4", "video/mp4", false},
      {docv1::MEDIA_MIME_TYPE_WEBM, "webm", "video/webm", false},
      {docv1::MEDIA_MIME_TYPE_MKV, "mkv", "video/x-matroska", false},
      {docv1::MEDIA_MIME_TYPE_MOV, "mov", "video/quicktime", false},
      {docv1::MEDIA_MIME_TYPE_M4V, "m4v", "video/x-m4v", false},
      {docv1::MEDIA_MIME_TYPE_WMV, "wmv", "video/x-ms-wmv", false},
      {docv1::MEDIA_MIME_TYPE_ASF, "asf", "video/x-ms-asf", false},
      {docv1::MEDIA_MIME_TYPE_AVI, "avi", "video/x-msvideo", false},
      {docv1::MEDIA_MIME_TYPE_MPG, "mpg", "video/mpeg", false},
      {docv1::MEDIA_MIME_TYPE_FLV, "flv", "video/x-flv", false},
  };
  for (const auto& s : kSpecs) {
    require_equal(grparse::media_mimetype_string(s.tag).value_or(""), s.mime,
                  "mime string for " + std::string(s.short_name));
    require(grparse::parse_media_mimetype(s.mime) == s.tag,
            "parse mime " + std::string(s.mime));
    require(grparse::parse_media_mimetype(s.short_name) == s.tag,
            "parse short name " + std::string(s.short_name));
    require_equal(grparse::is_audio_media_mimetype(s.tag), s.audio, "audio flag");
    require_equal(grparse::is_video_media_mimetype(s.tag), !s.audio, "video flag");
  }
  require(!grparse::media_mimetype_string(docv1::MEDIA_MIME_TYPE_UNSPECIFIED).has_value(),
          "UNSPECIFIED has no mime string");
  require(!grparse::media_mimetype_string(static_cast<docv1::MediaMimeType>(99)).has_value(),
          "unknown enum value has no mime string");
  require(!grparse::parse_media_mimetype("audio/opus").has_value(),
          "unsupported mime string is rejected");
  require(grparse::parse_media_mimetype("video/x-matroska") == docv1::MEDIA_MIME_TYPE_MKV,
          "the canonical Matroska MIME maps to MEDIA_MIME_TYPE_MKV");
  require(grparse::parse_media_mimetype("video/matroska") == docv1::MEDIA_MIME_TYPE_MKV,
          "the IANA Matroska MIME maps to MEDIA_MIME_TYPE_MKV");
  require(grparse::parse_media_mimetype("VIDEO/MATROSKA") == docv1::MEDIA_MIME_TYPE_MKV,
          "the IANA Matroska MIME maps without regard to case");
  require_equal(grparse::media_mimetype_string(docv1::MEDIA_MIME_TYPE_MKV).value_or(""),
                "video/x-matroska",
                "MEDIA_MIME_TYPE_MKV still renders the canonical MIME string");
}

void verify_track_wire_and_doclang_round_trip() {
  const docv1::Document acceptance = wire_round_trip(build_acceptance_track_doc());
  require(!grparse::track_validation_error(acceptance).has_value(),
          "acceptance track document passes validation");
  require_equal(acceptance.tracks_size(), 1, "one TrackItem survives wire");
  const auto& tr = acceptance.tracks(0);
  require(tr.label() == docv1::DOC_ITEM_LABEL_TRACK && tr.label_raw() == "track",
          "TrackItem keeps TRACK (35) and label_raw='track'");
  require(tr.has_audio() && tr.audio().mimetype() == docv1::MEDIA_MIME_TYPE_MP3 &&
              tr.audio().file_path() == "audio/interview.mp3",
          "audio MediaRef MP3 file_path round-trips on wire");
  require(acceptance.texts(0).text().base().source(0).track().end_time() ==
              acceptance.texts(0).text().base().source(0).track().start_time(),
          "instant cue end_time == start_time round-trips on wire");

  const std::string acceptance_xml = grparse::render_doclang(acceptance);
  require(acceptance_xml.contains("<track>") && acceptance_xml.contains("<seconds value=\"12\"/>") &&
              acceptance_xml.contains("<msecs value=\"500\"/>") &&
              acceptance_xml.contains("<voice>Host</voice>") &&
              acceptance_xml.contains("Instant bookmark."),
          "instant cue DocLang omits second timestamp: " + acceptance_xml);
  // Instant cue must have only ONE <seconds> token in the block.
  const auto first_sec = acceptance_xml.find("<seconds ");
  require(first_sec != std::string::npos &&
              acceptance_xml.find("<seconds ", first_sec + 1) == std::string::npos,
          "instant cue emits a single start timestamp run");

  docv1::Document parsed_acc = base_document("parsed-acc");
  require(!grparse::parse_doclang_tracks(acceptance_xml, &parsed_acc).has_value(),
          "parse_doclang_tracks parses acceptance XML");
  require_equal(parsed_acc.tracks_size(), 1, "one parsed track");
  require(parsed_acc.tracks(0).label() == docv1::DOC_ITEM_LABEL_TRACK &&
              parsed_acc.tracks(0).label_raw() == "track",
          "parsed track sets TRACK and label_raw='track'");
  require_equal(parsed_acc.texts_size(), 1, "one parsed cue");
  const auto& parsed_ts = parsed_acc.texts(0).text().base().source(0).track();
  require(std::abs(parsed_ts.start_time() - 12.5) < 1e-6 &&
              parsed_ts.end_time() == parsed_ts.start_time() && parsed_ts.voice() == "Host",
          "parsed instant cue keeps 12.5==12.5 and voice='Host'");
  require_equal(grparse::render_doclang(parsed_acc), acceptance_xml,
                "DocLang serialize -> parse -> serialize is idempotent for instant track");

  // Full rich track round-trip matching docling-core track.gt.dclg.xml semantics.
  const docv1::Document rich = wire_round_trip(build_rich_track_doc());
  require(!grparse::track_validation_error(rich).has_value(), "rich remote-URL track valid");
  const std::string rich_xml = grparse::render_doclang(rich);
  docv1::Document parsed_rich = base_document("parsed-rich");
  require(!grparse::parse_doclang_tracks(rich_xml, &parsed_rich).has_value(),
          "parse_doclang_tracks parses rich track XML");
  require_equal(grparse::render_doclang(parsed_rich), rich_xml,
                "rich DocLang <track> round-trips idempotently");

  // Parse upstream docling-core track.gt.dclg.xml golden verbatim.
  static constexpr std::string_view kUpstreamGolden = R"xml(
<doclang version="0.10">
  <text>
    <location value="27"/>
    <location value="28"/>
    <location value="293"/>
    <location value="66"/>
    Quarterly review
  </text>
  <track>
    <location value="27"/>
    <location value="95"/>
    <location value="197"/>
    <location value="265"/>
    <cover>
      <src uri="https://example.com/poster.png"/>
    </cover>
    <bdiv/>
    <seconds value="0"/>
    <seconds value="2"/>
    <msecs value="120"/>
    <frame>
      <src uri="https://example.com/frame_0.png"/>
    </frame>
    <voice>Alice</voice>
    Welcome to the quarterly review.
    <voice>Bob</voice>
    <![CDATA[Thanks, Alice & team.]]>
    <bdiv/>
    <seconds value="3"/>
    <msecs value="100"/>
    <seconds value="5"/>
    <msecs value="360"/>
    <content> Revenue grew by 12% this quarter.</content>
    <voice></voice>
    Costs stayed flat.
    <bdiv/>
    <hours value="1"/>
    <minutes value="2"/>
    <seconds value="5"/>
    <msecs value="500"/>
    <hours value="1"/>
    <minutes value="2"/>
    <seconds value="6"/>
    Thank you.
  </track>
</doclang>
)xml";
  docv1::Document from_golden = base_document("golden");
  const auto golden_err = grparse::parse_doclang_tracks(kUpstreamGolden, &from_golden);
  require(!golden_err.has_value(), "upstream golden parses: " + golden_err.value_or(""));
  require_equal(from_golden.tracks_size(), 1, "golden yields 1 track");
  require_equal(from_golden.tracks(0).image().uri(), std::string("https://example.com/poster.png"),
                "golden cover URI preserved");
  require_equal(from_golden.pictures_size(), 1, "golden yields 1 instant frame");
  require(from_golden.pictures(0).source(0).track().start_time() == 0.0 &&
              from_golden.pictures(0).source(0).track().end_time() == 0.0,
          "frame is instant at start_time");
  require_equal(from_golden.texts_size(), 5, "golden yields 5 transcript turns");
  require_equal(from_golden.texts(1).text().base().text(), std::string("Thanks, Alice & team."),
                "CDATA turn preserved");
  require_equal(from_golden.texts(2).text().base().text(),
                std::string(" Revenue grew by 12% this quarter."),
                "<content> leading space preserved");
  require(!from_golden.texts(3).text().base().source(0).track().has_voice(),
          "<voice></voice> clears prior speaker");
  require(std::abs(from_golden.texts(4).text().base().source(0).track().start_time() - 3725.5) <
              1e-6 &&
              std::abs(from_golden.texts(4).text().base().source(0).track().end_time() - 3726.0) <
                  1e-6,
          "hours/minutes/seconds/msecs block parses accurately");

  // Loopback gRPC ConvertSource carries TrackItem + DocLang <track>.
  FakeXmlCollector xml_collector(acceptance);
  BoundService xml_server(&xml_collector);
  grparse::CollectorTargets targets;
  targets.xml = xml_server.target();
  UnusedRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<UnusedPageSource>();
      });
  grparse::DocumentParserService parser(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  BoundService parse_server(&parser);
  auto stub = parsev1::ParseService::NewStub(
      grpc::CreateChannel(parse_server.target(), grpc::InsecureChannelCredentials()));
  parsev1::ConvertSourceRequest req;
  const std::string dclx = grparse::render_dclx(acceptance);
  auto* file = req.mutable_request()->add_sources()->mutable_file();
  file->set_filename("track.dclx");
  file->set_base64_string(grparse::encode_base64(dclx.data(), dclx.size()));
  req.mutable_request()->mutable_options()->add_from_formats(parsev1::INPUT_FORMAT_DCLX);
  req.mutable_request()->mutable_options()->add_to_formats(parsev1::OUTPUT_FORMAT_DOCLANG);
  parsev1::ConvertSourceResponse resp;
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(15));
  const grpc::Status st = stub->ConvertSource(&ctx, req, &resp);
  require(st.ok(), "ConvertSource with TrackItem succeeds: " + st.error_message());
  require(resp.response().document().exports().doclang().contains("<track>"),
          "ConvertSource DocLang export contains <track>");
}

void verify_track_validation_and_collector_rejections() {
  // Audio mimetype on video field rejected.
  {
    docv1::Document bad = build_acceptance_track_doc();
    bad.mutable_tracks(0)->mutable_video()->set_mimetype(docv1::MEDIA_MIME_TYPE_MP3);
    bad.mutable_tracks(0)->mutable_video()->set_file_path("bad.mp3");
    const auto err = grparse::track_validation_error(wire_round_trip(bad));
    require(err.has_value() && err->contains("not a video media type"),
            "video ref with audio/* mimetype rejected");
  }
  // Video mimetype on audio field rejected.
  {
    docv1::Document bad = build_acceptance_track_doc();
    bad.mutable_tracks(0)->mutable_audio()->set_mimetype(docv1::MEDIA_MIME_TYPE_MP4);
    const auto err = grparse::track_validation_error(wire_round_trip(bad));
    require(err.has_value() && err->contains("not an audio media type"),
            "audio ref with video/* mimetype rejected");
  }
  // Unspecified / unknown mimetype rejected.
  for (int raw : {0, 99}) {
    docv1::Document bad = build_acceptance_track_doc();
    bad.mutable_tracks(0)->mutable_audio()->set_mimetype(static_cast<docv1::MediaMimeType>(raw));
    const auto err = grparse::track_validation_error(wire_round_trip(bad));
    require(err.has_value() && err->contains("not a known MediaMimeType"),
            "unknown MediaMimeType rejected: " + std::to_string(raw));
  }
  // data: URI rejected on url and file_path.
  {
    docv1::Document bad = build_acceptance_track_doc();
    bad.mutable_tracks(0)->mutable_audio()->set_url("DATA:audio/mpeg;base64,SUQz");
    const auto err = grparse::track_validation_error(wire_round_trip(bad));
    require(err.has_value() && err->contains("data: URI"), "data: URL rejected");
  }
  {
    docv1::Document bad = build_acceptance_track_doc();
    bad.mutable_tracks(0)->mutable_audio()->set_file_path("data:audio/mpeg;base64,SUQz");
    const auto err = grparse::track_validation_error(wire_round_trip(bad));
    require(err.has_value() && err->contains("data: URI"), "data: file_path rejected");
  }
  // Inverted TrackSource end_time < start_time rejected.
  {
    docv1::Document bad = build_acceptance_track_doc();
    bad.mutable_texts(0)->mutable_text()->mutable_base()->mutable_source(0)->mutable_track()->set_end_time(
        5.0);
    const auto err = grparse::track_validation_error(wire_round_trip(bad));
    require(err.has_value() && err->contains("must be >= start_time"),
            "inverted TrackSource rejected");
  }
  // Wrong label on TrackItem rejected.
  {
    docv1::Document bad = build_acceptance_track_doc();
    bad.mutable_tracks(0)->set_label(docv1::DOC_ITEM_LABEL_PICTURE);
    const auto err = grparse::track_validation_error(wire_round_trip(bad));
    require(err.has_value() && err->contains("DOC_ITEM_LABEL_TRACK"),
            "wrong TrackItem label rejected");
  }
  // Parser rejects inverted timestamp and non-decimal timestamp values.
  {
    docv1::Document parsed = base_document("bad-xml");
    require(grparse::parse_doclang_tracks(
                "<doclang><track><bdiv/><seconds value=\"10\"/><seconds value=\"5\"/>x</track></doclang>",
                &parsed)
                .has_value(),
            "DocLang parser rejects inverted cue timestamps");
    require(grparse::parse_doclang_tracks(
                "<doclang><track><bdiv/><seconds value=\"-1\"/>x</track></doclang>", &parsed)
                .has_value(),
            "DocLang parser rejects negative timestamp value");
  }

  // Loopback StreamProcessDocument rejects invalid track collector output as INVALID_ARGUMENT.
  docv1::Document stream_bad = build_acceptance_track_doc();
  stream_bad.mutable_tracks(0)->mutable_video()->set_mimetype(docv1::MEDIA_MIME_TYPE_WAV);
  stream_bad.mutable_tracks(0)->mutable_video()->set_url("https://example.com/wrong.wav");
  FakeEmailCollector bad_email(stream_bad);
  BoundService email_server(&bad_email);
  grparse::CollectorTargets targets;
  targets.email = email_server.target();
  UnusedRecognizer recognizer;
  grparse::PageScheduler scheduler(
      recognizer, {1, 2, 1, 2, 1, 1, 1},
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) {
        return std::make_shared<UnusedPageSource>();
      });
  grparse::DocumentStreamingService streaming(
      scheduler, std::make_shared<grparse::CollectorEndpoints>(targets));
  BoundService stream_server(&streaming);
  auto stub = parsev1::ParseStreamingService::NewStub(
      grpc::CreateChannel(stream_server.target(), grpc::InsecureChannelCredentials()));
  grpc::ClientContext ctx;
  auto call = stub->StreamProcessDocument(&ctx);
  parsev1::DocumentChunk chunk;
  chunk.set_document_id("track-bad");
  chunk.set_filename("bad.eml");
  chunk.set_content_type("message/rfc822");
  chunk.add_collectors(parsev1::COLLECTOR_EMAIL);
  chunk.set_data("From: a@b\r\n\r\nhi");
  chunk.set_complete(true);
  require(call->Write(chunk), "writes chunk");
  call->WritesDone();
  parsev1::DocumentStreamEvent ev;
  while (call->Read(&ev)) {
  }
  const grpc::Status status = call->Finish();
  require(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT &&
              status.error_message().contains("invalid track"),
          "StreamProcessDocument returns INVALID_ARGUMENT on invalid track: " +
              status.error_message());
}

void verify_track_merge_exports_and_chunking() {
  docv1::Document target = build_acceptance_track_doc();
  docv1::Document second = build_acceptance_track_doc();
  grparse::merge_documents(std::move(second), &target);
  require_equal(target.tracks_size(), 2, "merge appends second TrackItem");
  require_equal(target.tracks(1).self_ref(), std::string("#/tracks/1"),
                "merged track renumbered to #/tracks/1");
  require_equal(target.texts(1).text().base().parent().ref(), std::string("#/tracks/1"),
                "merged cue parent rewritten to #/tracks/1");

  const docv1::Document rich = build_rich_track_doc();
  const std::string cjson = grparse::render_canonical_json(rich);
  require(cjson.contains("\"label\": \"track\"") && cjson.contains("\"mimetype\": \"video/mp4\""),
          "canonical JSON includes track and video mimetype");
  const std::string md = grparse::render_markdown(rich);
  const std::string html = grparse::render_html(rich);
  const std::string vtt = grparse::render_vtt(rich);
  require(md.contains("Welcome to the quarterly review.") &&
              html.contains("Welcome to the quarterly review."),
          "Markdown and HTML walk TrackItem cues");
  require(vtt.contains("<v Alice>Welcome to the quarterly review.") &&
              vtt.contains("01:02:05.500 --> 01:02:06.000"),
          "VTT export walks TrackItem cues");

  const grparse::chunking::OffsetTable offsets;
  const auto chunks = grparse::chunking::chunk_hierarchical(
      rich, offsets, grparse::chunking::ChunkOptions{}, "video.mp4");
  require(chunks.size() >= 5, "hierarchical chunker emits track cue chunks");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("track-schema-112-test", "all checks passed", {
      verify_proto_tags_and_media_mimetypes,
      verify_track_wire_and_doclang_round_trip,
      verify_track_validation_and_collector_rejections,
      verify_track_merge_exports_and_chunking,
  });
}
