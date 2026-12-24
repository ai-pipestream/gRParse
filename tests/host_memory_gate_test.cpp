// Proves how page work waits for host memory (src/host_memory_gate.cpp): how
// free memory is read from the host and from the container's limit, a page
// waiting until memory is back, pages under way counting against what is
// free, the clean failure once the wait is over, cancel and shutdown ending a
// wait, the startup check, and the scheduler answering with the failure. Then
// how the server hands unused memory back while the host is short.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "grparse/host_memory_gate.h"
#include "grparse/page_scheduler.h"
#include "support/check.h"

namespace {

using grparse::HostMemoryExhausted;
using grparse::HostMemoryGate;
using grparse::HostMemoryOptions;
using grparse_test::require;
using grparse_test::require_equal;
using namespace std::chrono_literals;

constexpr uint64_t kMib = 1024 * 1024;

HostMemoryOptions options(std::chrono::milliseconds wait) {
  return {.page_bytes = 100 * kMib, .startup_bytes = 500 * kMib, .wait = wait, .poll = 5ms};
}

const auto never = [] { return false; };

void write(const std::filesystem::path& file, const std::string& text) { std::ofstream(file) << text; }

template <typename Call>
std::string exhausted_message(Call&& call) {
  try {
    call();
  } catch (const HostMemoryExhausted& error) {
    return error.what();
  }
  return "";
}

void verify_free_memory_is_the_smaller_of_host_and_container() {
  const auto dir = std::filesystem::temp_directory_path() /
                   ("host-memory-gate-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  const auto meminfo = dir / "meminfo";
  write(meminfo, "MemTotal:  8000 kB\nMemFree:  100 kB\nMemAvailable:   4000 kB\n");
  const auto read = [&] { return grparse::available_host_memory(meminfo, dir).value_or(0); };
  require_equal(read(), uint64_t{4000 * 1024}, "no container limit: the host's own figure");
  write(dir / "memory.max", "max\n");
  write(dir / "memory.current", "1000000\n");
  require_equal(read(), uint64_t{4000 * 1024}, "a limit of max is no limit");
  write(dir / "memory.max", "3000000\n");
  write(dir / "memory.stat", "anon 1\ninactive_file 300000\nactive_file 200000\n");
  require_equal(read(), uint64_t{2500000}, "file pages count as free under the limit");
  write(dir / "memory.current", "9000000\n");
  require_equal(read(), uint64_t{0}, "a container past its limit has nothing left");
  require(!grparse::available_host_memory(dir / "absent", dir).has_value(), "an unreadable meminfo says nothing");
  const auto total = [&] { return grparse::total_host_memory(meminfo, dir).value_or(0); };
  require_equal(total(), uint64_t{3000000}, "in all: the container's limit when it is less");
  write(dir / "memory.max", "max\n");
  require_equal(total(), uint64_t{8000 * 1024}, "in all: the host's own figure without a limit");
  std::filesystem::remove_all(dir);
}

void verify_a_page_waits_until_memory_is_back() {
  std::atomic<uint64_t> available{50 * kMib};
  HostMemoryGate gate(options(60s), [&] { return std::optional<uint64_t>(available.load()); });
  std::jthread other([&] {
    std::this_thread::sleep_for(30ms);
    available = 150 * kMib;
  });
  require(gate.admit(never).has_value(), "the page runs once memory is back");
  require_equal(gate.counts().waits, uint64_t{1}, "the wait is counted");
  require_equal(gate.counts().exhausted, uint64_t{0}, "nothing failed");
}

void verify_pages_under_way_count_against_free_memory() {
  // 250 MiB free is enough for two pages of 100, not for three; the third
  // waits for a page to end however long that takes, past the wait limit.
  HostMemoryGate gate(options(20ms), [] { return std::optional<uint64_t>(250 * kMib); });
  auto first = gate.admit(never);
  auto second = gate.admit(never);
  std::atomic<bool> ran{false};
  std::jthread third([&] {
    const auto hold = gate.admit(never);
    ran = hold.has_value();
  });
  std::this_thread::sleep_for(100ms);
  require(!ran, "the third page waits while two are under way");
  first.reset();
  third.join();
  require(ran, "it runs when one of them ends");
}

void verify_a_shortage_that_stays_fails_the_page() {
  HostMemoryGate gate(options(30ms), [] { return std::optional<uint64_t>(60 * kMib); });
  const std::string message = exhausted_message([&] { (void)gate.admit(never); });
  require(message.contains("60 MiB free, 100 MiB needed"), "the error names both figures: " + message);
  require_equal(gate.counts().exhausted, uint64_t{1}, "the failure is counted");
}

HostMemoryOptions sized(std::chrono::milliseconds wait) {
  HostMemoryOptions result = options(wait);
  result.pdf_bytes_per_pixel = 10;
  result.image_bytes_per_pixel = 5;
  return result;
}

constexpr uint64_t kHugePixels = 30 * kMib;  // 300 MiB at 10 bytes each

const auto host_of_1000 = [] { return std::optional<uint64_t>(1000 * kMib); };

void verify_a_large_page_asks_for_more() {
  HostMemoryGate gate(sized(20ms), [] { return std::optional<uint64_t>(250 * kMib); }, host_of_1000);
  require(gate.admit(never, kMib).has_value(), "a page below page_bytes asks for page_bytes");
  const std::string message = exhausted_message([&] { (void)gate.admit(never, kHugePixels); });
  require(message.contains("250 MiB free, 300 MiB needed for 31 megapixels") &&
              message.contains("GRPARSE_PDF_PAGE_BYTES_PER_PIXEL"),
          "a large one asks by its pixels and says so: " + message);
  require(gate.admit(never, kHugePixels, grparse::RasterOrigin::kImage).has_value(),
          "an image of that size needs less, and has it");
  HostMemoryGate flat(options(20ms), [] { return std::optional<uint64_t>(250 * kMib); }, host_of_1000);
  require(flat.admit(never, kHugePixels).has_value(), "0 bytes per pixel ignores the size");
}

void verify_a_large_page_under_way_counts_in_full() {
  HostMemoryGate gate(sized(20ms), [] { return std::optional<uint64_t>(390 * kMib); }, host_of_1000);
  auto large = gate.admit(never, kHugePixels);
  std::atomic<bool> ran{false};
  std::jthread small([&] { ran = gate.admit(never).has_value(); });
  std::this_thread::sleep_for(100ms);
  require(!ran, "390 MiB is not enough for 300 under way and 100 more");
  large.reset();
  small.join();
  require(ran, "the small page runs when the large one ends");
}

void verify_a_page_larger_than_the_host_fails_at_once() {
  HostMemoryGate gate(sized(1h), [] { return std::optional<uint64_t>(900 * kMib); }, host_of_1000);
  const std::string message = exhausted_message([&] { (void)gate.admit(never, 200 * kMib); });
  require(message.contains("1000 MiB in all, 2000 MiB needed"), "no wait for what cannot come: " + message);
  require(!exhausted_message([&] { (void)gate.admit(never, UINT64_MAX / 2); }).empty(),
          "a size past the arithmetic is as large as they come");
  require_equal(gate.counts().exhausted, uint64_t{2}, "each is counted");
}

void verify_small_pages_do_not_overtake_a_large_one() {
  std::atomic<uint64_t> available{250 * kMib};
  HostMemoryGate gate(sized(60s), [&] { return std::optional<uint64_t>(available.load()); }, host_of_1000);
  std::atomic<int> order{0};
  std::atomic<int> large_at{0};
  std::atomic<int> small_at{0};
  std::jthread large([&] {
    const auto hold = gate.admit(never, kHugePixels);
    large_at = ++order;
  });
  std::this_thread::sleep_for(50ms);
  std::jthread small([&] {
    const auto hold = gate.admit(never);
    small_at = ++order;
  });
  std::this_thread::sleep_for(50ms);
  require_equal(order.load(), 0, "the small page waits behind the large one");
  available = 350 * kMib;
  large.join();
  small.join();
  require(large_at == 1 && small_at == 2, "they run in the order they came");
}

void verify_a_page_behind_one_that_fails_still_runs() {
  HostMemoryGate gate(sized(50ms), [] { return std::optional<uint64_t>(250 * kMib); }, host_of_1000);
  std::jthread large([&] {
    require(!exhausted_message([&] { (void)gate.admit(never, kHugePixels); }).empty(), "the large page fails");
  });
  std::this_thread::sleep_for(10ms);
  require(gate.admit(never).has_value(), "the small one had the memory it needs all along");
}

void verify_cancel_and_close_end_a_wait() {
  HostMemoryGate gate(options(60s), [] { return std::optional<uint64_t>(0); });
  std::atomic<int> asked{0};
  require(!gate.admit([&] { return ++asked > 3; }).has_value(), "a cancelled page stops waiting");
  std::jthread closer([&] {
    std::this_thread::sleep_for(20ms);
    gate.close();
  });
  require(!gate.admit(never).has_value(), "shutdown ends the wait");
}

void verify_the_check_can_be_off_or_blind() {
  HostMemoryGate off(HostMemoryOptions{}, [] { return std::optional<uint64_t>(0); });
  require(off.admit(never).has_value(), "page_bytes 0 turns the check off");
  HostMemoryGate blind(options(60s), [] { return std::optional<uint64_t>(); });
  require(blind.admit(never).has_value(), "a host that gives no figure is not held back");
}

void verify_startup_waits_then_fails() {
  std::atomic<int> asked{0};
  grparse::await_startup_memory(options(60s), [&] { return std::optional<uint64_t>(++asked * 200 * kMib); });
  require_equal(asked.load(), 3, "startup goes on once enough is free");
  const std::string message = exhausted_message([] {
    grparse::await_startup_memory(options(20ms), [] { return std::optional<uint64_t>(499 * kMib); });
  });
  require(message.contains("499 MiB free, 500 MiB needed"), "startup names both figures: " + message);
}

class OnePage final : public grparse::PageSource {
 public:
  int page_count() const override { return 1; }
  cv::Mat render_page(int) const override { throw std::runtime_error("a page without memory must not render"); }
};

class NoRecognizer final : public grparse::PageRecognizer {
 public:
  grparse::OcrPage extract_page(const cv::Mat&) override { throw std::runtime_error("not reached"); }
};

void verify_the_scheduler_fails_the_document_with_it() {
  NoRecognizer recognizer;
  grparse::PageScheduler::Options scheduler_options;
  // More than a host has, so the real figures are always short of it.
  scheduler_options.host_memory = {.page_bytes = uint64_t{1} << 50, .wait = 20ms, .poll = 5ms};
  grparse::PageScheduler scheduler(
      recognizer, scheduler_options,
      [](std::shared_ptr<const std::string>, bool, double, const std::string&) { return std::make_shared<OnePage>(); });
  std::mutex mutex;
  std::condition_variable done;
  bool finished = false;
  std::exception_ptr failure;
  scheduler.submit(std::make_shared<const std::string>("bytes"), true,
                   {.on_document = [](int) {},
                    .on_page = [](int, auto) { return grparse::PageScheduler::DeliveryResult::kAcceptedAndRelease; },
                    .on_finish =
                        [&](std::exception_ptr error) {
                          std::lock_guard lock(mutex);
                          failure = error;
                          finished = true;
                          done.notify_all();
                        }});
  std::unique_lock lock(mutex);
  require(done.wait_for(lock, 30s, [&] { return finished; }), "the document ends");
  const std::string message = exhausted_message([&] {
    if (failure) std::rethrow_exception(failure);
  });
  require(message.contains("no host memory for a page"), "it fails for want of memory: " + message);
  require_equal(scheduler.metrics().pages_without_host_memory, uint64_t{1}, "the metrics count the page");
}

template <typename Condition>
bool soon(Condition&& condition) {
  const auto deadline = std::chrono::steady_clock::now() + 30s;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) return false;
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

void verify_unused_memory_goes_back_only_while_the_host_is_short() {
  std::atomic<uint64_t> available{150 * kMib};
  std::atomic<int> looks{0};
  std::atomic<int> trims{0};
  const auto probe = [&] {
    ++looks;
    return std::optional<uint64_t>(available.load());
  };
  const auto looked = [&](int times) {
    const int from = looks;
    return soon([&, from] { return looks >= from + times; });
  };
  {
    const grparse::HostMemoryRelief relief(options(60s), probe, [&] { ++trims; }, 5ms);
    require(looked(5), "it keeps looking");
    require_equal(trims.load(), 0, "enough is free: the heap stays as it is");
    available = 50 * kMib;
    require(soon([&] { return trims >= 3; }), "too little for a page: memory goes back, and again while it lasts");
    available = 150 * kMib;
    require(looked(3), "it still looks");
    const int before = trims;
    require(looked(5), "it still looks");
    require_equal(trims.load(), before, "enough is free again: no more of it");
  }
  trims = 0;
  available = 50 * kMib;
  {
    const grparse::HostMemoryRelief relief(options(60s), probe, [&] { ++trims; }, 1h);
    require(soon([&] { return trims == 1; }), "too little is free");
    require(looked(5), "it keeps looking while it rests");
    require_equal(trims.load(), 1, "it rests after a trim, though the host is still short");
    available = 45 * kMib;
    require(looked(5), "it keeps looking");
    require_equal(trims.load(), 1, "a little less is free: it still rests");
  }  // and ends at once, not after the hour
  HostMemoryOptions off = options(60s);
  off.page_bytes = 0;
  const int before = looks;
  const grparse::HostMemoryRelief relief(off, probe, [&] { ++trims; });
  std::this_thread::sleep_for(50ms);
  require_equal(looks.load(), before, "with the check off it does not look");
}

// A document is still in progress when the host gets short, so the first trim
// brings nothing. Then it is done, and a converter in another process starts.
void verify_a_converter_that_grows_after_a_trim_is_not_left_alone() {
  std::atomic<uint64_t> available{0};
  std::atomic<int> looks{0};
  std::atomic<int> trims{0};
  HostMemoryOptions opts = options(60s);
  opts.page_bytes = 768 * kMib;
  const auto probe = [&] {
    ++looks;
    return std::optional<uint64_t>(available.load());
  };
  // Every reading from here on sees `free`; the second one is after the trim.
  const auto trimmed_at = [&](uint64_t free, int times) {
    available = free;
    if (!soon([&] { return trims == times; })) return false;
    const int from = looks;
    return soon([&, from] { return looks >= from + 2; });
  };
  available = 700 * kMib;
  const grparse::HostMemoryRelief relief(opts, probe, [&] { ++trims; }, 1h);
  require(trimmed_at(700 * kMib, 1), "too little is free");
  require(trimmed_at(600 * kMib, 2), "less is free than after that trim: another one, without the rest");
  require(trimmed_at(40 * kMib, 3), "and again");
  require(trimmed_at(30 * kMib, 4), "also when little is left");
  require(trimmed_at(0, 5), "and when nothing is");
  const int from = looks;
  require(soon([&] { return looks >= from + 5; }), "it keeps looking");
  require_equal(trims.load(), 5, "nothing changed: it rests");
}

void verify_a_reading_of_everything_is_not_a_fall() {
  constexpr uint64_t kAll = std::numeric_limits<uint64_t>::max();
  std::atomic<int> looks{0};
  std::atomic<int> trims{0};
  HostMemoryOptions opts = options(60s);
  opts.page_bytes = kAll;
  const auto probe = [&] {
    ++looks;
    return std::optional<uint64_t>(kAll - 1);
  };
  const grparse::HostMemoryRelief relief(opts, probe, [&] { ++trims; }, 1h);
  require(soon([&] { return looks >= 10; }), "it keeps looking");
  require_equal(trims.load(), 1, "the same reading every time: one trim");
}

void verify_a_failure_does_not_end_the_server() {
  std::atomic<int> looks{0};
  std::atomic<int> trims{0};
  const auto probe = [&] {
    if (++looks == 1) throw std::runtime_error("no reading (this test)");
    return std::optional<uint64_t>(50 * kMib);
  };
  const auto trim = [&] {
    if (++trims == 1) throw std::runtime_error("no trim (this test)");
  };
  const grparse::HostMemoryRelief relief(options(60s), probe, trim, 5ms);
  require(soon([&] { return trims >= 3; }), "it goes on after a reading and a trim that failed");
}

void verify_relief_without_a_reading_of_its_own_uses_the_real_one() {
  std::atomic<int> trims{0};
  HostMemoryOptions opts = options(60s);
  opts.page_bytes = std::numeric_limits<uint64_t>::max();  // always short
  const grparse::HostMemoryRelief relief(opts, {}, [&] { ++trims; }, 1ms);
  require(soon([&] { return trims >= 2; }), "the real reading is below the limit");
}

// Not under the sanitizers that bring an allocator of their own: malloc_trim
// has nothing to give back there.
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
uint64_t resident_now() {
  std::ifstream status("/proc/self/status");
  for (std::string line; std::getline(status, line);) {
    if (line.starts_with("RssAnon:")) return std::stoull(line.substr(8)) * 1024;
  }
  throw std::runtime_error("no RssAnon in /proc/self/status");
}

void verify_the_host_gets_what_a_finished_document_left() {
  // Small blocks, a few of which stay: the free ones between them are what
  // glibc keeps.
  constexpr size_t kBlock = 4000;
  std::vector<std::unique_ptr<char[]>> blocks(200 * kMib / kBlock);
  for (auto& block : blocks) {
    block = std::make_unique_for_overwrite<char[]>(kBlock);
    std::fill_n(block.get(), kBlock, 'x');
  }
  const uint64_t full = resident_now();
  for (size_t i = 0; i < blocks.size(); ++i) {
    if (i % 1000 != 999) blocks[i].reset();
  }
  require(resident_now() + 50 * kMib > full, "glibc keeps what the document freed");
  HostMemoryOptions opts = options(60s);
  opts.page_bytes = std::numeric_limits<uint64_t>::max();  // always short
  const grparse::HostMemoryRelief relief(opts);  // the real reading and the real trim
  require(soon([&] { return resident_now() + 150 * kMib < full; }), "the host has it back");
}
#endif

}  // namespace

int main() {
  return grparse_test::run_test_main("host-memory-gate-test", {
      verify_free_memory_is_the_smaller_of_host_and_container,
      verify_a_page_waits_until_memory_is_back,
      verify_pages_under_way_count_against_free_memory,
      verify_a_shortage_that_stays_fails_the_page,
      verify_a_large_page_asks_for_more,
      verify_a_large_page_under_way_counts_in_full,
      verify_a_page_larger_than_the_host_fails_at_once,
      verify_small_pages_do_not_overtake_a_large_one,
      verify_a_page_behind_one_that_fails_still_runs,
      verify_cancel_and_close_end_a_wait,
      verify_the_check_can_be_off_or_blind,
      verify_startup_waits_then_fails,
      verify_the_scheduler_fails_the_document_with_it,
      verify_unused_memory_goes_back_only_while_the_host_is_short,
      verify_a_converter_that_grows_after_a_trim_is_not_left_alone,
      verify_a_failure_does_not_end_the_server,
      verify_a_reading_of_everything_is_not_a_fall,
      verify_relief_without_a_reading_of_its_own_uses_the_real_one,
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
      verify_the_host_gets_what_a_finished_document_left,
#endif
  });
}
