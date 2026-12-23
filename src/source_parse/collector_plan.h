#pragma once

#include <vector>

#include <google/protobuf/repeated_field.h>

#include "ai/pipestream/parse/v1/parse.pb.h"
#include "grparse/collector_coordinator.h"
#include "cv_collector.h"
#include "parse_inputs.h"

namespace grparse {

// The collectors one request runs, and whether the pdf collector owns the
// plan whole, which is what turns classification routing on.
struct RoutedPlan {
  std::vector<ai::pipestream::parse::v1::Collector> ids;
  bool pdf_routing = false;
  // True when the routed (not explicitly selected) plan fanned out to the
  // secondary office collector; the leg append_office_fanout adds is always
  // calamine, never the routed primary itself.
  bool office_fanout = false;
};

// The default PDF route becomes the pdf inspector when one is configured:
// its classification decides between the collector's own fast-path Document
// and a CV run restricted to the pages needing OCR. Unconfigured, PDF stays
// on the CV path exactly as before.
RoutedPlan route_plan(const google::protobuf::RepeatedField<int>& requested, bool pdf,
                      const ParseInputs& inputs);

// One planned leg per collector, in plan order: the CV path, an in-process
// fold, the classification-routed pdf leg, or a dialed collector.
std::vector<PlannedCollector> build_plan(
    const std::vector<ai::pipestream::parse::v1::Collector>& plan_ids, bool pdf_routing,
    bool office_fanout, const ParseInputs& inputs, const CvCollector& run_cv);

}  // namespace grparse
