#pragma once

// The steps of a unary parse that run on the merged document.

#include <memory>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "grparse/collector_coordinator.h"
#include "grparse/warning.h"
#include "../source_parse.h"
#include "parse_inputs.h"

namespace grparse {

// The chart derender leg runs on the finished document, after the merge and
// the repair pass, so it sees every raster chart the CV path classified and
// none of the office charts (those carry their typed table already).
// Bounded: running out of time is the returned status (DEADLINE_EXCEEDED) and
// fails the request. Any other way to lose work that was asked for is a
// failure of the result beside its warnings, so the conversion is partial;
// that includes a request that asks for enrichment by name where no enrich
// service is configured.
grpc::Status derender_charts_if_configured(const std::shared_ptr<CollectorEndpoints>& collectors,
                                           const ParseCall& call,
                                           CollectorDeadline inbound_deadline,
                                           const ParseInputs& inputs, CoordinatorResult* result);

// The AcroForm step's warnings join the parse under the CV collector, the
// part of gRParse that reads a PDF through its backend. A backend repeats
// what it has to say about a page on every call that touches the page, so
// a warning the CV leg already raised in the same words is not said twice.
void add_form_widget_warnings(std::vector<Warning> warnings, CoordinatorResult* result);

// Collector warnings are not failures; they stay on the document, each
// under the collector that raised it, so nothing the collectors reported is
// dropped. The exception is work a time limit cut short, which is an error
// beside its warning.
void stamp_collector_warnings(CoordinatorResult* result);

}  // namespace grparse
