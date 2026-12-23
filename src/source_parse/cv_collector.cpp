#include "cv_collector.h"

#include <chrono>
#include <condition_variable>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/repeated_ptr_field.h>
#include <grpcpp/grpcpp.h>

#include "grparse/confidence.h"
#include "grparse/document_assembly.h"
#include "grparse/heading_hierarchy.h"
#include "../model_pass_report.h"
#include "../parse_support.h"
#include "../source_parse.h"
#include "../targets/sha256.h"

namespace pipestream = ai::pipestream;

namespace grparse {
namespace {

// The scheduler's own state while a submission runs: the pages as they
// land, the failure that ended it, and whether it has ended at all.
struct Run {
  std::mutex mutex;
  std::condition_variable changed;
  std::map<int, std::shared_ptr<const OcrPage>> pages;
  std::exception_ptr failure;
  int total_pages = 0;
  bool finished = false;
};

}  // namespace

CollectorOutcome CvCollector::operator()(const PageScheduler::OcrTuning& tuning) const {
  try {
    PageSet pages;
    // A PDF's source addresses its backend by the document's SHA-256,
    // computed here once per request (the routing leg can run the
    // collector twice) and handed through the tuning, so no source hashes
    // the upload itself.
    PageScheduler::OcrTuning hashed = tuning;
    if (pdf_ && hashed.sha256_hex.empty() && bytes_ != nullptr) {
      std::lock_guard<std::mutex> lock(sha256_->mutex);
      if (sha256_->hex.empty()) sha256_->hex = targets::sha256_hex(*bytes_);
      hashed.sha256_hex = sha256_->hex;
    }
    if (std::optional<CollectorOutcome> failure = collect_pages(hashed, &pages)) {
      return std::move(*failure);
    }
    return assemble(pages, hashed);
  } catch (...) {
    return outcome_from_exception(std::current_exception());
  }
}

std::string CvCollector::computed_sha256() const {
  std::lock_guard<std::mutex> lock(sha256_->mutex);
  return sha256_->hex;
}

// Submits the document and waits for the scheduler to finish with it,
// cancelling the ticket as soon as the call goes away or the parse's
// deadline (document_timeout, or the call's own) passes. Returns the
// outcome that ended the run, or nothing when every page arrived.
std::optional<CollectorOutcome> CvCollector::collect_pages(const PageScheduler::OcrTuning& tuning,
                                                           PageSet* collected) const {
  Run state;
  const ParseCall call = call_;
  const auto ticket = scheduler_.submit(
      bytes_, pdf_, tuning,
      PageScheduler::Callbacks{
          [&state](int total_pages) {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.total_pages = total_pages;
            state.changed.notify_all();
          },
          [&state, call](int page_number, std::shared_ptr<const OcrPage> page) {
            if (call.cancelled()) return PageScheduler::DeliveryResult::kCancelled;
            std::lock_guard<std::mutex> lock(state.mutex);
            state.pages.emplace(page_number, std::move(page));
            return PageScheduler::DeliveryResult::kAcceptedAndRelease;
          },
          [&state](std::exception_ptr failure) {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.failure = std::move(failure);
            state.finished = true;
            state.changed.notify_all();
          }});

  std::unique_lock<std::mutex> lock(state.mutex);
  bool expired = false;
  while (!state.finished) {
    state.changed.wait_for(lock, std::chrono::milliseconds(25));
    if (!expired && std::chrono::system_clock::now() >= deadline_) expired = true;
    if (call_.cancelled() || expired) ticket.cancel();
  }
  if (call_.cancelled()) return cancelled_outcome();
  if (expired) {
    CollectorOutcome outcome;
    outcome.error = "document deadline exceeded before every page was read";
    outcome.code = grpc::StatusCode::DEADLINE_EXCEEDED;
    return outcome;
  }
  const grpc::Status scheduler_status = status_from_exception(state.failure);
  if (!scheduler_status.ok()) {
    CollectorOutcome outcome;
    outcome.error = scheduler_status.error_message();
    outcome.code = scheduler_status.error_code();
    return outcome;
  }
  if (state.total_pages <= 0 || state.pages.size() != static_cast<size_t>(state.total_pages)) {
    CollectorOutcome outcome;
    outcome.error = "scheduler completed before every page was available";
    return outcome;
  }
  collected->pages = std::move(state.pages);
  collected->total_pages = state.total_pages;
  return std::nullopt;
}

// Folds the collected pages into one document fragment and keeps the
// offset rows its text stream produced. `tuning` is the one the pages ran
// under: its request switches decide which missing pass the document is
// told about.
CollectorOutcome CvCollector::assemble(const PageSet& collected,
                                       const PageScheduler::OcrTuning& tuning) const {
  CollectorOutcome outcome;
  std::string plain_text;
  AssemblyCursor assembly_cursor;
  google::protobuf::RepeatedPtrField<pipestream::parse::v1::TextOffset> offsets;
  std::vector<const OcrPage*> assembled_pages;
  assembled_pages.reserve(collected.pages.size());
  PassDemand pass_demand;
  for (const auto& [page_number, page] : collected.pages) {
    append_page_to_document(*page, page_number, &assembly_cursor,
                            &outcome.document, &plain_text, &offsets,
                            &outcome.warnings);
    assembled_pages.push_back(page.get());
    pass_demand.note(*page);
  }
  // A pass this deployment runs without is said once for the document,
  // after every page is in, never page by page.
  for (Warning& warning :
       disabled_pass_warnings(scheduler_.model_passes(), tuning, pass_demand)) {
    outcome.warnings.push_back(std::move(warning));
  }
  // A PDF read through several backends claims its vote: one aggregate
  // "protomolt" claim for the document, no-op when nothing voted.
  append_consensus_claim(assembled_pages, &outcome.document);
  // Heading depth clusters over the whole document's heights, so it can
  // only run after every page is in.
  assign_section_header_levels(&outcome.document, heading_options_);
  // A list is one structure: consecutive list items join a LIST group.
  group_list_items(&outcome.document);
  std::vector<PageConfidence> page_scores;
  page_scores.reserve(collected.pages.size());
  for (const auto& [page_number, page] : collected.pages) {
    page_scores.push_back(page_confidence(*page, page_number));
  }
  *confidence_ = document_confidence(page_scores);
  *offsets_ = std::move(offsets);
  outcome.success = true;
  return outcome;
}

}  // namespace grparse
