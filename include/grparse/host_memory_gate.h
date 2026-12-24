#pragma once

// Holds page work back while the host is short of memory.
//
// On a GPU that shares the system's memory (a Jetson) a shortage does not
// show up as a failed device allocation that a run can wait out: Linux hands
// the memory out and then kills a process to find it. So the memory has to
// be there before the work starts. A page is admitted when the host, and the
// container's own memory limit if it has one, still has what it needs and
// what the pages already under way were admitted with. Otherwise it waits:
// for the pages under way as long as they take, and once none is left, for
// other processes to give memory back, up to `wait`. Then admit() throws
// HostMemoryExhausted, which reaches the caller as RESOURCE_EXHAUSTED. A
// page that needs more than the host has in all fails at once. Pages are
// admitted in the order they came, so small ones do not keep a large one
// waiting for ever.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace grparse {

class HostMemoryExhausted final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// What a page's pixels are made from.
enum class RasterOrigin { kPdf, kImage };

struct HostMemoryOptions {
  // What one page may need at the least, the host's free memory being the
  // measure; 0 turns the check off.
  uint64_t page_bytes = 0;
  // What a page needs for each pixel of its raster, where that is more than
  // page_bytes; 0 asks for page_bytes whatever the size. A PDF page takes
  // more than an image: the PDF service renders it in its own process on the
  // same host, and a second time at the OCR DPI when it holds pictures.
  uint64_t pdf_bytes_per_pixel = 0;
  uint64_t image_bytes_per_pixel = 0;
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

// Bytes the host has in all, or the cgroup's memory limit when that is less.
std::optional<uint64_t> total_host_memory(
    const std::filesystem::path& meminfo = "/proc/meminfo",
    const std::filesystem::path& cgroup = "/sys/fs/cgroup");

class HostMemoryGate final {
 public:
  using Probe = std::function<std::optional<uint64_t>()>;

  // Gives its page's share back when the page is done, however it ends.
  class Hold {
   public:
    Hold() = default;
    Hold(HostMemoryGate* gate, uint64_t bytes) : gate_(gate), bytes_(bytes) {}
    Hold(Hold&& other) noexcept
        : gate_(std::exchange(other.gate_, nullptr)), bytes_(other.bytes_) {}
    Hold& operator=(Hold&& other) noexcept {
      std::swap(gate_, other.gate_);
      std::swap(bytes_, other.bytes_);
      return *this;
    }
    ~Hold() {
      if (gate_ != nullptr) gate_->release(bytes_);
    }

   private:
    HostMemoryGate* gate_ = nullptr;
    uint64_t bytes_ = 0;
  };

  struct Counts {
    uint64_t waits = 0;      // pages that waited for memory and then ran
    uint64_t exhausted = 0;  // pages that waited out `wait` and failed
  };

  explicit HostMemoryGate(HostMemoryOptions options, Probe available = [] { return available_host_memory(); },
                          Probe total = [] { return total_host_memory(); });
  HostMemoryGate(const HostMemoryGate&) = delete;
  HostMemoryGate& operator=(const HostMemoryGate&) = delete;

  // Blocks until a page of `pixels` (0 when that is not known) may start.
  // Empty when `cancelled` answers true or the gate closed while it waited.
  std::optional<Hold> admit(const std::function<bool()>& cancelled, uint64_t pixels = 0,
                            RasterOrigin origin = RasterOrigin::kPdf);
  // Ends each wait, for shutdown.
  void close();
  Counts counts() const;

 private:
  using Clock = std::chrono::steady_clock;

  // What one page asks for, and how an error names it.
  struct Need {
    uint64_t bytes = 0;
    std::string text;
  };

  Need need_of(uint64_t pixels, RasterOrigin origin) const;
  // Throws when the page can never run on this host.
  void refuse_oversized(const Need& need);
  bool enough_for(uint64_t need, std::optional<uint64_t>* available) const;
  void release(uint64_t bytes);

  const HostMemoryOptions options_;
  const Probe available_;
  const Probe total_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  size_t under_way_ = 0;
  uint64_t under_way_bytes_ = 0;
  // When the last page under way ended.
  Clock::time_point idle_since_ = Clock::time_point::min();
  // The pages waiting, first come first.
  std::list<uint64_t> line_;
  uint64_t next_ticket_ = 0;
  bool closed_ = false;
  Counts counts_;
};

// Waits until the host has options.startup_bytes free, up to options.wait,
// then throws HostMemoryExhausted. Called before the models load.
void await_startup_memory(const HostMemoryOptions& options,
                          const HostMemoryGate::Probe& probe = [] { return available_host_memory(); });

// Hands heap memory this process no longer uses back to the host while the
// host is short of it, for the other processes there. glibc keeps what a
// program frees for its next allocation: over a gigabyte after the engines are
// built or a large workbook is converted. A page of this process that finds
// too little takes that back itself (HostMemoryGate); a converter in another
// process cannot, and is killed or gets this process killed.
//
// Short means less than options.page_bytes free, too little for one page. The
// check runs every options.poll, whatever is in progress, so it also helps
// against a converter that grows while this process waits for it.
class HostMemoryRelief final {
 public:
  using Trim = std::function<void()>;

  // Without `available` it reads available_host_memory; `trim` returns unused
  // heap memory, malloc_trim unless a test says otherwise. While the host
  // stays short there is one trim every `rest`, so that the heap's locks are
  // not kept busy for nothing, and one more as soon as an eighth less is free
  // than after the last.
  explicit HostMemoryRelief(HostMemoryOptions options, HostMemoryGate::Probe available = {}, Trim trim = {},
                            std::chrono::milliseconds rest = std::chrono::seconds(5));
  HostMemoryRelief(const HostMemoryRelief&) = delete;
  HostMemoryRelief& operator=(const HostMemoryRelief&) = delete;

 private:
  void run(const std::stop_token& stop);
  void relieve();

  const HostMemoryOptions options_;
  const HostMemoryGate::Probe available_;
  const Trim trim_;
  const std::chrono::milliseconds rest_;
  std::optional<std::chrono::steady_clock::time_point> trimmed_at_;
  uint64_t free_after_trim_ = 0;
  std::mutex mutex_;
  std::condition_variable_any stopped_;
  std::jthread thread_;  // last: it uses all of the above; none when the check is off
};

}  // namespace grparse
