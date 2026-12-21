#include "grparse/host_memory_gate.h"

#include <malloc.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <print>
#include <string>
#include <thread>

namespace grparse {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint64_t kMib = 1024 * 1024;

int64_t milliseconds_since(Clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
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

HostMemoryGate::HostMemoryGate(HostMemoryOptions options, Probe probe)
    : options_(options), probe_(std::move(probe)) {}

std::optional<HostMemoryGate::Hold> HostMemoryGate::admit(const std::function<bool()>& cancelled) {
  if (options_.page_bytes == 0) return Hold{};
  const auto started = Clock::now();
  std::optional<Clock::time_point> alone_since;
  bool waited = false;
  std::unique_lock<std::mutex> lock(mutex_);
  for (;;) {
    if (closed_ || cancelled()) return std::nullopt;
    std::optional<uint64_t> available = probe_();
    const uint64_t wanted = options_.page_bytes * (under_way_ + 1);
    if (available.has_value() && *available < wanted) {
      // Pages that finished may have left memory in this process's heaps.
      malloc_trim(0);
      available = probe_();
    }
    // A host that does not say what it has is not held back.
    if (!available.has_value() || *available >= wanted) {
      ++under_way_;
      if (waited) {
        ++counts_.waits;
        std::println(stderr, "gRParse: a page waited {} ms for host memory",
                     milliseconds_since(started));
      }
      return Hold(this);
    }
    waited = true;
    // Pages under way end and give memory back; only a shortage that
    // outlasts them counts towards the wait.
    if (under_way_ > 0) {
      alone_since.reset();
    } else {
      if (!alone_since.has_value()) alone_since = Clock::now();
      if (Clock::now() - *alone_since >= options_.wait) {
        ++counts_.exhausted;
        throw HostMemoryExhausted(std::format(
            "no host memory for a page after waiting {} ms: {} MiB free, {} MiB needed "
            "(GRPARSE_PAGE_MEMORY_MIB)",
            milliseconds_since(*alone_since), *available / kMib, options_.page_bytes / kMib));
      }
    }
    changed_.wait_for(lock, options_.poll);
  }
}

void HostMemoryGate::release() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    --under_way_;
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
  const auto started = Clock::now();
  for (bool first = true;; first = false) {
    const std::optional<uint64_t> available = probe();
    if (!available.has_value() || *available >= options.startup_bytes) return;
    if (first) {
      std::println(stderr, "gRParse: waiting up to {} s for host memory: {} MiB free, {} MiB needed to load the models",
                   std::chrono::duration_cast<std::chrono::seconds>(options.wait).count(),
                   *available / kMib, options.startup_bytes / kMib);
    }
    if (Clock::now() - started >= options.wait) {
      throw HostMemoryExhausted(std::format(
          "no host memory to load the models after waiting {} ms: {} MiB free, {} MiB needed "
          "(GRPARSE_STARTUP_MEMORY_MIB)",
          milliseconds_since(started), *available / kMib, options.startup_bytes / kMib));
    }
    std::this_thread::sleep_for(options.poll);
  }
}

}  // namespace grparse
