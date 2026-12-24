#include "grparse/host_memory_gate.h"

#include <malloc.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <format>
#include <fstream>
#include <print>
#include <string>
#include <thread>

namespace grparse {
namespace {

using SteadyClock = std::chrono::steady_clock;

constexpr uint64_t kMib = 1024 * 1024;
// A trim that brought less than this is not logged.
constexpr uint64_t kWorthSaying = 64 * kMib;

int64_t milliseconds_since(SteadyClock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - start).count();
}

// The number after `key` in a file of "key number" lines.
std::optional<uint64_t> keyed_number(const std::filesystem::path& file, std::string_view key) {
  std::ifstream in(file);
  for (std::string line; std::getline(in, line);) {
    if (!line.starts_with(key)) continue;
    try {
      return std::stoull(line.substr(key.size()));
    } catch (const std::exception&) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

std::optional<uint64_t> number_in(const std::filesystem::path& file) {
  std::ifstream in(file);
  uint64_t value = 0;
  if (in >> value) return value;
  return std::nullopt;  // absent, or "max": no limit
}

}  // namespace

std::optional<uint64_t> available_host_memory(const std::filesystem::path& meminfo,
                                              const std::filesystem::path& cgroup) {
  const std::optional<uint64_t> host_kib = keyed_number(meminfo, "MemAvailable:");
  if (!host_kib.has_value()) return std::nullopt;
  const uint64_t host = *host_kib * 1024;
  const std::optional<uint64_t> limit = number_in(cgroup / "memory.max");
  const std::optional<uint64_t> current = number_in(cgroup / "memory.current");
  if (!limit.has_value() || !current.has_value()) return host;
  const uint64_t file_pages = keyed_number(cgroup / "memory.stat", "inactive_file ").value_or(0) +
                              keyed_number(cgroup / "memory.stat", "active_file ").value_or(0);
  const uint64_t used = *current - std::min(*current, file_pages);
  return std::min(host, *limit - std::min(*limit, used));
}

std::optional<uint64_t> total_host_memory(const std::filesystem::path& meminfo,
                                          const std::filesystem::path& cgroup) {
  const std::optional<uint64_t> host_kib = keyed_number(meminfo, "MemTotal:");
  if (!host_kib.has_value()) return std::nullopt;
  return std::min(*host_kib * 1024, number_in(cgroup / "memory.max").value_or(UINT64_MAX));
}

HostMemoryGate::HostMemoryGate(HostMemoryOptions options, Probe available, Probe total)
    : options_(options), available_(std::move(available)), total_(std::move(total)) {}

HostMemoryGate::Need HostMemoryGate::need_of(uint64_t pixels, RasterOrigin origin) const {
  const bool pdf = origin == RasterOrigin::kPdf;
  const uint64_t each = pdf ? options_.pdf_bytes_per_pixel : options_.image_bytes_per_pixel;
  const uint64_t by_size = each != 0 && pixels > UINT64_MAX / each ? UINT64_MAX : pixels * each;
  if (by_size <= options_.page_bytes) {
    return {options_.page_bytes,
            std::format("{} MiB needed (GRPARSE_PAGE_MEMORY_MIB)", options_.page_bytes / kMib)};
  }
  return {by_size, std::format("{} MiB needed for {} megapixels ({})", by_size / kMib, pixels / 1000000,
                               pdf ? "GRPARSE_PDF_PAGE_BYTES_PER_PIXEL" : "GRPARSE_IMAGE_PAGE_BYTES_PER_PIXEL")};
}

void HostMemoryGate::refuse_oversized(const Need& need) {
  const std::optional<uint64_t> total = total_();
  if (!total.has_value() || need.bytes <= *total) return;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++counts_.exhausted;
  }
  throw HostMemoryExhausted(
      std::format("no host memory for a page: {} MiB in all, {}", *total / kMib, need.text));
}

// A host that does not say what it has is not held back.
bool HostMemoryGate::enough_for(uint64_t need, std::optional<uint64_t>* available) const {
  const auto enough = [&] {
    return !available->has_value() ||
           (**available >= need && **available - need >= under_way_bytes_);
  };
  *available = available_();
  if (enough()) return true;
  // Pages that finished may have left memory in this process's heaps.
  malloc_trim(0);
  *available = available_();
  return enough();
}

std::optional<HostMemoryGate::Hold> HostMemoryGate::admit(const std::function<bool()>& cancelled,
                                                          uint64_t pixels, RasterOrigin origin) {
  if (options_.page_bytes == 0) return Hold{};
  const Need need = need_of(pixels, origin);
  refuse_oversized(need);
  const auto arrived = Clock::now();
  bool waited = false;
  std::unique_lock<std::mutex> lock(mutex_);
  struct Place {
    std::list<uint64_t>& line;
    std::condition_variable& changed;
    std::list<uint64_t>::iterator at;
    ~Place() {
      line.erase(at);
      changed.notify_all();
    }
  } place{line_, changed_, line_.insert(line_.end(), next_ticket_++)};
  for (;;) {
    if (closed_ || cancelled()) return std::nullopt;
    std::optional<uint64_t> available;
    if (place.at == line_.begin()) {
      if (enough_for(need.bytes, &available)) {
        ++under_way_;
        under_way_bytes_ += need.bytes;
        if (waited) {
          ++counts_.waits;
          std::println(stderr, "gRParse: a page waited {} ms for host memory", milliseconds_since(arrived));
        }
        return Hold(this, need.bytes);
      }
      // Pages under way end and give memory back; only a shortage that
      // outlasts them counts towards the wait.
      const auto alone_since = std::max(arrived, idle_since_);
      if (under_way_ == 0 && Clock::now() - alone_since >= options_.wait) {
        ++counts_.exhausted;
        throw HostMemoryExhausted(std::format("no host memory for a page after waiting {} ms: {} MiB free, {}",
                                              milliseconds_since(alone_since), *available / kMib, need.text));
      }
    }
    waited = true;
    changed_.wait_for(lock, options_.poll);
  }
}

void HostMemoryGate::release(uint64_t bytes) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    under_way_bytes_ -= bytes;
    if (--under_way_ == 0) idle_since_ = Clock::now();
  }
  changed_.notify_all();
}

void HostMemoryGate::close() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
  }
  changed_.notify_all();
}

HostMemoryGate::Counts HostMemoryGate::counts() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return counts_;
}

void await_startup_memory(const HostMemoryOptions& options, const HostMemoryGate::Probe& probe) {
  if (options.startup_bytes == 0) return;
  const auto started = SteadyClock::now();
  for (bool first = true;; first = false) {
    const std::optional<uint64_t> available = probe();
    if (!available.has_value() || *available >= options.startup_bytes) return;
    if (first) {
      std::println(stderr, "gRParse: waiting up to {} s for host memory: {} MiB free, {} MiB needed to load the models",
                   std::chrono::duration_cast<std::chrono::seconds>(options.wait).count(),
                   *available / kMib, options.startup_bytes / kMib);
    }
    if (SteadyClock::now() - started >= options.wait) {
      throw HostMemoryExhausted(std::format(
          "no host memory to load the models after waiting {} ms: {} MiB free, {} MiB needed "
          "(GRPARSE_STARTUP_MEMORY_MIB)",
          milliseconds_since(started), *available / kMib, options.startup_bytes / kMib));
    }
    std::this_thread::sleep_for(options.poll);
  }
}

HostMemoryRelief::HostMemoryRelief(HostMemoryOptions options, HostMemoryGate::Probe available, Trim trim,
                                   std::chrono::milliseconds rest)
    : options_(options),
      available_(available ? std::move(available) : [] { return available_host_memory(); }),
      trim_(trim ? std::move(trim) : [] { malloc_trim(0); }),
      rest_(rest) {
  if (options_.page_bytes == 0) return;
  thread_ = std::jthread([this](const std::stop_token& stop) { run(stop); });
}

void HostMemoryRelief::run(const std::stop_token& stop) {
  std::chrono::milliseconds pause = options_.poll;
  for (;;) {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      stopped_.wait_for(lock, stop, pause, [&] { return stop.stop_requested(); });
    }
    if (stop.stop_requested()) return;
    pause = options_.poll;
    try {
      relieve();
    } catch (const std::exception& error) {
      // The documents in progress do not depend on this. fprintf, because the
      // report itself must not throw.
      std::fprintf(stderr, "gRParse: could not hand back unused memory: %s\n", error.what());
      pause = rest_;
    }
  }
}

void HostMemoryRelief::relieve() {
  const std::optional<uint64_t> before = available_();
  if (!before.has_value() || *before >= options_.page_bytes) return;
  const bool rested = !trimmed_at_.has_value() || SteadyClock::now() - *trimmed_at_ >= rest_;
  const bool fell = *before < free_after_trim_ - free_after_trim_ / 8;
  if (!rested && !fell) return;
  trim_();
  const uint64_t after = available_().value_or(*before);
  trimmed_at_ = SteadyClock::now();
  free_after_trim_ = after;
  if (after > *before && after - *before >= kWorthSaying) {
    const std::string line = std::format("gRParse: {} MiB of memory free, {} MiB after handing back what was unused",
                                         *before / kMib, after / kMib);
    std::fprintf(stderr, "%s\n", line.c_str());
  }
}

}  // namespace grparse
