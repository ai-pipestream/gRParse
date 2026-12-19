#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

#include <grpcpp/support/status_code_enum.h>

#include "ai/pipestream/enrich/v1/enrich_service.pb.h"

namespace grparse {

// Enrichment that was asked for and did not happen. It is a failure of the
// conversion beside the leg's warnings: the rest of the document is
// delivered, as PARTIAL_SUCCESS, never as a plain success.
struct EnrichFailure {
  grpc::StatusCode code = grpc::StatusCode::UNKNOWN;
  std::string error;
};

// What a skip means for the conversion that asked for the item.
enum class SkipMeaning {
  // Nothing was lost: the item has no image to read, is below the caller's
  // threshold, or the model answered and its answer holds nothing to use.
  // A warning.
  kNothingLost,
  // The work was asked for and not done. The conversion is partial.
  kLost,
  // A model call ran out of time, which fails the request (enrich_leg_status).
  kTimedOut,
};

// Every SkipReason has its case. A reason newer than the vendored contract
// is kLost: work that did not happen for a reason unknown here is not a
// success.
SkipMeaning skip_meaning(const ai::pipestream::enrich::v1::ItemSkipped& skipped);

// Collects the skips that lost work and states each reason once, with how
// many items it cost and the peer's words on the first.
class LostItems {
 public:
  void add(const ai::pipestream::enrich::v1::ItemSkipped& skipped);
  std::vector<EnrichFailure> failures() const;

 private:
  struct Reason {
    std::set<std::string> items;
    std::string first;
  };
  std::map<int, Reason> reasons_;
};

}  // namespace grparse
