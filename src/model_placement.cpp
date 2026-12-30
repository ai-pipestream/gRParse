// The placement ledger: which model was built for which runtime on which
// device, how many instances of it are alive, and how many calls each model
// has run.  The startup log, grparse_ort_sessions and
// grparse_model_runs_total read it.

#include "model_placement.h"

#include <format>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace grparse {
namespace {

// An entry and the id its handles name it by.  Ids are never reused, so a
// handle that outlives reset_ort_placements finds no entry and does nothing.
struct Entry {
  uint64_t id = 0;
  OrtPlacement placement;
};

std::mutex placement_mutex;
std::vector<Entry> entries;
uint64_t next_entry_id = 1;

struct RunCounter {
  std::string model;
  std::atomic<uint64_t> runs{0};
};

std::mutex run_counter_mutex;
// unique_ptr elements: a counter's address outlives every later insertion.
std::vector<std::unique_ptr<RunCounter>> run_counters;

bool same_key(const OrtPlacement& left, const OrtPlacement& right) {
  return left.model == right.model && left.requested == right.requested &&
         left.actual == right.actual && left.device == right.device &&
         left.identity.name == right.identity.name && left.identity.pci == right.identity.pci &&
         left.pin_reason == right.pin_reason;
}

void release_entry(uint64_t id) {
  std::lock_guard<std::mutex> lock(placement_mutex);
  for (Entry& entry : entries) {
    if (entry.id != id) continue;
    if (entry.placement.sessions > 0) --entry.placement.sessions;
    return;
  }
}

}  // namespace

std::string device_label(OrtEp ep, const OrtEpSelection& selection) {
  switch (ep) {
    case OrtEp::kCuda:
    case OrtEp::kTensorRt: return std::to_string(selection.cuda_device);
    case OrtEp::kOpenVino:
    case OrtEp::kLevelZero: return selection.openvino_device;
    case OrtEp::kTurboEmbed:  // a remote server's device, never this selection's
    case OrtEp::kCpu: break;
  }
  return {};
}

PlacementHandle& PlacementHandle::operator=(PlacementHandle&& other) noexcept {
  if (this != &other) {
    if (entry_ != 0) release_entry(entry_);
    entry_ = std::exchange(other.entry_, 0);
  }
  return *this;
}

PlacementHandle::~PlacementHandle() {
  if (entry_ != 0) release_entry(entry_);
}

PlacementHandle record_placement(std::string_view what, OrtEp actual, std::string_view pin_reason,
                                 const DeviceIdentity& identity) {
  const OrtEpSelection selection = ort_ep_selection();
  OrtPlacement placement{
      .model = std::string(what),
      .requested = selection.ep,
      .actual = actual,
      .device = device_label(actual, selection),
      .identity = identity,
      .pin_reason = std::string(pin_reason),
  };
  std::lock_guard<std::mutex> lock(placement_mutex);
  for (Entry& entry : entries) {
    if (!same_key(entry.placement, placement)) continue;
    ++entry.placement.sessions;
    return PlacementHandle(entry.id);
  }
  placement.sessions = 1;
  const uint64_t id = next_entry_id++;
  entries.push_back(Entry{id, std::move(placement)});
  return PlacementHandle(id);
}

PlacementHandle record_native_placement(std::string_view what, const DeviceIdentity& identity) {
  const OrtEp selected = ort_ep_selection().ep;
  return record_placement(what, selected == OrtEp::kCuda ? OrtEp::kTensorRt : selected, {},
                          identity);
}

PlacementHandle record_level_zero_placement(std::string_view what,
                                            const DeviceIdentity& identity) {
  return record_placement(what, OrtEp::kLevelZero, {}, identity);
}

void record_embedding_placement(OrtEp backend, std::string device, DeviceIdentity identity) {
  // The embedding engine is chosen by its own backend setting, not the image
  // models' selection, so it is requested and run on the same backend.
  std::lock_guard<std::mutex> lock(placement_mutex);
  for (Entry& entry : entries) {
    const OrtPlacement& existing = entry.placement;
    if (existing.model == "embeddings" && existing.actual == backend && existing.device == device) {
      ++entry.placement.sessions;
      return;
    }
  }
  OrtPlacement placement{.model = "embeddings", .requested = backend, .actual = backend,
                         .device = std::move(device), .identity = std::move(identity),
                         .pin_reason = {},
                         .sessions = 1};
  entries.push_back(Entry{next_entry_id++, std::move(placement)});
}

std::vector<OrtPlacement> ort_placements() {
  std::lock_guard<std::mutex> lock(placement_mutex);
  std::vector<OrtPlacement> placements;
  placements.reserve(entries.size());
  for (const Entry& entry : entries) placements.push_back(entry.placement);
  return placements;
}

void reset_ort_placements() {
  std::lock_guard<std::mutex> lock(placement_mutex);
  entries.clear();
}

std::atomic<uint64_t>& model_run_counter(std::string_view model) {
  std::lock_guard<std::mutex> lock(run_counter_mutex);
  for (const auto& counter : run_counters) {
    if (counter->model == model) return counter->runs;
  }
  run_counters.push_back(std::make_unique<RunCounter>());
  run_counters.back()->model = std::string(model);
  return run_counters.back()->runs;
}

std::vector<std::pair<std::string, uint64_t>> model_runs() {
  std::lock_guard<std::mutex> lock(run_counter_mutex);
  std::vector<std::pair<std::string, uint64_t>> runs;
  runs.reserve(run_counters.size());
  for (const auto& counter : run_counters) runs.emplace_back(counter->model, counter->runs.load());
  return runs;
}

std::string describe_placement(const OrtPlacement& placement) {
  std::string device = placement.device;
  if (placement.actual == OrtEp::kTurboEmbed) {
    // Another process's device: the server reports its name and no address.
    if (!placement.identity.name.empty()) {
      device += std::format("{}{}", device.empty() ? "" : ": ", placement.identity.name);
    }
  } else if (!placement.identity.name.empty() || !placement.identity.pci.empty()) {
    device += std::format("{}{} at PCI {}", device.empty() ? "" : ": ", placement.identity.name,
                          placement.identity.pci.empty() ? "unknown" : placement.identity.pci);
  }
  const std::string pin = placement.pin_reason.empty()
                              ? ""
                              : std::format(", pinned to CPU under {}: {}",
                                            ort_ep_name(placement.requested), placement.pin_reason);
  return std::format("{}{}, {} session{}{}", ort_ep_name(placement.actual),
                     device.empty() ? "" : " (" + device + ")", placement.sessions,
                     placement.sessions == 1 ? "" : "s", pin);
}

}  // namespace grparse
