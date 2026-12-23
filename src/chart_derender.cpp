// The enrich leg: one call that sends a document's items and folds the
// answers as they arrive. What it sends and how an answer is folded are in
// chart_derender/.

#include "grparse/chart_derender.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/pipestream/enrich/v1/enrich_service.grpc.pb.h"
#include "grparse/data_totals.h"
#include "grparse/prometheus_metrics.h"
#include "grparse/table_cell_offsets.h"
#include "chart_derender/enrich_items.h"
#include "collectors/collector_support.h"

namespace grparse {

namespace docv1 = ai::pipestream::document::v1;
namespace enrichv1 = ai::pipestream::enrich::v1;

using namespace enrich;

namespace {

// grpc++ has no name table for status codes; the leg reports the ones a
// peer can realistically answer with and the number for anything else.
std::string status_code_name(grpc::StatusCode code) {
  switch (code) {
    case grpc::StatusCode::DEADLINE_EXCEEDED: return "DEADLINE_EXCEEDED";
    case grpc::StatusCode::UNAVAILABLE: return "UNAVAILABLE";
    case grpc::StatusCode::INVALID_ARGUMENT: return "INVALID_ARGUMENT";
    case grpc::StatusCode::RESOURCE_EXHAUSTED: return "RESOURCE_EXHAUSTED";
    case grpc::StatusCode::UNIMPLEMENTED: return "UNIMPLEMENTED";
    case grpc::StatusCode::CANCELLED: return "CANCELLED";
    case grpc::StatusCode::INTERNAL: return "INTERNAL";
    default: return "status " + std::to_string(static_cast<int>(code));
  }
}

std::string skip_reason_text(const enrichv1::ItemSkipped& skipped) {
  std::string text = enrichv1::SkipReason_Name(skipped.reason());
  // A reason newer than the vendored contract has no name here; its number
  // still says which one the peer meant.
  if (text.empty()) text = "skip reason " + std::to_string(static_cast<int>(skipped.reason()));
  if (skipped.chart_output() != enrichv1::CHART_OUTPUT_UNSPECIFIED) {
    text += ", " + enrichv1::ChartOutput_Name(skipped.chart_output());
  }
  if (!skipped.detail().empty()) text += ": " + skipped.detail();
  return text;
}

// A millisecond length as seconds for an error message: "120 s", "0.25 s".
std::string seconds_text(std::chrono::milliseconds length) {
  std::string text = std::format("{:.3f}", static_cast<double>(length.count()) / 1000.0);
  while (text.back() == '0') text.pop_back();
  if (text.back() == '.') text.pop_back();
  return text + " s";
}

}  // namespace

docv1::Document chart_derender_request_document(
    const docv1::Document& document, const std::vector<ChartCandidate>& candidates) {
  docv1::Document request;
  request.set_schema_name(document.schema_name());
  request.set_version(document.version());
  request.set_name(document.name());
  request.mutable_body()->set_self_ref("#/body");
  request.mutable_furniture()->set_self_ref("#/furniture");
  for (const ChartCandidate& candidate : candidates) {
    docv1::PictureItem* picture = request.add_pictures();
    *picture = document.pictures(candidate.picture_index);
    picture->set_self_ref(candidate.self_ref);
    // The pixels travel as ItemImage; the reference keeps its size only.
    picture->mutable_image()->clear_uri();
    picture->mutable_image()->clear_data();
    request.mutable_body()->add_children()->set_ref(candidate.self_ref);
  }
  return request;
}

grpc::Status enrich_leg_status(const ChartDerenderReport& report) {
  if (report.timeout_error.empty()) return grpc::Status::OK;
  return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, report.timeout_error);
}

EnrichFailure enrich_not_run(grpc::StatusCode code, size_t items, const std::string& why) {
  return {code, "document enrich: " + std::to_string(items) +
                    " item(s) not enriched as asked because " + why};
}

ChartDerenderReport derender_charts(const std::shared_ptr<grpc::Channel>& channel,
                                    const ChartDerenderOptions& options,
                                    docv1::Document* document,
                                    CollectorDeadline inbound_deadline,
                                    CollectorCancelled cancelled,
                                    std::vector<ChartCandidate> item_crops) {
  ChartDerenderReport report;
  if (!options.any_job()) return report;

  std::vector<std::string> undecodable;
  std::vector<ChartCandidate> chart_candidates;
  if (options.do_chart_extraction) {
    chart_candidates = select_chart_candidates(*document, &undecodable);
  }
  std::vector<ChartCandidate> describe_candidates;
  if (options.do_picture_description) {
    describe_candidates = picture_description_candidates(*document, options, &undecodable);
  }
  // A picture a job selected and whose inline pixels do not decode is never
  // sent, so nothing can come back for it. Said once per picture, whichever
  // jobs wanted it, and before anything can return early.
  std::set<std::string> undecodable_seen;
  for (const std::string& self_ref : undecodable) {
    if (!undecodable_seen.insert(self_ref).second) continue;
    ++report.pictures_undecodable;
    report.warnings.push_back(
        Warning(docv1::WARNING_CODE_ENRICHMENT_CROP_MISSING,
                "document enrich: the inline image of " + self_ref +
                    " does not decode (a data: URI whose payload is not base64, or is "
                    "empty); the picture was not sent for enrichment")
            .on_item(self_ref));
  }
  // Deduplicate ItemImage uploads by self_ref (a chart may also be described).
  std::vector<ChartCandidate> images;
  std::set<std::string> image_refs;
  const auto add_images = [&](const std::vector<ChartCandidate>& list) {
    for (const ChartCandidate& one : list) {
      if (image_refs.insert(one.self_ref).second) images.push_back(one);
    }
  };
  add_images(chart_candidates);
  add_images(describe_candidates);
  if (options.do_code_enrichment || options.do_formula_enrichment) add_images(item_crops);

  const bool needs_full_document =
      options.do_picture_description || options.do_code_enrichment ||
      options.do_formula_enrichment;
  report.candidates = static_cast<int>(chart_candidates.size());
  if (chart_candidates.empty() && describe_candidates.empty() &&
      !options.do_code_enrichment && !options.do_formula_enrichment) {
    return report;
  }

  const auto count_skipped = [&report](int count) {
    report.skipped += count;
    data_counters().chart_derender_skipped.fetch_add(static_cast<uint64_t>(count),
                                                     std::memory_order_relaxed);
  };
  if (channel == nullptr || !options.enabled()) {
    report.warnings.push_back("document enrich: enrich service is not configured "
                              "(GRPARSE_ENRICH_TARGET)");
    count_skipped(std::max(1, report.candidates));
    if (const auto items = enrichable_items(*document, options); !items.empty()) {
      report.failures.push_back(
          enrich_not_run(grpc::StatusCode::FAILED_PRECONDITION, items.size(),
                         "the enrich service is not configured (GRPARSE_ENRICH_TARGET)"));
    }
    record_collector_call("enrich", CollectorCallStatus::kUnavailable, 0,
                          report.warnings.size());
    return report;
  }

  const auto enrich_started = std::chrono::steady_clock::now();
  auto stub = enrichv1::EnrichService::NewStub(channel);
  grpc::ClientContext context;
  // The leg ends with the inbound call that asked for it, like every
  // collector leg, instead of running out its own cap.
  const CollectorCancelled caller_gone = cancelled;
  const CancelWatch watch(context, std::move(cancelled));
  const CollectorDeadline leg_deadline =
      capped_collector_deadline(inbound_deadline, options.timeout);
  context.set_deadline(leg_deadline);
  context.set_wait_for_ready(false);
  auto stream = stub->EnrichDocument(&context);

  enrichv1::EnrichDocumentRequest frame;
  enrichv1::EnrichOptions* request_options = frame.mutable_options();
  request_options->set_do_chart_extraction(options.do_chart_extraction);
  request_options->set_do_picture_description(options.do_picture_description);
  request_options->set_do_code_enrichment(options.do_code_enrichment);
  request_options->set_do_formula_enrichment(options.do_formula_enrichment);
  if (options.picture_description_area_threshold != 0.0) {
    request_options->set_picture_description_area_threshold(
        options.picture_description_area_threshold);
  }
  if (!options.picture_description_preset_raw.empty()) {
    request_options->set_picture_description_preset_raw(options.picture_description_preset_raw);
  }
  if (options.do_code_enrichment || options.do_formula_enrichment) {
    request_options->set_code_formula_preset(options.code_formula_preset);
    request_options->set_formula_prompt(options.formula_prompt);
    if (options.code_formula_expansion_factor.has_value()) {
      request_options->set_code_formula_expansion_factor(*options.code_formula_expansion_factor);
    }
    if (options.code_formula_stop_on_repetition.has_value()) {
      request_options->set_code_formula_stop_on_repetition(
          *options.code_formula_stop_on_repetition);
    }
  }
  const PictureDescriptionCall& call = options.picture_description_call;
  if (!call.prompt.empty()) request_options->set_picture_description_prompt(call.prompt);
  if (call.params.has_value()) {
    *request_options->mutable_picture_description_params() = *call.params;
  }
  for (const enrichv1::VlmHeader& header : call.headers) {
    *request_options->add_vlm_headers() = header;
  }
  // The endpoint the chart calls go to, for attribution: the preset's own
  // when it names one, otherwise the request's.
  std::string chart_endpoint = options.vlm_endpoint;
  int outputs_per_chart = 1;
  if (options.do_chart_extraction && options.chart_extraction.has_value()) {
    const ChartExtractionPreset& preset = *options.chart_extraction;
    enrichv1::ChartExtractionOptions* chart = request_options->mutable_chart_extraction();
    chart->set_csv(preset.chart2csv);
    chart->set_summary(preset.chart2summary);
    chart->set_code(preset.chart2code);
    chart->set_natural_language_prompts(preset.use_natural_language_prompts);
    chart->set_model(preset.model);
    chart->set_vlm_endpoint(preset.vlm_endpoint);
    if (!preset.vlm_endpoint.empty()) chart_endpoint = preset.vlm_endpoint;
    outputs_per_chart = static_cast<int>(preset.chart2csv) +
                        static_cast<int>(preset.chart2summary) +
                        static_cast<int>(preset.chart2code);
  }
  const auto item_seconds =
      std::chrono::ceil<std::chrono::seconds>(options.item_timeout).count();
  request_options->set_timeout_seconds(static_cast<uint32_t>(std::clamp<long long>(
      item_seconds, 1, std::numeric_limits<uint32_t>::max())));
  if (!options.vlm_endpoint.empty()) request_options->set_vlm_endpoint(options.vlm_endpoint);
  if (options.concurrency != 0) request_options->set_concurrency(options.concurrency);
  // The document chunk is serialized before the writer starts: the read loop
  // below folds answers into `document` while frames still go out.
  std::string document_chunk;
  if (needs_full_document) {
    // Full document so code/formula/description selectors see every item.
    // Pictures go without their pixels: each one's bytes travel once, as
    // its ItemImage frame.
    docv1::Document request_doc = *document;
    for (docv1::PictureItem& picture : *request_doc.mutable_pictures()) {
      if (picture.has_image()) {
        picture.mutable_image()->clear_uri();
        picture.mutable_image()->clear_data();
      }
    }
    document_chunk = request_doc.SerializeAsString();
  } else {
    document_chunk =
        chart_derender_request_document(*document, chart_candidates).SerializeAsString();
  }
  // The frames go out on their own thread while this one reads: enrich
  // answers as it works, and once its response channel and this client's
  // receive window are full it stops reading, so an upload that sent every
  // image before reading would stall against it until the deadline.
  std::thread writer([&stream, &frame, &images, &document_chunk] {
    bool written = stream->Write(frame);
    for (const ChartCandidate& candidate : images) {
      if (!written) break;
      frame.Clear();
      enrichv1::ItemImage* image = frame.mutable_image();
      image->set_self_ref(candidate.self_ref);
      image->set_mimetype(candidate.mimetype);
      image->set_data(candidate.bytes);
      written = stream->Write(frame);
    }
    if (written) {
      frame.Clear();
      enrichv1::DocumentChunk* chunk = frame.mutable_chunk();
      chunk->set_data(std::move(document_chunk));
      chunk->set_complete(true);
      written = stream->Write(frame);
    }
    stream->WritesDone();
  });
  // A read loop that leaves early (an exception) cancels the call so the
  // writer cannot stay blocked; Finish must not race a Write either way.
  struct WriterGuard {
    grpc::ClientContext& context;
    std::thread& writer;
    ~WriterGuard() {
      if (!writer.joinable()) return;
      context.TryCancel();
      writer.join();
    }
  } writer_guard{context, writer};

  // Chart events that folded nothing: a chart annotation that could not be
  // applied, or a skip that is a chart's.
  int chart_unfolded = 0;
  // Taken before anything is folded: the events still due for each item, so
  // a call that ends early says how many items it left undone.
  std::map<std::string, int> due = enrichable_items(*document, options);
  const auto heard = [&due](const std::string& self_ref) {
    const auto item = due.find(self_ref);
    if (item != due.end() && --item->second <= 0) due.erase(item);
  };
  LostItems lost_items;
  int internal_errors = 0;
  std::set<std::string> answered;
  // Charts that received at least one chart output.
  std::set<std::string> charts_answered;
  // What EnrichStarted said was selected, and per job the events that
  // answered one of its items: an annotation, applied or not, or a skip.
  std::optional<enrichv1::EnrichStarted> selected;
  int description_events = 0;
  int code_events = 0;
  int formula_events = 0;
  std::set<std::string> chart_refs;
  for (const ChartCandidate& candidate : chart_candidates) chart_refs.insert(candidate.self_ref);
  std::set<std::string> untagged_chart_skips;
  // An annotation that is not in the document afterwards is a result the
  // caller asked for and did not get: said on the item, with its code.
  const auto not_applied = [&report](const std::string& self_ref, std::string text) {
    ++report.annotations_not_applied;
    report.warnings.push_back(
        Warning(docv1::WARNING_CODE_ENRICHMENT_NOT_APPLIED, std::move(text)).on_item(self_ref));
  };
  // A code or formula annotation the peer wrote from the item's text alone
  // is a rewrite, not a reading of the page, and it has just replaced the
  // item's text: said on the item, with its code. The crop step names an
  // item it could not cut (code_formula_crops.h); this names every item the
  // model did rewrite blind, including the ones no crop was ever due for (a
  // source with no page render) and the ones whose crop was sent and not
  // used.
  const auto rewritten_from_text = [&report, &image_refs](
                                       const enrichv1::ItemAnnotation& annotation,
                                       const char* what) {
    if (annotation.input() != enrichv1::ANNOTATION_INPUT_TEXT_ONLY) return;
    report.warnings.push_back(
        Warning(docv1::WARNING_CODE_ENRICHMENT_CROP_MISSING,
                std::string("document enrich: the ") + what + " at " + annotation.self_ref() +
                    " was rewritten from its text alone, with no image of it" +
                    (image_refs.contains(annotation.self_ref())
                         ? "; its crop was sent and the enrich service did not use it"
                         : "; no crop of it was sent"))
            .on_item(annotation.self_ref()));
  };
  // Counts a skip under the job it belongs to. A chart output names itself;
  // a text item is code or a formula by what the document holds there; a
  // picture skip with no chart output is a description's, except on the
  // single-call chart path (no ChartExtractionOptions), whose skips carry
  // none either: there the first such skip of a chart candidate still
  // waiting for its table is the chart's.
  const auto count_skip = [&](const enrichv1::ItemSkipped& skip) {
    if (skip.chart_output() != enrichv1::CHART_OUTPUT_UNSPECIFIED) {
      ++chart_unfolded;
      return;
    }
    if (const docv1::BaseTextItem* item = text_item_for(skip.self_ref(), document)) {
      if (item->has_code()) ++code_events;
      if (item->has_formula()) ++formula_events;
      return;
    }
    // A reference that is neither is no job's item; the skip is still
    // passed on in words below.
    if (picture_for(skip.self_ref(), document) == nullptr) return;
    const bool untagged_charts =
        options.do_chart_extraction && !options.chart_extraction.has_value();
    if (untagged_charts && chart_refs.contains(skip.self_ref()) &&
        !answered.contains(skip.self_ref() + "#chart") &&
        untagged_chart_skips.insert(skip.self_ref()).second) {
      ++chart_unfolded;
      return;
    }
    ++description_events;
  };
  enrichv1::EnrichDocumentResponse event;
  while (stream->Read(&event)) {
    if (event.has_started()) {
      selected = event.started();
    } else if (event.has_complete()) {
      report.trailer_seen = true;
      report.trailer_succeeded = event.complete().succeeded();
      report.trailer_skipped = event.complete().skipped();
      report.items_failed = event.complete().failed();
    } else if (event.has_annotation()) {
      ++report.annotations_received;
      const enrichv1::ItemAnnotation& annotation = event.annotation();
      heard(annotation.self_ref());
      if (annotation.has_chart_table()) {
        if (answered.contains(annotation.self_ref() + "#chart")) {
          not_applied(annotation.self_ref(), "chart derender: " + annotation.self_ref() +
                                                 " returned a duplicate table, ignored");
        } else if (auto error = table_data_offset_error(annotation.chart_table().table())) {
          ++chart_unfolded;
          not_applied(annotation.self_ref(),
                      "chart derender: " + annotation.self_ref() +
                          " returned an invalid TableCell: " + *error);
        } else if (fold_chart_table(annotation, chart_endpoint, document)) {
          ++report.chart_tables;
          answered.insert(annotation.self_ref() + "#chart");
          charts_answered.insert(annotation.self_ref());
          data_log("chart " + annotation.self_ref() + " derendered by " + annotation.model() +
                   " (" + std::to_string(annotation.chart_table().table().num_rows()) + "x" +
                   std::to_string(annotation.chart_table().table().num_cols()) + ")");
        } else {
          ++chart_unfolded;
          not_applied(annotation.self_ref(),
                      "chart derender: " + annotation.self_ref() + " returned an empty table");
        }
      } else if (annotation.has_chart_summary()) {
        if (fold_chart_summary(annotation, chart_endpoint, document)) {
          ++report.chart_summaries;
          charts_answered.insert(annotation.self_ref());
        } else {
          ++chart_unfolded;
          not_applied(annotation.self_ref(),
                      "chart derender: " + annotation.self_ref() +
                          " summary not applied (empty, or the picture already has a "
                          "description)");
        }
      } else if (annotation.has_chart_code()) {
        if (fold_chart_code(annotation, chart_endpoint, document)) {
          ++report.chart_codes;
          charts_answered.insert(annotation.self_ref());
        } else {
          ++chart_unfolded;
          not_applied(annotation.self_ref(),
                      "chart derender: " + annotation.self_ref() +
                          " code not applied (empty, or the picture already has code)");
        }
      } else if (annotation.has_description()) {
        ++description_events;
        if (fold_picture_description(annotation, options.vlm_endpoint, document)) {
          ++report.pictures_described;
          answered.insert(annotation.self_ref() + "#desc");
        } else {
          not_applied(annotation.self_ref(),
                      "document enrich: " + annotation.self_ref() +
                          " description not applied (empty, no picture at that reference, "
                          "or the picture already has a description)");
        }
      } else if (annotation.has_code()) {
        ++code_events;
        if (fold_code_annotation(annotation, document)) {
          ++report.codes_enriched;
          rewritten_from_text(annotation, "code");
        } else {
          not_applied(annotation.self_ref(),
                      "document enrich: " + annotation.self_ref() +
                          " code not applied (empty, or no code item at that reference)");
        }
      } else if (annotation.has_formula()) {
        ++formula_events;
        if (fold_formula_annotation(annotation, document)) {
          ++report.formulas_enriched;
          rewritten_from_text(annotation, "formula");
        } else {
          not_applied(annotation.self_ref(),
                      "document enrich: " + annotation.self_ref() +
                          " formula not applied (empty, or no formula item at that "
                          "reference)");
        }
      } else {
        not_applied(annotation.self_ref(),
                    "document enrich: " + annotation.self_ref() +
                        " carries an annotation of a kind this build does not read");
      }
    } else if (event.has_skipped()) {
      ++report.skips_received;
      count_skip(event.skipped());
      heard(event.skipped().self_ref());
      lost_items.add(event.skipped());
      if (event.skipped().reason() == enrichv1::SKIP_REASON_INTERNAL_ERROR) ++internal_errors;
      report.warnings.push_back("document enrich: " + event.skipped().self_ref() +
                                " skipped (" + skip_reason_text(event.skipped()) + ")");
      if (event.skipped().reason() == enrichv1::SKIP_REASON_VLM_TIMEOUT) {
        // The request has failed: the rest of a long document is not worth
        // waiting for, least of all from a model that stopped answering.
        report.timeout_error =
            "document enrich: the VLM did not answer " + event.skipped().self_ref() +
            " within the limit on one call, " + seconds_text(options.item_timeout) + " (" +
            options.item_timeout_setting + "): " + event.skipped().detail();
        context.TryCancel();
        while (stream->Read(&event)) {
        }
        break;
      }
    }
    event.Clear();
  }
  const bool item_timed_out = !report.timeout_error.empty();
  writer.join();
  const grpc::Status status = stream->Finish();
  // After an item timeout the status is this side's own cancel, not news.
  if (!status.ok() && !item_timed_out) {
    report.warnings.push_back("document enrich: enrich service " +
                              status_code_name(status.error_code()) +
                              (status.error_message().empty() ? "" : ": " + status.error_message()));
  }
  if (!item_timed_out && status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED) {
    report.timeout_error =
        "document enrich: the whole leg did not finish, " +
        time_limit_name(inbound_deadline, leg_deadline,
                        "its " + seconds_text(options.timeout) +
                            " limit (GRPARSE_ENRICH_TIMEOUT_MS)") +
        " ran out";
  }
  report.failures = lost_items.failures();
  // Items no event was about when the call ended early. A call its caller
  // gave up on lost nothing anyone waits for, and one that ran out of time
  // fails the request.
  const bool ended_early = !status.ok() || !report.trailer_seen;
  if (ended_early && !due.empty() && report.timeout_error.empty() &&
      !(caller_gone && caller_gone())) {
    report.failures.push_back(enrich_not_run(
        status.ok() ? grpc::StatusCode::INTERNAL : status.error_code(), due.size(),
        status.ok() ? std::string("the enrich service ended its stream early")
                    : "the enrich service call failed, " +
                          status_code_name(status.error_code()) +
                          (status.error_message().empty() ? "" : ": " + status.error_message())));
  }
  report.derendered = static_cast<int>(charts_answered.size());
  data_counters().charts_derendered.fetch_add(static_cast<uint64_t>(report.derendered),
                                              std::memory_order_relaxed);
  const int unanswered = std::max(0, report.candidates - report.derendered);
  count_skipped(unanswered);
  // The reconciliation: what was selected and what the trailer claims,
  // against the events that arrived. Only a stream that ended OK is held to
  // it; a failed call has said so above.
  const auto mismatch = [&report](int count, std::string text) {
    report.warnings.push_back(
        Warning(docv1::WARNING_CODE_COLLECTOR_COUNT_MISMATCH, std::move(text))
            .times(static_cast<uint64_t>(count)));
  };
  int64_t no_event = 0;
  if (options.chart_extraction.has_value()) {
    // One event per enabled output per chart: name the outputs that never
    // came back at all (not even as a skip).
    const int delivered =
        report.chart_tables + report.chart_summaries + report.chart_codes + chart_unfolded;
    const int missing = report.candidates * outputs_per_chart - delivered;
    if (missing > 0 && status.ok() && options.do_chart_extraction) {
      no_event += missing;
      mismatch(missing, "chart derender: " + std::to_string(missing) +
                            " chart output(s) received no event before the stream ended");
    }
  } else if (unanswered > chart_unfolded && status.ok() && options.do_chart_extraction) {
    no_event += unanswered - chart_unfolded;
    mismatch(unanswered - chart_unfolded,
             "chart derender: " + std::to_string(unanswered - chart_unfolded) +
                 " chart(s) received no event before the stream ended");
  }
  if (status.ok()) {
    if (!report.trailer_seen) {
      report.warnings.push_back(
          Warning(docv1::WARNING_CODE_COLLECTOR_STREAM_INCOMPLETE,
                  "document enrich: the enrich service's stream ended without its "
                  "EnrichComplete trailer; what it had not yet answered is not enriched"));
    } else {
      const auto claimed_against = [&mismatch](uint32_t claimed, int arrived, const char* what) {
        const int64_t difference = static_cast<int64_t>(claimed) - arrived;
        if (difference == 0) return;
        mismatch(static_cast<int>(difference < 0 ? -difference : difference),
                 "document enrich: the enrich service's trailer counts " +
                     std::to_string(claimed) + " " + what + "(s), " + std::to_string(arrived) +
                     " arrived");
      };
      claimed_against(report.trailer_succeeded, report.annotations_received, "annotation");
      // An item that failed outside the VLM call is counted in `failed`
      // and not in `skipped`, and the peer may still name it in a skip
      // event (grpc-enrich does; an older one sent no event for it). So the
      // skip events agree with the trailer when they number its skips, or
      // its skips and its failures; anything else is a mismatch.
      const int64_t skips = report.skips_received;
      const int64_t without_failures = report.trailer_skipped;
      const int64_t with_failures = without_failures + report.items_failed;
      if (skips != without_failures && skips != with_failures) {
        const int64_t off = std::min(std::abs(skips - without_failures),
                                     std::abs(skips - with_failures));
        mismatch(static_cast<int>(off),
                 "document enrich: the enrich service's trailer counts " +
                     std::to_string(report.trailer_skipped) + " skip(s)" +
                     (report.items_failed > 0
                          ? " and " + std::to_string(report.items_failed) + " failed item(s)"
                          : std::string()) +
                     ", " + std::to_string(report.skips_received) + " skip event(s) arrived");
      }
      if (report.items_failed > 0) {
        mismatch(static_cast<int>(report.items_failed),
                 "document enrich: the enrich service reports " +
                     std::to_string(report.items_failed) +
                     " item(s) failed outside the VLM call; they are not enriched");
      }
    }
    if (selected.has_value() && selected->unmatched_images() > 0) {
      // Crops whose self_ref named nothing in the peer's reading of the
      // document: the two sides disagree about the document, and the items
      // those crops were for were read without them or skipped.
      mismatch(static_cast<int>(selected->unmatched_images()),
               "document enrich: " + std::to_string(selected->unmatched_images()) +
                   " image crop(s) sent to the enrich service matched no picture, code or "
                   "formula item of the document it read; their items were enriched "
                   "without an image or skipped");
    }
    if (selected.has_value()) {
      // Charts are reconciled above, against the candidates this side sent.
      const auto unanswered_of = [&](uint32_t chosen, int events, const char* what) {
        const int64_t missing = static_cast<int64_t>(chosen) - events;
        if (missing <= 0) return;
        no_event += missing;
        mismatch(static_cast<int>(missing),
                 "document enrich: " + std::to_string(missing) + " " + what +
                     "(s) the enrich service selected received no event before the stream "
                     "ended");
      };
      unanswered_of(selected->picture_descriptions(), description_events, "picture description");
      unanswered_of(selected->code_enrichments(), code_events, "code item");
      unanswered_of(selected->formula_enrichments(), formula_events, "formula item");
    }
    // What a finished stream never answered: items without an event, or the
    // ones the peer counts as failed and did not name. The second are among
    // the first when the peer said what it selected, so the larger is told.
    const int64_t unnamed = static_cast<int64_t>(report.items_failed) - internal_errors;
    if (const int64_t lost = std::max(no_event, unnamed); report.trailer_seen && lost > 0) {
      report.failures.push_back(enrich_not_run(grpc::StatusCode::INTERNAL,
                                               static_cast<size_t>(lost),
                                               "the enrich service gave no answer for them"));
    }
  }
  const auto enrich_elapsed_ns = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - enrich_started)
          .count());
  record_collector_call("enrich",
                        collector_call_status_for(status.ok(), status.error_code()),
                        enrich_elapsed_ns, report.warnings.size());
  return report;
}

}  // namespace grparse
