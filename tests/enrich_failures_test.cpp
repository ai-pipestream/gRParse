// Enrichment that was asked for and did not happen is never a plain success.
// Every skip reason has its meaning, and every way the leg can lose an item
// (a failed model server, a failed or silent enrich service, none at all)
// is a failure on the report, with how many items it cost and why. The
// surfaces turn those into PARTIAL_SUCCESS (streaming_service_test.cpp).

#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/enrich/v1/enrich_service.grpc.pb.h"
#include "grparse/chart_derender.h"
#include "grparse/enrich_failures.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace enrichv1 = ai::pipestream::enrich::v1;

namespace {

using grparse::SkipMeaning;
using grparse_test::require;
using grparse_test::require_equal;

enrichv1::EnrichDocumentResponse skip(const std::string& self_ref, int reason,
                                      const std::string& detail = "endpoint answered 503") {
  enrichv1::EnrichDocumentResponse event;
  event.mutable_skipped()->set_self_ref(self_ref);
  event.mutable_skipped()->set_reason(static_cast<enrichv1::SkipReason>(reason));
  event.mutable_skipped()->set_detail(detail);
  return event;
}

enrichv1::EnrichDocumentResponse latex(const std::string& self_ref) {
  enrichv1::EnrichDocumentResponse event;
  event.mutable_annotation()->set_self_ref(self_ref);
  event.mutable_annotation()->set_model("scripted-vlm");
  event.mutable_annotation()->mutable_formula()->set_text("read by the model");
  return event;
}

enrichv1::EnrichDocumentResponse started(uint32_t formulas) {
  enrichv1::EnrichDocumentResponse event;
  event.mutable_started()->set_formula_enrichments(formulas);
  return event;
}

enrichv1::EnrichDocumentResponse complete(uint32_t succeeded, uint32_t skipped, uint32_t failed) {
  enrichv1::EnrichDocumentResponse event;
  event.mutable_complete()->set_succeeded(succeeded);
  event.mutable_complete()->set_skipped(skipped);
  event.mutable_complete()->set_failed(failed);
  return event;
}

// Reads the whole request, plays its events and ends with its status.
class ScriptedPeer final : public enrichv1::EnrichService::Service {
 public:
  ScriptedPeer(std::vector<enrichv1::EnrichDocumentResponse> events, grpc::Status status)
      : events_(std::move(events)), status_(std::move(status)) {}

  grpc::Status EnrichDocument(
      grpc::ServerContext*,
      grpc::ServerReaderWriter<enrichv1::EnrichDocumentResponse, enrichv1::EnrichDocumentRequest>*
          stream) override {
    enrichv1::EnrichDocumentRequest request;
    while (stream->Read(&request)) {
    }
    for (const auto& event : events_) stream->Write(event);
    return status_;
  }

 private:
  const std::vector<enrichv1::EnrichDocumentResponse> events_;
  const grpc::Status status_;
};

docv1::Document three_formulas() {
  docv1::Document document;
  for (int index = 0; index < 3; index++) {
    auto* base = document.add_texts()->mutable_formula()->mutable_base();
    base->set_self_ref("#/texts/" + std::to_string(index));
    base->set_text("as printed");
  }
  return document;
}

grparse::ChartDerenderOptions formulas_only(const std::string& target) {
  grparse::ChartDerenderOptions options;
  options.target = target;
  options.do_chart_extraction = false;
  options.do_formula_enrichment = true;
  return options;
}

grparse::ChartDerenderReport enrich(std::vector<enrichv1::EnrichDocumentResponse> events,
                                    docv1::Document* document,
                                    grpc::Status status = grpc::Status::OK) {
  ScriptedPeer peer(std::move(events), std::move(status));
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&peer);
  const std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  require(server != nullptr && port != 0, "the scripted peer starts");
  const std::string target = "127.0.0.1:" + std::to_string(port);
  auto report = grparse::derender_charts(
      grpc::CreateChannel(target, grpc::InsecureChannelCredentials()), formulas_only(target),
      document);
  server->Shutdown();
  return report;
}

// The report's one failure, of `code`, saying each of `words`; the leg's
// status stays OK, so the rest of the document is delivered.
void require_lost(const grparse::ChartDerenderReport& report, grpc::StatusCode code,
                  const std::vector<std::string>& words, const std::string& what) {
  require_equal(report.failures.size(), size_t{1}, what + ": one failure");
  const grparse::EnrichFailure& failure = report.failures[0];
  require(failure.code == code, what + ": its status code: " + failure.error);
  for (const std::string& word : words) {
    require(failure.error.contains(word), what + ": it says '" + word + "': " + failure.error);
  }
  require(grparse::enrich_leg_status(report).ok(), what + ": the request itself does not fail");
}

// Every reason of the contract is listed here, so one added to it fails this
// test until someone decides what it means.
void verify_every_skip_reason_has_a_meaning() {
  const std::vector<std::pair<int, SkipMeaning>> meanings = {
      {enrichv1::SKIP_REASON_UNSPECIFIED, SkipMeaning::kLost},
      {enrichv1::SKIP_REASON_NO_IMAGE, SkipMeaning::kNothingLost},
      {enrichv1::SKIP_REASON_UNFETCHABLE_URI, SkipMeaning::kNothingLost},
      {enrichv1::SKIP_REASON_BELOW_AREA_THRESHOLD, SkipMeaning::kNothingLost},
      {enrichv1::SKIP_REASON_VLM_ERROR, SkipMeaning::kLost},
      {enrichv1::SKIP_REASON_ENDPOINT_REFUSED, SkipMeaning::kLost},
      {enrichv1::SKIP_REASON_OUTPUT_TRUNCATED, SkipMeaning::kLost},
      {enrichv1::SKIP_REASON_INTERNAL_ERROR, SkipMeaning::kLost},
      {enrichv1::SKIP_REASON_VLM_TIMEOUT, SkipMeaning::kTimedOut},
  };
  require_equal(static_cast<int>(meanings.size()),
                enrichv1::SkipReason_descriptor()->value_count(),
                "every reason of the contract has its meaning here");
  for (const auto& [reason, meaning] : meanings) {
    require(grparse::skip_meaning(skip("#/texts/0", reason).skipped()) == meaning,
            "the meaning of skip reason " + std::to_string(reason));
  }
  require(grparse::skip_meaning(skip("#/texts/0", 99).skipped()) == SkipMeaning::kLost,
          "a reason newer than the contract lost the work");
}

// The peer's words for a reply it read and could not use, as grpc-enrich
// writes them, against the ones for a call that failed.
void verify_an_unusable_answer_is_not_a_failed_server() {
  const auto meaning = [](const std::string& detail) {
    return grparse::skip_meaning(
        skip("#/texts/0", enrichv1::SKIP_REASON_VLM_ERROR, detail).skipped());
  };
  for (const char* answered :
       {"model returned no text", "chart model returned an empty summary",
        "chart model returned no CSV rows",
        "chart model reply carries no fenced python code block"}) {
    require(meaning(answered) == SkipMeaning::kNothingLost, std::string("an answer: ") + answered);
  }
  for (const char* failed :
       {"VLM endpoint call failed (ConnectException)", "VLM endpoint answered HTTP 503",
        "interrupted waiting for the VLM endpoint", "some newer wording", ""}) {
    require(meaning(failed) == SkipMeaning::kLost, std::string("a failure: ") + failed);
  }
}

void verify_each_lost_reason_is_a_failure_and_keeps_the_rest() {
  const std::vector<std::tuple<int, grpc::StatusCode, std::string>> cases = {
      {enrichv1::SKIP_REASON_VLM_ERROR, grpc::StatusCode::UNAVAILABLE, "model server failed"},
      {enrichv1::SKIP_REASON_ENDPOINT_REFUSED, grpc::StatusCode::FAILED_PRECONDITION,
       "refused the model endpoint"},
      {enrichv1::SKIP_REASON_OUTPUT_TRUNCATED, grpc::StatusCode::RESOURCE_EXHAUSTED,
       "output token limit"},
      {enrichv1::SKIP_REASON_INTERNAL_ERROR, grpc::StatusCode::INTERNAL, "enrich service failed"},
      {99, grpc::StatusCode::UNKNOWN, "skip reason this build does not know (99)"},
  };
  for (const auto& [reason, code, words] : cases) {
    const bool internal = reason == enrichv1::SKIP_REASON_INTERNAL_ERROR;
    docv1::Document document = three_formulas();
    const auto report = enrich({started(3), latex("#/texts/0"), skip("#/texts/1", reason),
                                skip("#/texts/2", reason),
                                complete(1, internal ? 0 : 2, internal ? 2 : 0)},
                               &document);
    const std::string what = "skip reason " + std::to_string(reason);
    require_lost(report, code, {"2 item(s)", words, "#/texts/1: endpoint answered 503"}, what);
    require(document.texts(0).formula().base().text() == "read by the model" &&
                document.texts(1).formula().base().text() == "as printed",
            what + ": what was answered is kept, the rest is as it was");
  }
}

void verify_skips_that_lose_nothing_stay_warnings() {
  docv1::Document document = three_formulas();
  const auto report =
      enrich({started(3), skip("#/texts/0", enrichv1::SKIP_REASON_NO_IMAGE, "no image"),
              skip("#/texts/1", enrichv1::SKIP_REASON_BELOW_AREA_THRESHOLD, "too small"),
              skip("#/texts/2", enrichv1::SKIP_REASON_VLM_ERROR, "model returned no text"),
              complete(0, 3, 0)},
             &document);
  require(report.failures.empty() && report.warnings.size() == 3,
          "three warnings and no failure");
}

void verify_a_failed_or_silent_service_is_a_failure() {
  {
    docv1::Document document = three_formulas();
    require_lost(enrich({started(3), latex("#/texts/0")}, &document,
                        grpc::Status(grpc::StatusCode::INTERNAL, "fell over")),
                 grpc::StatusCode::INTERNAL, {"2 item(s)", "INTERNAL", "fell over"},
                 "a call that fails half way");
  }
  {
    docv1::Document document = three_formulas();
    require_lost(enrich({started(3), latex("#/texts/0")}, &document), grpc::StatusCode::INTERNAL,
                 {"2 item(s)", "ended its stream early"}, "a stream without its trailer");
  }
  {
    docv1::Document document = three_formulas();
    require_lost(enrich({started(3), latex("#/texts/0"), complete(1, 0, 2)}, &document),
                 grpc::StatusCode::INTERNAL, {"2 item(s)", "gave no answer"},
                 "items the peer counts as failed and never names");
  }
  {
    docv1::Document document = three_formulas();
    const auto report = enrich({started(3), latex("#/texts/0"), latex("#/texts/1"),
                                latex("#/texts/2")},
                               &document, grpc::Status(grpc::StatusCode::INTERNAL, "too late"));
    require(report.failures.empty() && !report.warnings.empty(),
            "a call that fails after every answer lost nothing, and is still a warning");
  }
}

void verify_no_service_is_a_failure_only_with_work_to_do() {
  const std::string nobody = "127.0.0.1:1";
  const auto channel = grpc::CreateChannel(nobody, grpc::InsecureChannelCredentials());
  docv1::Document document = three_formulas();
  require_lost(grparse::derender_charts(channel, formulas_only(nobody), &document),
               grpc::StatusCode::UNAVAILABLE, {"3 item(s)", "UNAVAILABLE"}, "nobody listening");
  require_lost(grparse::derender_charts(nullptr, formulas_only(""), &document),
               grpc::StatusCode::FAILED_PRECONDITION, {"3 item(s)", "GRPARSE_ENRICH_TARGET"},
               "no service configured");
  docv1::Document plain;
  plain.add_texts()->mutable_text()->mutable_base()->set_text("no formula here");
  require(grparse::derender_charts(channel, formulas_only(nobody), &plain).failures.empty(),
          "a document without a formula lost nothing to an unreachable service");
  require(grparse::enrichable_items(plain, formulas_only(nobody)).empty(),
          "and has nothing to enrich");
}

void verify_a_cancelled_call_loses_nothing() {
  docv1::Document document = three_formulas();
  const std::string nobody = "127.0.0.1:1";
  const auto report = grparse::derender_charts(
      grpc::CreateChannel(nobody, grpc::InsecureChannelCredentials()), formulas_only(nobody),
      &document, grparse::kNoCollectorDeadline, [] { return true; });
  require(report.failures.empty(), "nobody is waiting for work the caller gave up on");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("enrich-failures-test", {
      verify_every_skip_reason_has_a_meaning,
      verify_an_unusable_answer_is_not_a_failed_server,
      verify_each_lost_reason_is_a_failure_and_keeps_the_rest,
      verify_skips_that_lose_nothing_stay_warnings,
      verify_a_failed_or_silent_service_is_a_failure,
      verify_no_service_is_a_failure_only_with_work_to_do,
      verify_a_cancelled_call_loses_nothing,
  });
}
