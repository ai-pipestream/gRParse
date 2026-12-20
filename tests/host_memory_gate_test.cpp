// Proves how page work waits for host memory (src/host_memory_gate.cpp): how
// free memory is read from the host and from the container's limit, a page
// waiting until memory is back, pages under way counting against what is
// free, the clean failure once the wait is over, cancel and shutdown ending a
// wait, the startup check, and the scheduler answering with the failure.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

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

}  // namespace

int main() {
  return grparse_test::run_test_main("host-memory-gate-test", {
      verify_free_memory_is_the_smaller_of_host_and_container,
      verify_a_page_waits_until_memory_is_back,
      verify_pages_under_way_count_against_free_memory,
      verify_a_shortage_that_stays_fails_the_page,
      verify_cancel_and_close_end_a_wait,
      verify_the_check_can_be_off_or_blind,
      verify_startup_waits_then_fails,
      verify_the_scheduler_fails_the_document_with_it,
  });
}
