#include "post_merge.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "grparse/chart_derender.h"
#include "grparse/code_formula_crops.h"
#include "grparse/prometheus_metrics.h"
#include "../source_parse.h"

namespace pipestream = ai::pipestream;

namespace grparse {

grpc::Status derender_charts_if_configured(const std::shared_ptr<CollectorEndpoints>& collectors,
                                   const ParseCall& call,
                                   CollectorDeadline inbound_deadline,
                                   const ParseInputs& inputs, CoordinatorResult* result) {
  if (call.cancelled()) return grpc::Status::OK;
  const bool configured = collectors != nullptr && collectors->has_derender();
  ChartDerenderOptions enrich;
  if (configured) {
    enrich = collectors->derender();
  } else {
    // The deployment's default asks for nothing of a service it has not got.
    enrich.do_chart_extraction = false;
  }
  // The request decides when it says; unset takes the server's default
  // (GRPARSE_CHART_EXTRACTION, on unless the deployment turned it off).
  if (inputs.do_chart_extraction.has_value()) {
    enrich.do_chart_extraction = *inputs.do_chart_extraction;
  }
  enrich.do_picture_description = inputs.do_picture_description;
  enrich.do_code_enrichment = inputs.do_code_enrichment;
  enrich.do_formula_enrichment = inputs.do_formula_enrichment;
  enrich.picture_description_area_threshold = inputs.picture_description_area_threshold;
  enrich.picture_description_preset_raw = inputs.picture_description_preset;
  enrich.code_formula_preset = enrich_code_formula_preset(inputs.code_formula_preset);
  enrich.code_formula_expansion_factor = inputs.code_formula_expansion_factor;
  enrich.code_formula_stop_on_repetition = inputs.code_formula_stop_on_repetition;
  enrich.chart_extraction = inputs.chart_extraction;
  enrich.picture_description_call = inputs.picture_description_call;
  if (!inputs.picture_description_vlm_endpoint.empty()) {
    enrich.vlm_endpoint = inputs.picture_description_vlm_endpoint;
  }
  if (inputs.enrich_concurrency.has_value()) {
    enrich.concurrency = *inputs.enrich_concurrency;
  }
  if (inputs.enrich_timeout.has_value()) {
    // Docling's timeout is one API call's, so it is the item limit here.
    enrich.item_timeout = *inputs.enrich_timeout;
    enrich.item_timeout_setting = "picture_description_api.timeout";
  }
  enrich.picture_description_allow = inputs.picture_description_allow;
  enrich.picture_description_deny = inputs.picture_description_deny;
  enrich.picture_description_min_confidence = inputs.picture_description_min_confidence;
  if (!enrich.any_job()) return grpc::Status::OK;
  const auto keep = [result](const ChartDerenderReport& report) {
    for (const Warning& warning : report.warnings) {
      result->warnings.emplace_back(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, warning);
    }
    for (const EnrichFailure& failure : report.failures) {
      result->failures.push_back(
          {pipestream::parse::v1::COLLECTOR_GRPARSE_CV, failure.error, failure.code});
    }
    return enrich_leg_status(report);
  };
  if (!configured) {
    if (enrichable_items(result->document, enrich).empty()) return grpc::Status::OK;
    return keep(derender_charts(nullptr, enrich, &result->document, inbound_deadline));
  }
  CodeFormulaCrops item_crops = enrich_item_crops(
      enrich, inputs.bytes, result->document,
      [call, inbound_deadline] {
        return call.cancelled() || std::chrono::system_clock::now() >= inbound_deadline;
      },
      inbound_deadline);
  // An item that goes to enrichment without its crop is read from its text
  // alone; the caller is told which, so two runs can be compared.
  for (Warning& missing : item_crops.warnings) {
    result->warnings.emplace_back(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, std::move(missing));
  }
  return keep(derender_charts(collectors->enrich_channel(), enrich, &result->document,
                              inbound_deadline, [call] { return call.cancelled(); },
                              std::move(item_crops.crops)));
}

void add_form_widget_warnings(std::vector<Warning> warnings, CoordinatorResult* result) {
  for (Warning& warning : warnings) {
    const bool already_said = std::ranges::any_of(result->warnings, [&warning](const auto& entry) {
      return entry.first == pipestream::parse::v1::COLLECTOR_GRPARSE_CV &&
             entry.second == warning;
    });
    if (already_said) continue;
    result->warnings.emplace_back(pipestream::parse::v1::COLLECTOR_GRPARSE_CV,
                                  std::move(warning));
    record_collector_warnings(pipestream::parse::v1::COLLECTOR_GRPARSE_CV, 1);
  }
}

void stamp_collector_warnings(CoordinatorResult* result) {
  report_time_limits(result);
  for (const auto& [collector, warning] : result->warnings) {
    stamp_warning(warning, collector_name(collector), result->document.add_warnings());
  }
}

}  // namespace grparse
