#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <grpcpp/support/status.h>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/markup/v1/markup.pb.h"
#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "grparse/collector_cancel.h"
#include "grparse/warning.h"
#include "grparse/workbook_cells.h"

namespace grparse {

// The absolute wall-clock ceiling a collector leg may not outlive, threaded
// down from the inbound call's own deadline. Absolute rather than a
// duration on purpose: a call can sit in the executor queue for as long as
// the queue is deep, and only an absolute instant survives that wait
// unchanged.
using CollectorDeadline = std::chrono::system_clock::time_point;

// "The call carried no deadline", which leaves every leg on its own static
// cap. It is the default everywhere a deadline is threaded, so a caller that
// has none to give keeps exactly today's behaviour.
inline constexpr CollectorDeadline kNoCollectorDeadline = CollectorDeadline::max();

// The deadline one leg's ClientContext gets: the sooner of the inbound
// ceiling and the leg's own cap measured from now. A leg never outlives the
// client that asked for it, and never runs past its cap when the client is
// more patient than the cap is.
CollectorDeadline capped_collector_deadline(CollectorDeadline inbound,
                                            std::chrono::system_clock::duration cap);

// Docling ConvertDocumentsOptions.document_timeout (seconds): when set and
// positive, the inbound collector ceiling is the sooner of the gRPC deadline
// and now+timeout. Zero/negative are rejected by validate_document_timeout.
CollectorDeadline deadline_with_document_timeout(CollectorDeadline inbound,
                                                 bool has_timeout,
                                                 double timeout_seconds);

// INVALID_ARGUMENT when document_timeout is set but not positive.
grpc::Status validate_document_timeout(bool has_timeout, double timeout_seconds,
                                       std::string_view surface);

// Which of its wires a collector leg ended up speaking. A client written for
// a collector's bidirectional RPC falls back to the collector's older calls
// only when the collector answers UNIMPLEMENTED, and the fallback is
// recorded here, never silent.
enum class CollectorProtocol {
  // The leg spoke the collector's current wire.
  kCurrent,
  // The collector did not implement the current wire; the leg used the
  // older one.
  kLegacyFallback,
};

// One collector's complete output: its projected Document (source-tagged by
// the collector itself) or the reason it could not contribute.
struct CollectorOutcome {
  bool success = false;
  // Failure detail and its gRPC mapping, meaningful when success is false.
  // The code survives so a parse whose only collector fails can report the
  // collector's own status class instead of a generic INTERNAL.
  std::string error;
  grpc::StatusCode code = grpc::StatusCode::INTERNAL;
  // The collector's extraction warnings: a peer's own words verbatim, and
  // what this leg itself decided with its typed code (grparse/warning.h).
  std::vector<Warning> warnings;
  ai::pipestream::document::v1::Document document;
  CollectorProtocol protocol = CollectorProtocol::kCurrent;
  // The sheets of a workbook this leg did not read to the end (the calamine
  // leg, when a sheet's read fails or its stream ends early). The leg is
  // still a success and `document` holds what arrived, but a sheet listed
  // here is a part: the coordinator never lets it replace another reader's
  // whole sheet (workbook_cells.h).
  std::vector<IncompleteSheet> incomplete_sheets;
  // The dates of a workbook that this leg rounded up (the calamine leg).
  RoundedUpDates rounded_up_dates;
};

// One collector planned into a parse: its wire identity and the callable
// that produces its outcome. The callable must not throw; failures are
// outcomes.
// The wire name of a collector, as its items' CollectorSource spells it.
const char* collector_name(ai::pipestream::parse::v1::Collector collector);

struct PlannedCollector {
  ai::pipestream::parse::v1::Collector id =
      ai::pipestream::parse::v1::COLLECTOR_UNSPECIFIED;
  std::function<CollectorOutcome()> run;
  // A routed office fan-out leg (calamine beside the libreoffice default): it reads the same bytes as the plan's primary, so once an
  // earlier leg has contributed a body, its own body reading drops and only
  // its document-level claims merge. Explicit selections never set this:
  // they stay verbatim, body readings and all.
  bool office_fanout = false;
};

// The wire classification of a collector's failure, from the status class it
// failed with: DEADLINE_EXCEEDED is a timeout, RESOURCE_EXHAUSTED capacity,
// UNAVAILABLE / INVALID_ARGUMENT / FAILED_PRECONDITION / UNIMPLEMENTED a
// backend that could not be reached or would not take the bytes, CANCELLED /
// INTERNAL / UNKNOWN internal, anything else UNKNOWN.
ai::pipestream::parse::v1::FailureCategory failure_category_for(grpc::StatusCode code);

// One collector that could not contribute to an otherwise surviving parse.
struct CollectorFailureInfo {
  ai::pipestream::parse::v1::Collector id =
      ai::pipestream::parse::v1::COLLECTOR_UNSPECIFIED;
  std::string error;
  grpc::StatusCode code = grpc::StatusCode::INTERNAL;
};

// The scatter-gather result: every successful collector's output merged
// additively, plus the failures and per-collector warnings of the run.
struct CoordinatorResult {
  ai::pipestream::document::v1::Document document;
  std::vector<CollectorFailureInfo> failures;
  std::vector<std::pair<ai::pipestream::parse::v1::Collector, Warning>> warnings;
  int succeeded = 0;
};

// Adds a DEADLINE_EXCEEDED failure for every warning of the run that is about
// work a time limit cut short (Warning::ran_out_of_time), so the conversion
// reads as partial and its error names the limit. Called once, when the
// run's warnings are complete.
void report_time_limits(CoordinatorResult* result);

// Runs every planned collector concurrently and merges the successful
// outputs additively into `base` in plan order, so the merged document is
// deterministic regardless of finish order. A collector that fails becomes
// a failure entry; it never sinks the parse while another collector
// succeeds. A leg marked as an office fan-out drops its body reading once an
// earlier leg has contributed one (see PlannedCollector::office_fanout);
// its document-level claims still merge and rank.
CoordinatorResult run_collectors(
    std::vector<PlannedCollector> collectors,
    ai::pipestream::document::v1::Document base);

// True when the filename extension or the content type names an office
// format the libreoffice collector owns.
bool office_format(const std::string& filename, const std::string& content_type);

// True when the document is a workbook grpc-calamine reads: xls/xlsx/xlsm/
// xlsb/ods. Deliberately not csv/tsv: calamine is not a delimited-text
// reader, however the claim ranks score it.
bool calamine_workbook_format(const std::string& filename, const std::string& content_type);

// The fan-out a routed office plan gains: a calamine leg when the calamine
// endpoint is configured and the format is a workbook calamine reads.
// Appended after the routed default, so the legs merge in plan order and
// the claim ranks decide conflicts. Word processing and presentation
// formats gain no leg: libreoffice is their only collector, so its failure
// fails the parse. An encrypted workbook gains no leg either: calamine has
// no decryption, so the leg could only fail, and its failure would mark a
// workbook libreoffice opened with a candidate password as a partial
// parse. Callers only fan out an implicit
// (routed) plan; an explicit selection stays verbatim, and a leg already in
// the plan is never duplicated.
void append_office_fanout(std::vector<ai::pipestream::parse::v1::Collector>* plan,
                          const std::string& filename, const std::string& content_type,
                          bool calamine_configured, bool encrypted);

// The collector a document routes to when the caller selects none: office
// formats to libreoffice, WARC archives (.warc and its gzip/zstd/lz4 forms,
// or the application/warc content type) to fastwarc, the wiki storage
// dialect to the in-process storage handler, audio and video to asr,
// .eml/.msg to email, XML
// and its archive forms (.dclx, .tar.gz METS exports) to xml, .epub to
// epub, text markup (Markdown, HTML, AsciiDoc, LaTeX, WebVTT, BoxNote,
// JSON) to markup, everything else (PDF, raster) to the in-process CV
// path. EBCDIC never routes by format: raw records have no extension or
// magic worth trusting, and a parse needs a layout only an explicit caller
// can supply.
ai::pipestream::parse::v1::Collector route_collector(const std::string& filename,
                                                     const std::string& content_type);

// The default route with the bytes consulted: the mimetype is resolved the
// way the origin's is (the declared type, then the bytes, then the name;
// content_sniff.h) and handed to route_collector as the content type, so a
// document whose name says nothing (no extension, an .bin upload) still
// reaches the collector its bytes belong to instead of failing on the CV
// path. A name that declares a type (any extension content_sniff.h knows)
// keeps its say and the bytes are not consulted: "image.png" holding text
// is a bad image, not a markup document. A declared application/octet-stream
// counts as no declaration.
ai::pipestream::parse::v1::Collector route_document(const std::string& filename,
                                                    const std::string& declared_content_type,
                                                    std::string_view bytes);

// The format hint the markup collector is dialed with, from the filename
// extension and content type. Plain text (.txt, text/plain) is read as
// Markdown, of which it is the trivial case. `MARKUP_FORMAT_UNSPECIFIED`
// when neither resolves one, which asks the collector to sniff the bytes
// itself.
ai::pipestream::markup::v1::MarkupFormat markup_format_for(
    const std::string& filename, const std::string& content_type);

// Resolves the collector plan for a document: an explicit selection wins
// verbatim (unspecified entries and duplicates dropped, order kept); an
// empty selection becomes the routed default.
std::vector<ai::pipestream::parse::v1::Collector> resolve_collectors(
    const std::vector<ai::pipestream::parse::v1::Collector>& requested,
    ai::pipestream::parse::v1::Collector routed);

}  // namespace grparse
