// The placement ledger (src/model_placement.cpp) as Prometheus text:
// grparse_ort_sessions and grparse_model_runs_total.

#include <sstream>
#include <string>
#include <string_view>

#include "grparse/prometheus_metrics.h"
#include "grparse_session_ep.h"

namespace grparse {
namespace {

// Prometheus label values escape backslash, double quote and newline.
std::string label_value(std::string_view raw) {
  std::string escaped;
  escaped.reserve(raw.size());
  for (const char letter : raw) {
    if (letter == '\\' || letter == '"') escaped += '\\';
    if (letter == '\n') {
      escaped += "\\n";
      continue;
    }
    escaped += letter;
  }
  return escaped;
}

}  // namespace

std::string render_ort_session_placements(const std::vector<OrtPlacement>& placements) {
  std::ostringstream out;
  out << "# HELP grparse_ort_sessions Model sessions by model and the backend they run on; "
         "requested differs from actual for a model pinned to CPU in code (pin says why) and "
         "for a model a native runtime runs (actual TensorRT or LevelZero, not an ONNX Runtime "
         "session). device is the device the configuration named; name and pci are the device "
         "the runtime reports the model was built on, empty for ONNX Runtime sessions. actual "
         "TurboEmbed is the embedding model served by a turboembed server: device and name are "
         "that server's.\n"
         "# TYPE grparse_ort_sessions gauge\n";
  for (const OrtPlacement& placement : placements) {
    out << "grparse_ort_sessions{model=\"" << label_value(placement.model) << "\",requested=\""
        << ort_ep_name(placement.requested) << "\",actual=\"" << ort_ep_name(placement.actual)
        << "\",device=\"" << label_value(placement.device) << "\",name=\""
        << label_value(placement.identity.name) << "\",pci=\""
        << label_value(placement.identity.pci) << "\",pin=\""
        << label_value(placement.pin_reason) << "\"} " << placement.sessions << '\n';
  }
  return out.str();
}

std::string render_model_runs(const std::vector<std::pair<std::string, uint64_t>>& runs) {
  std::ostringstream out;
  out << "# HELP grparse_model_runs_total Calls each model has run, by the model names of "
         "grparse_ort_sessions; a batch is one call.\n"
         "# TYPE grparse_model_runs_total counter\n";
  for (const auto& [model, count] : runs) {
    out << "grparse_model_runs_total{model=\"" << label_value(model) << "\"} " << count << '\n';
  }
  return out.str();
}

}  // namespace grparse
