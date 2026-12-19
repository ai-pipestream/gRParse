#include "grparse/enrich_failures.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace grparse {

namespace enrichv1 = ai::pipestream::enrich::v1;

namespace {

// grpc-enrich files a reply it could read and not use under
// SKIP_REASON_VLM_ERROR, the reason of an endpoint that failed. Only the
// detail tells them apart: these begin the ones about the model's own words
// (no text, no table, no code block). Anything else is a failed call, so
// words this list does not know make a conversion partial, never successful.
bool model_answered(std::string_view detail) {
  constexpr std::array<std::string_view, 3> kAnswers = {
      "model returned ", "chart model returned ", "chart model reply "};
  return std::ranges::any_of(
      kAnswers, [detail](std::string_view start) { return detail.starts_with(start); });
}

struct Cause {
  grpc::StatusCode code;
  std::string text;
};

Cause cause_of(int reason) {
  switch (reason) {
    case enrichv1::SKIP_REASON_VLM_ERROR:
      return {grpc::StatusCode::UNAVAILABLE, "the model server failed"};
    case enrichv1::SKIP_REASON_ENDPOINT_REFUSED:
      return {grpc::StatusCode::FAILED_PRECONDITION,
              "the enrich service refused the model endpoint"};
    case enrichv1::SKIP_REASON_OUTPUT_TRUNCATED:
      return {grpc::StatusCode::RESOURCE_EXHAUSTED,
              "the model stopped at its output token limit"};
    case enrichv1::SKIP_REASON_INTERNAL_ERROR:
      return {grpc::StatusCode::INTERNAL, "the enrich service failed"};
    default:
      return {grpc::StatusCode::UNKNOWN,
              "of a skip reason this build does not know (" + std::to_string(reason) + ")"};
  }
}

}  // namespace

SkipMeaning skip_meaning(const enrichv1::ItemSkipped& skipped) {
  switch (skipped.reason()) {
    case enrichv1::SKIP_REASON_NO_IMAGE:
    case enrichv1::SKIP_REASON_UNFETCHABLE_URI:
    case enrichv1::SKIP_REASON_BELOW_AREA_THRESHOLD:
      return SkipMeaning::kNothingLost;
    case enrichv1::SKIP_REASON_VLM_ERROR:
      return model_answered(skipped.detail()) ? SkipMeaning::kNothingLost : SkipMeaning::kLost;
    case enrichv1::SKIP_REASON_VLM_TIMEOUT:
      return SkipMeaning::kTimedOut;
    case enrichv1::SKIP_REASON_ENDPOINT_REFUSED:
    case enrichv1::SKIP_REASON_OUTPUT_TRUNCATED:
    case enrichv1::SKIP_REASON_INTERNAL_ERROR:
    case enrichv1::SKIP_REASON_UNSPECIFIED:
    default:
      return SkipMeaning::kLost;
  }
}

void LostItems::add(const enrichv1::ItemSkipped& skipped) {
  if (skip_meaning(skipped) != SkipMeaning::kLost) return;
  Reason& reason = reasons_[static_cast<int>(skipped.reason())];
  if (reason.items.empty()) {
    reason.first = skipped.self_ref();
    if (!skipped.detail().empty()) reason.first += ": " + skipped.detail();
  }
  reason.items.insert(skipped.self_ref());
}

std::vector<EnrichFailure> LostItems::failures() const {
  std::vector<EnrichFailure> failures;
  for (const auto& [number, reason] : reasons_) {
    const Cause cause = cause_of(number);
    failures.push_back({cause.code, "document enrich: " + std::to_string(reason.items.size()) +
                                        " item(s) not enriched as asked because " + cause.text +
                                        "; the first was " + reason.first});
  }
  return failures;
}

}  // namespace grparse
