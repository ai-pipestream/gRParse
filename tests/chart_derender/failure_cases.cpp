// What a caller is told of an item, a peer or a leg that failed.

#include "cases.h"
#include "common.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "grparse/base64.h"
#include "grparse/chart_derender.h"
#include "grparse/data_totals.h"
#include "support/check.h"

namespace chart_derender_test {

void verify_skip_events_and_empty_tables_count_as_skipped() {
  for (FakeMode mode : {FakeMode::kSkip, FakeMode::kRefused, FakeMode::kEmptyTable}) {
    FakeEnrichService fake(mode);
    ServerFixture server(&fake);
    docv1::Document document = sample_document();
    const std::string before = document.SerializeAsString();
    const uint64_t skipped_before = grparse::data_totals().chart_derender_skipped;
    const grparse::ChartDerenderReport report =
        grparse::derender_charts(server.channel(), options_for(server.target()), &document);
    require(report.candidates == 1 && report.derendered == 0 && report.skipped == 1,
            "a skip event or an empty table is one skipped candidate");
    require(report.warnings.size() == 1 && report.warnings[0].message.contains("#/pictures/0"),
            "the skip names the picture: " +
                (report.warnings.empty() ? std::string("no warning") : report.warnings[0].message));
    if (mode == FakeMode::kSkip) {
      require(report.warnings[0].message.contains("SKIP_REASON_VLM_ERROR") &&
                  report.warnings[0].message.contains("503"),
              "the peer's reason and detail survive");
    }
    if (mode == FakeMode::kRefused) {
      require(report.warnings[0].message.contains("SKIP_REASON_ENDPOINT_REFUSED") &&
                  report.warnings[0].message.contains("not public"),
              "an endpoint the enrich policy refused is reported by name: " + report.warnings[0].message);
    }
    require(grparse::data_totals().chart_derender_skipped == skipped_before + 1,
            "the skipped counter moves by one");
    require(report.timeout_error.empty() && grparse::enrich_leg_status(report).ok(),
            "a skip that is not a timeout fails nothing");
    require(document.SerializeAsString() == before, "the document is byte-identical");
  }
}

// A VLM call the peer gave up on comes back as a skip on a stream that ends
// OK, so the stream's status alone would pass it off as enriched.
void verify_an_item_the_peer_timed_out_is_an_error() {
  FakeEnrichService fake(FakeMode::kItemTimeout);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  const grparse::ChartDerenderReport report =
      grparse::derender_charts(server.channel(), options_for(server.target()), &document);
  const grpc::Status status = grparse::enrich_leg_status(report);
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED,
          "an item the peer timed out fails the leg DEADLINE_EXCEEDED");
  require(status.error_message().contains("#/pictures/0 within the limit on one call, 4.5 s "
                                           "(GRPARSE_ENRICH_ITEM_TIMEOUT_MS)") &&
              status.error_message().contains("the per-call timeout was 300 s"),
          "the error names the item, the limit, its setting and the peer's words: " +
              status.error_message());
  // A limit the request set is named as the request's.
  docv1::Document asked = sample_document();
  grparse::ChartDerenderOptions from_request = options_for(server.target());
  from_request.item_timeout_setting = "picture_description_api.timeout";
  require(grparse::enrich_leg_status(
              grparse::derender_charts(server.channel(), from_request, &asked))
              .error_message()
              .contains("4.5 s (picture_description_api.timeout)"),
          "the request's own limit is the one named");
}

// The first timed-out item has failed the request, so the leg does not wait
// for a peer that is still working through the rest.
void verify_the_first_item_timeout_ends_the_leg() {
  FakeEnrichService fake(FakeMode::kItemTimeoutThenSlow);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  const auto started = std::chrono::steady_clock::now();
  const grparse::ChartDerenderReport report =
      grparse::derender_charts(server.channel(), options_for(server.target()), &document);
  require(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(1200),
          "the leg ends at the first item timeout, not at the peer's pace");
  const grpc::Status status = grparse::enrich_leg_status(report);
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED &&
              status.error_message().contains("GRPARSE_ENRICH_ITEM_TIMEOUT_MS"),
          "the item limit stays the reason after the cancel: " + status.error_message());
  for (const grparse::Warning& warning : report.warnings) {
    require(!warning.message.contains("CANCELLED"),
            "the leg's own cancel is not reported as the peer's failure: " + warning.message);
  }
}

void verify_deadline_bounds_the_leg_and_is_an_error() {
  FakeEnrichService fake(FakeMode::kSlow);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  const std::string before = document.SerializeAsString();
  const auto started = std::chrono::steady_clock::now();
  const grparse::ChartDerenderReport report = grparse::derender_charts(
      server.channel(), options_for(server.target(), std::chrono::milliseconds(300)), &document);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  require(elapsed < std::chrono::milliseconds(1200),
          "the leg returns at its own deadline, not the peer's pace");
  require(report.candidates == 1 && report.derendered == 0 && report.skipped == 1,
          "a timed-out candidate is skipped");
  require(!report.warnings.empty() && report.warnings[0].message.contains("DEADLINE_EXCEEDED"),
          "the timeout is reported as such: " +
              (report.warnings.empty() ? std::string("no warning") : report.warnings[0].message));
  require(document.SerializeAsString() == before, "a timeout leaves the document untouched");
  const grpc::Status status = grparse::enrich_leg_status(report);
  require(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED &&
              status.error_message().contains("0.3 s limit (GRPARSE_ENRICH_TIMEOUT_MS)"),
          "a timeout is an error that names the setting that ran out: " +
              status.error_message());
  // The inbound call's own deadline caps the leg even when the configured
  // timeout is generous.
  docv1::Document again = sample_document();
  const auto started_again = std::chrono::steady_clock::now();
  const grpc::Status inbound = grparse::enrich_leg_status(
      grparse::derender_charts(server.channel(), options_for(server.target()), &again,
                               std::chrono::system_clock::now() + std::chrono::milliseconds(200)));
  require(std::chrono::steady_clock::now() - started_again < std::chrono::milliseconds(1200),
          "the inbound deadline wins over the leg's own timeout");
  require(inbound.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED &&
              inbound.error_message().contains("the request's deadline ran out"),
          "the request's deadline is named, not the setting: " + inbound.error_message());
  require(grparse::ChartDerenderOptions().timeout == std::chrono::hours(1) &&
              grparse::ChartDerenderOptions().item_timeout == std::chrono::seconds(120),
          "by default a model call gets 120 s and the whole leg one hour");
}

// The leg ends with the inbound call: a cancelled caller cancels the enrich
// call instead of leaving it to run out its own timeout.
void verify_cancel_hook_ends_the_leg() {
  FakeEnrichService fake(FakeMode::kSlow);
  ServerFixture server(&fake);
  docv1::Document document = sample_document();
  const auto started = std::chrono::steady_clock::now();
  const grparse::ChartDerenderReport report = grparse::derender_charts(
      server.channel(), options_for(server.target()), &document, grparse::kNoCollectorDeadline,
      [started] { return std::chrono::steady_clock::now() - started > std::chrono::milliseconds(200); });
  require(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(1000),
          "the leg returns once the caller is gone, not at the peer's pace");
  require(!report.warnings.empty() && report.warnings[0].message.contains("CANCELLED"),
          "the cancel is reported as such: " +
              (report.warnings.empty() ? std::string("no warning") : report.warnings[0].message));
}

namespace {

// A peer that answers each image before it reads the next: its answers fill
// this client's receive window, it stops reading, and an upload that sent
// every image before reading anything would stall until the deadline.
class InterleavingEnrichService final : public enrichv1::EnrichService::Service {
 public:
  grpc::Status EnrichDocument(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<enrichv1::EnrichDocumentResponse, enrichv1::EnrichDocumentRequest>*
          stream) override {
    enrichv1::EnrichDocumentRequest request;
    enrichv1::EnrichDocumentResponse event;
    uint32_t skips = 0;
    while (stream->Read(&request)) {
      if (!request.has_image()) continue;
      event.Clear();
      event.mutable_skipped()->set_self_ref(request.image().self_ref());
      event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_VLM_ERROR);
      event.mutable_skipped()->set_detail(std::string(512U * 1024U, 'x'));
      if (!stream->Write(event)) break;
      ++skips;
    }
    event.Clear();
    event.mutable_complete()->set_skipped(skips);
    stream->Write(event);
    return grpc::Status::OK;
  }
};

}  // namespace

void verify_answers_are_read_while_images_go_out() {
  InterleavingEnrichService fake;
  ServerFixture server(&fake);
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  const std::string pixels = kPng + std::string(512U * 1024U, 'p');
  constexpr int kPictures = 40;
  for (int index = 0; index < kPictures; ++index) {
    add_picture(&document, "bar_chart", false)
        ->mutable_image()
        ->set_uri("data:image/png;base64," + grparse::encode_base64(pixels.data(), pixels.size()));
  }
  const auto started = std::chrono::steady_clock::now();
  const grparse::ChartDerenderReport report = grparse::derender_charts(
      server.channel(), options_for(server.target(), std::chrono::milliseconds(20000)), &document);
  require(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(10000),
          "the leg finishes long before its deadline");
  require(report.candidates == kPictures && report.skipped == kPictures,
          "every image was answered: " + std::to_string(report.skipped));
  for (const grparse::Warning& warning : report.warnings) {
    require(!warning.message.contains("DEADLINE_EXCEEDED"),
            "the leg did not stall: " + warning.message.substr(0, 200));
  }
}

void verify_unreachable_peer_is_a_warning() {
  docv1::Document document = sample_document();
  const std::string before = document.SerializeAsString();
  // Port 1 refuses; wait_for_ready is off so the call fails fast.
  auto channel = grpc::CreateChannel("127.0.0.1:1", grpc::InsecureChannelCredentials());
  const auto started = std::chrono::steady_clock::now();
  const grparse::ChartDerenderReport report = grparse::derender_charts(
      channel, options_for("127.0.0.1:1", std::chrono::milliseconds(2000)), &document);
  require(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(2500),
          "an unreachable peer does not hold the parse past the leg's timeout");
  require(report.derendered == 0 && report.skipped == 1 && !report.warnings.empty(),
          "the failure is one skipped candidate and a warning");
  require(document.SerializeAsString() == before, "the document is untouched");
}

namespace {

// Reads the request to its end, then answers with the same events whatever
// was asked: the stream a test wants the client to reconcile.
class ScriptedEnrichService final : public enrichv1::EnrichService::Service {
 public:
  explicit ScriptedEnrichService(std::vector<enrichv1::EnrichDocumentResponse> events)
      : events_(std::move(events)) {}

  grpc::Status EnrichDocument(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<enrichv1::EnrichDocumentResponse, enrichv1::EnrichDocumentRequest>*
          stream) override {
    enrichv1::EnrichDocumentRequest request;
    while (stream->Read(&request)) {
    }
    for (const enrichv1::EnrichDocumentResponse& event : events_) stream->Write(event);
    return grpc::Status::OK;
  }

 private:
  const std::vector<enrichv1::EnrichDocumentResponse> events_;
};

enrichv1::EnrichDocumentResponse started_event(uint32_t descriptions, uint32_t code,
                                               uint32_t formulas) {
  enrichv1::EnrichDocumentResponse event;
  event.mutable_started()->set_picture_descriptions(descriptions);
  event.mutable_started()->set_code_enrichments(code);
  event.mutable_started()->set_formula_enrichments(formulas);
  return event;
}

enum class Job { kDescription, kCode, kFormula };

enrichv1::EnrichDocumentResponse annotation_event(Job job, const std::string& self_ref,
                                                  const std::string& text) {
  enrichv1::EnrichDocumentResponse event;
  enrichv1::ItemAnnotation* annotation = event.mutable_annotation();
  annotation->set_self_ref(self_ref);
  annotation->set_model("scripted-vlm");
  switch (job) {
    case Job::kDescription: annotation->mutable_description()->set_text(text); break;
    case Job::kCode: annotation->mutable_code()->set_text(text); break;
    case Job::kFormula: annotation->mutable_formula()->set_text(text); break;
  }
  return event;
}

enrichv1::EnrichDocumentResponse skipped_event(const std::string& self_ref) {
  enrichv1::EnrichDocumentResponse event;
  event.mutable_skipped()->set_self_ref(self_ref);
  event.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_VLM_ERROR);
  event.mutable_skipped()->set_detail("endpoint answered 503");
  return event;
}

enrichv1::EnrichDocumentResponse complete_event(uint32_t succeeded, uint32_t skipped,
                                                uint32_t failed) {
  enrichv1::EnrichDocumentResponse event;
  event.mutable_complete()->set_succeeded(succeeded);
  event.mutable_complete()->set_skipped(skipped);
  event.mutable_complete()->set_failed(failed);
  return event;
}

// sample_document plus a code item at #/texts/0 and a formula at #/texts/1.
docv1::Document document_with_code_and_formula() {
  docv1::Document document = sample_document();
  auto* code = document.add_texts()->mutable_code();
  code->set_self_ref("#/texts/0");
  code->set_text("x");
  auto* formula = document.add_texts()->mutable_formula();
  formula->mutable_base()->set_self_ref("#/texts/1");
  formula->mutable_base()->set_text("y");
  return document;
}

// The leg with every job but chart extraction on, against `events`.
grparse::ChartDerenderReport enrich_against(std::vector<enrichv1::EnrichDocumentResponse> events,
                                            docv1::Document* document) {
  ScriptedEnrichService fake(std::move(events));
  ServerFixture server(&fake);
  grparse::ChartDerenderOptions options = options_for(server.target());
  options.do_chart_extraction = false;
  options.do_picture_description = true;
  options.do_code_enrichment = true;
  options.do_formula_enrichment = true;
  return grparse::derender_charts(server.channel(), options, document);
}

}  // namespace

// An annotation the document cannot take (a reference it does not hold, an
// item of another kind) is not in the document afterwards, and the caller is
// told which item, typed, for the description, code and formula jobs alike.
void verify_unapplied_annotations_are_typed_warnings() {
  docv1::Document document = document_with_code_and_formula();
  const grparse::ChartDerenderReport report = enrich_against(
      {started_event(2, 2, 2),
       annotation_event(Job::kDescription, "#/pictures/1", "A photograph."),
       annotation_event(Job::kDescription, "#/pictures/9", "No such picture."),
       annotation_event(Job::kCode, "#/texts/0", "int x;"),
       annotation_event(Job::kCode, "#/texts/1", "that item is a formula"),
       annotation_event(Job::kFormula, "#/texts/1", "a+b"),
       annotation_event(Job::kFormula, "#/texts/5", "no such item"),
       complete_event(6, 0, 0)},
      &document);
  require(report.pictures_described == 1 && report.codes_enriched == 1 &&
              report.formulas_enriched == 1,
          "the annotations that fit are applied");
  require(document.pictures(1).meta().description().text() == "A photograph." &&
              document.texts(0).code().text() == "int x;" &&
              document.texts(1).formula().base().text() == "a+b",
          "and are in the document");
  const std::vector<grparse::Warning> unapplied =
      warnings_coded(report, docv1::WARNING_CODE_ENRICHMENT_NOT_APPLIED);
  require(unapplied.size() == 3 && unapplied[0].item_ref == "#/pictures/9" &&
              unapplied[1].item_ref == "#/texts/1" && unapplied[2].item_ref == "#/texts/5",
          "each unapplied annotation is one ENRICHMENT_NOT_APPLIED warning on its item:" +
              all_messages(report));
  require_equal(report.warnings.size(), size_t{3},
                "a stream whose counts add up raises nothing else");
  require_equal(report.annotations_received, 6, "every annotation on the stream is counted");
  require_equal(report.annotations_not_applied, 3,
                "the annotations that could not be applied are counted");
}

// EnrichStarted.unmatched_images: crops this side sent whose self_ref named
// no item in the peer's reading of the document, so their bytes reached
// nothing. The two sides disagree about the document, and the caller is
// told how many crops that cost, typed.
void verify_crops_the_peer_could_not_place_are_reported() {
  docv1::Document document = document_with_code_and_formula();
  enrichv1::EnrichDocumentResponse started = started_event(0, 1, 0);
  started.mutable_started()->set_unmatched_images(2);
  enrichv1::EnrichDocumentResponse code = annotation_event(Job::kCode, "#/texts/0", "int x;");
  code.mutable_annotation()->set_input(enrichv1::ANNOTATION_INPUT_IMAGE);
  const grparse::ChartDerenderReport report =
      enrich_against({started, code, complete_event(1, 0, 0)}, &document);
  require_equal(report.codes_enriched, 1, "the annotation that arrived is applied");
  const std::vector<grparse::Warning> mismatched =
      warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH);
  require(mismatched.size() == 1 && report.warnings.size() == 1,
          "crops the peer could not place are one COLLECTOR_COUNT_MISMATCH warning:" +
              all_messages(report));
  require(mismatched[0].count == std::optional<uint64_t>(2) &&
              mismatched[0].message.contains("crop"),
          "it states how many crops it stands for:" + all_messages(report));
}

// ItemAnnotation.input: a code or formula annotation marked TEXT_ONLY was
// written from the item's existing text, with no image of the item. It is a
// rewrite, not a reading of the page, and it replaces the item's text, so
// the caller is told on the item, typed. An annotation read from the image,
// or from a peer that does not say, raises nothing.
void verify_a_text_only_rewrite_is_said_on_the_item() {
  docv1::Document document = document_with_code_and_formula();
  enrichv1::EnrichDocumentResponse code = annotation_event(Job::kCode, "#/texts/0", "int x;");
  code.mutable_annotation()->set_input(enrichv1::ANNOTATION_INPUT_TEXT_ONLY);
  enrichv1::EnrichDocumentResponse formula = annotation_event(Job::kFormula, "#/texts/1", "a+b");
  formula.mutable_annotation()->set_input(enrichv1::ANNOTATION_INPUT_IMAGE);
  const grparse::ChartDerenderReport report =
      enrich_against({started_event(0, 1, 1), code, formula, complete_event(2, 0, 0)}, &document);
  require(report.codes_enriched == 1 && report.formulas_enriched == 1 &&
              document.texts(0).code().text() == "int x;" &&
              document.texts(1).formula().base().text() == "a+b",
          "both annotations are applied");
  const std::vector<grparse::Warning> text_only =
      warnings_coded(report, docv1::WARNING_CODE_ENRICHMENT_CROP_MISSING);
  require(text_only.size() == 1 && report.warnings.size() == 1,
          "the text-only rewrite is one ENRICHMENT_CROP_MISSING warning, and the item read "
          "from its image raises none:" + all_messages(report));
  require(text_only[0].item_ref == "#/texts/0" && text_only[0].message.contains("text alone"),
          "it is on the rewritten item and says what the model was given:" +
              all_messages(report));
}

// The trailer and the selection counts are read and held against what
// arrived: an item the peer says failed, a count the events do not bear
// out, and a stream that ends without its trailer each reach the caller
// typed, and the trailer's numbers are on the report.
void verify_the_trailer_is_reconciled_with_the_events() {
  {
    // Two descriptions selected, one answered, one failed at the peer.
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(2, 0, 0),
         annotation_event(Job::kDescription, "#/pictures/1", "A photograph."),
         complete_event(1, 0, 1)},
        &document);
    require(report.trailer_seen && report.trailer_succeeded == 1 && report.items_failed == 1,
            "the trailer's counts are on the report");
    const std::vector<grparse::Warning> mismatched =
        warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH);
    require(mismatched.size() == 2 && report.warnings.size() == 2,
            "a failed item is reported from the trailer and from the selection it leaves "
            "unanswered:" + all_messages(report));
    require(mismatched[0].count == std::optional<uint64_t>(1) &&
                mismatched[0].message.contains("failed") &&
                mismatched[1].count == std::optional<uint64_t>(1) &&
                mismatched[1].message.contains("picture description"),
            "each states how many items it stands for:" + all_messages(report));
  }
  {
    // A trailer that claims more than the stream carried.
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(1, 0, 0),
         annotation_event(Job::kDescription, "#/pictures/1", "A photograph."),
         complete_event(3, 2, 0)},
        &document);
    const std::vector<grparse::Warning> mismatched =
        warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH);
    require(mismatched.size() == 2 && report.warnings.size() == 2 &&
                mismatched[0].message.contains("3 annotation") &&
                mismatched[1].message.contains("2 skip"),
            "annotations and skips the trailer counts but the stream never carried are "
            "each a count mismatch:" + all_messages(report));
  }
  {
    // No trailer at all behind an OK status.
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(1, 0, 0),
         annotation_event(Job::kDescription, "#/pictures/1", "A photograph.")},
        &document);
    require(!report.trailer_seen &&
                warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_STREAM_INCOMPLETE).size() ==
                    1 &&
                report.warnings.size() == 1,
            "a stream that ends without EnrichComplete is reported as incomplete:" +
                all_messages(report));
  }
  {
    // Every selected item answered, by an annotation or a skip, and a
    // trailer that agrees: only the peer's own skip is passed on.
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(1, 1, 1),
         annotation_event(Job::kDescription, "#/pictures/1", "A photograph."),
         skipped_event("#/texts/0"), skipped_event("#/texts/1"), complete_event(1, 2, 0)},
        &document);
    require(report.skips_received == 2 && report.warnings.size() == 2 &&
                warnings_coded(report, docv1::WARNING_CODE_UNSPECIFIED).size() == 2,
            "a stream whose counts add up raises no warning of its own:" +
                all_messages(report));
  }
}

// grpc-enrich counts an item that failed outside the VLM call in the
// trailer's `failed` only, and also names it in a skip event with
// SKIP_REASON_INTERNAL_ERROR. That stream adds up: the failure is reported
// once, the skip is not a count the trailer contradicts, and the item was
// answered. A reason newer than the vendored contract arrives as a bare
// number and is passed on as one.
void verify_a_failed_item_named_by_a_skip_is_one_failure() {
  enrichv1::EnrichDocumentResponse internal_error = skipped_event("#/pictures/0");
  internal_error.mutable_skipped()->set_reason(enrichv1::SKIP_REASON_INTERNAL_ERROR);
  internal_error.mutable_skipped()->set_detail(
      "unexpected failure enriching this item: IllegalStateException");
  {
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(2, 0, 0),
         annotation_event(Job::kDescription, "#/pictures/1", "A photograph."), internal_error,
         complete_event(1, 0, 1)},
        &document);
    const std::vector<grparse::Warning> mismatched =
        warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH);
    require(mismatched.size() == 1 && mismatched[0].message.contains("failed") &&
                mismatched[0].count == std::optional<uint64_t>(1),
            "a failed item the peer also names in a skip is one count mismatch, the "
            "failure:" + all_messages(report));
    require(report.skips_received == 1 && report.items_failed == 1 &&
                report.warnings.size() == 2 &&
                warnings_coded(report, docv1::WARNING_CODE_UNSPECIFIED).size() == 1,
            "beside it only the peer's own skip is passed on:" + all_messages(report));
    require(report.warnings[0].message.contains("#/pictures/0") &&
                report.warnings[0].message.contains("SKIP_REASON_INTERNAL_ERROR") &&
                report.warnings[0].message.contains("IllegalStateException"),
            "the peer's skip is passed on with its reason and detail: " +
                report.warnings[0].message);
  }
  {
    // A reason this build's contract has no name for.
    enrichv1::EnrichDocumentResponse newer = skipped_event("#/pictures/0");
    newer.mutable_skipped()->set_reason(static_cast<enrichv1::SkipReason>(99));
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(1, 0, 0), newer, complete_event(0, 1, 0)}, &document);
    require(report.warnings.size() == 1 &&
                report.warnings[0].message.contains("skip reason 99"),
            "a skip reason this build has no name for is passed on by its number:" +
                all_messages(report));
  }
  {
    // More skip events than the trailer's skipped and failed can account for.
    docv1::Document document = document_with_code_and_formula();
    const grparse::ChartDerenderReport report = enrich_against(
        {started_event(2, 0, 0), internal_error, skipped_event("#/pictures/1"),
         complete_event(0, 0, 1)},
        &document);
    const std::vector<grparse::Warning> mismatched =
        warnings_coded(report, docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH);
    require(mismatched.size() == 2 && mismatched[0].message.contains("skip") &&
                mismatched[1].message.contains("failed"),
            "skip events neither trailer count explains are still a mismatch:" +
                all_messages(report));
  }
}

}  // namespace chart_derender_test

