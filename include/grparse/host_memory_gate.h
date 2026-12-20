#pragma once

// Holds page work back while the host is short of memory.
//
// On a GPU that shares the system's memory (a Jetson) a shortage does not
// show up as a failed device allocation that a run can wait out: Linux hands
// the memory out and then kills a process to find it. So the memory has to
// be there before the work starts. A page is admitted when the host, and the
// container's own memory limit if it has one, still has page_bytes for it
// and for each page already under way. Otherwise it waits: for the pages
// under way as long as they take, and once none is left, for other processes
// to give memory back, up to `wait`. Then admit() throws
// HostMemoryExhausted, which reaches the caller as RESOURCE_EXHAUSTED.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace grparse {

class HostMemoryExhausted final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

struct HostMemoryOptions {
  // What one page may need, the host's free memory being the measure; 0
  // turns the check off.
  uint64_t page_bytes = 0;
  // What loading the models needs; 0 turns the startup check off.
  uint64_t startup_bytes = 0;
  std::chrono::milliseconds wait{std::chrono::seconds(300)};
  std::chrono::milliseconds poll{200};
};

// Bytes a process can still take: MemAvailable of `meminfo`, or what is left
// under the memory limit of the cgroup at `cgroup` when that is less (its
// file pages count as free, as they do in MemAvailable). Empty when meminfo
// cannot be read.
std::optional<uint64_t> available_host_memory(
    const std::filesystem::path& meminfo = "/proc/meminfo",
    const std::filesystem::path& cgroup = "/sys/fs/cgroup");

class HostMemoryGate final {
 public:
  using Probe = std::function<std::optional<uint64_t>()>;

  // Gives its page's share back when the page is done, however it ends.
  class Hold {
   public:
    Hold() = default;
    explicit Hold(HostMemoryGate* gate) : gate_(gate) {}
    Hold(Hold&& other) noexcept : gate_(std::exchange(other.gate_, nullptr)) {}
    Hold& operator=(Hold&& other) noexcept {
      std::swap(gate_, other.gate_);
      return *this;
    }
    ~Hold() {
      if (gate_ != nullptr) gate_->release();
    }

   private:
    HostMemoryGate* gate_ = nullptr;
  };

  struct Counts {
    uint64_t waits = 0;      // pages that waited for memory and then ran
    uint64_t exhausted = 0;  // pages that waited out `wait` and failed
  };

  explicit HostMemoryGate(HostMemoryOptions options, Probe probe = [] { return available_host_memory(); });
  HostMemoryGate(const HostMemoryGate&) = delete;
  HostMemoryGate& operator=(const HostMemoryGate&) = delete;

  // Blocks until a page may start. Empty when `cancelled` answers true or
  // the gate closed while it waited.
  std::optional<Hold> admit(const std::function<bool()>& cancelled);
  // Ends each wait, for shutdown.
  void close();
  Counts counts() const;

 private:
  void release();

  HostMemoryOptions options_;
  Probe probe_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  size_t under_way_ = 0;
  bool closed_ = false;
  Counts counts_;
};

// Waits until the host has options.startup_bytes free, up to options.wait,
// then throws HostMemoryExhausted. Called before the models load.
void await_startup_memory(const HostMemoryOptions& options,
                          const HostMemoryGate::Probe& probe = [] { return available_host_memory(); });

}  // namespace grparse
