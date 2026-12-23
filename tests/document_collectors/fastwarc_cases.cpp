// The fastwarc collector: records, their provenance and payload text, and the
// failures that keep the records already read.

#include "cases.h"
#include "common.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "fastwarc/v1/warc_service.grpc.pb.h"
#include "grparse/collector_coordinator.h"
#include "grparse/document_collectors.h"
#include "support/check.h"

namespace document_collectors_test {

namespace warcv1 = fastwarc::v1;

namespace {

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

}  // namespace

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

namespace {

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

}  // namespace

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

namespace {

// The last warning of `outcome`, which must carry `code`.
grparse::Warning require_last_warning(const grparse::CollectorOutcome& outcome,
                                      docv1::WarningCode code, const std::string& what) {
  require(!outcome.warnings.empty(), what + ": no warning at all");
  const grparse::Warning& last = outcome.warnings.back();
  require(last.code == code,
          what + ": " + docv1::WarningCode_Name(last.code) + " \"" + last.message + "\"");
  return last;
}

}  // namespace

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

}  // namespace document_collectors_test

