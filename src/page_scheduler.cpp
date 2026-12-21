#include "grparse/page_layer_route.h"
#include "grparse/page_scheduler.h"

#include "grparse/ocr_image_regions.h"
#include "grparse/ocr_lone_glyph.h"
#include "grparse/ocr_rect_render.h"
#include "grparse/page_previews.h"
#include "grparse/unmapped_characters.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <format>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <print>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "grparse/barcode_decoder.h"
#include "grparse/data_totals.h"
#include "grparse/orientation_recovery.h"
#include "grparse/region_geometry.h"
#include "grparse/ruled_table.h"
#include "grparse/table_structure.h"

namespace grparse {

namespace {
// A picture crop narrower or shorter than this holds no label worth a
// recognizer pass (an icon, a rule).
constexpr int kMinPictureReadSide = 32;
}  // namespace
namespace {

// The class-triggered barcode gate: decode only when the classifier's top
// call says the figure is a barcode.
bool barcode_class(const LayoutRegion& region) {
  if (region.figure_classes.empty()) return false;
  const std::string& top = region.figure_classes.front().label;
  return top == "bar_code" || top == "qr_code";
}

template <typename T>
class BoundedQueue final {
 public:
  explicit BoundedQueue(size_t capacity) : capacity_(capacity) {
    if (capacity == 0) throw std::invalid_argument("Queue capacity must be positive");
  }

  // Pushes when there is room.  On a full queue the optional waiter is recorded
  // and run exactly once by whichever pop next frees a slot; registering it
  // under the same lock that observed "full" is what makes the handoff
  // race-free, so producers never have to poll or sleep.
  bool try_push(T value, std::function<void()> on_space = nullptr) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) return false;
    if (queue_.size() >= capacity_) {
      if (on_space) space_waiters_.push_back(std::move(on_space));
      return false;
    }
    queue_.push_back(std::move(value));
    not_empty_.notify_one();
    return true;
  }

  bool push(T value) {
    std::unique_lock<std::mutex> lock(mutex_);
    not_full_.wait(lock, [&] { return closed_ || queue_.size() < capacity_; });
    if (closed_) return false;
    queue_.push_back(std::move(value));
    not_empty_.notify_one();
    return true;
  }

  bool pop(T* value) {
    std::vector<std::function<void()>> waiters;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      not_empty_.wait(lock, [&] { return closed_ || !queue_.empty(); });
      if (queue_.empty()) return false;
      *value = std::move(queue_.front());
      queue_.pop_front();
      waiters.swap(space_waiters_);
      not_full_.notify_one();
    }
    // Outside the queue lock: waiters take scheduler locks of their own.
    for (auto& waiter : waiters) waiter();
    return true;
  }

  void close() {
    std::vector<std::function<void()>> waiters;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      closed_ = true;
      waiters.swap(space_waiters_);
    }
    not_empty_.notify_all();
    not_full_.notify_all();
    for (auto& waiter : waiters) waiter();
  }

  size_t size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
  }

 private:
  const size_t capacity_;
  mutable std::mutex mutex_;
  std::condition_variable not_empty_;
  std::condition_variable not_full_;
  std::deque<T> queue_;
  std::vector<std::function<void()>> space_waiters_;
  bool closed_ = false;
};

// Terminal disposition of a page job; every page reaches exactly one of these.
enum class PageOutcome { kCompleted, kCancelled, kFailed };

// Accumulates wall time spent inside a stage's actual page work.  Queue pushes
// stay outside these scopes: blocking on a full downstream queue is
// backpressure, and counting it as busy would hide exactly the stall the
// metric exists to expose.
class BusyTimer final {
 public:
  explicit BusyTimer(std::atomic<uint64_t>& sink)
      : sink_(sink), started_(std::chrono::steady_clock::now()) {}
  BusyTimer(const BusyTimer&) = delete;
  BusyTimer& operator=(const BusyTimer&) = delete;
  ~BusyTimer() {
    sink_.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now() - started_)
                                              .count()));
  }

 private:
  std::atomic<uint64_t>& sink_;
  std::chrono::steady_clock::time_point started_;
};

using Clock = std::chrono::steady_clock;

// GRPARSE_PAGE_TIMINGS=on prints one line per delivered page with the wall
// time it spent waiting for and inside each stage, so a page that is slow
// can be pinned to the stage that made it slow. Off by default: a line per
// page is noise on a busy server.
bool page_timings_enabled() {
  static const bool enabled = [] {
    const char* configured = std::getenv("GRPARSE_PAGE_TIMINGS");
    return configured != nullptr && std::string(configured) == "on";
  }();
  return enabled;
}

// Milliseconds from `from` to `to`; 0 when the page never reached `from`.
double ms_between(Clock::time_point from, Clock::time_point to) {
  if (from == Clock::time_point{}) return 0.0;
  return std::chrono::duration<double, std::milli>(to - from).count();
}

// A bounded pool the inference workers submit layout onto when a digital
// page can run layout beside OCR. Sized by the inference worker count so
// device concurrency stays within what the session pools already allow.
class HelperPool final {
 public:
  explicit HelperPool(size_t workers) {
    if (workers == 0) throw std::invalid_argument("Helper pool worker count must be positive");
    try {
      for (size_t index = 0; index < workers; ++index) {
        workers_.emplace_back([this] { run(); });
      }
    } catch (...) {
      stop();
      throw;
    }
  }
  HelperPool(const HelperPool&) = delete;
  HelperPool& operator=(const HelperPool&) = delete;
  ~HelperPool() { stop(); }

  template <typename Fn>
  auto submit(Fn&& fn) -> std::future<std::invoke_result_t<Fn>> {
    using Result = std::invoke_result_t<Fn>;
    auto task = std::make_shared<std::packaged_task<Result()>>(std::forward<Fn>(fn));
    std::future<Result> future = task->get_future();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) throw std::runtime_error("Helper pool is stopped");
      tasks_.emplace_back([task] { (*task)(); });
    }
    ready_.notify_one();
    return future;
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopped_ = true;
    }
    ready_.notify_all();
    for (auto& worker : workers_) {
      if (worker.joinable()) worker.join();
    }
    workers_.clear();
  }

 private:
  void run() {
    while (true) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        ready_.wait(lock, [&] { return stopped_ || !tasks_.empty(); });
        if (tasks_.empty()) return;
        task = std::move(tasks_.front());
        tasks_.pop_front();
      }
      task();
    }
  }

  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<std::function<void()>> tasks_;
  std::vector<std::thread> workers_;
  bool stopped_ = false;
};

// Adds the wall time of its scope to one stage of one page's timings.
class StageTimer final {
 public:
  explicit StageTimer(double& sink) : sink_(sink), started_(Clock::now()) {}
  StageTimer(const StageTimer&) = delete;
  StageTimer& operator=(const StageTimer&) = delete;
  ~StageTimer() { sink_ += ms_between(started_, Clock::now()); }

 private:
  double& sink_;
  Clock::time_point started_;
};

}  // namespace

struct PageScheduler::Ticket::State {
  explicit State(Callbacks value) : callbacks(std::move(value)) {}

  // Also aborts the source's backend calls in flight, so a cancelled or
  // failed document does not hold a render worker until a backend answers.
  void cancel() {
    cancelled.store(true);
    std::shared_ptr<PageSource> open_source;
    {
      std::lock_guard<std::mutex> lock(schedule_mutex);
      open_source = source;
    }
    if (open_source) open_source->cancel();
    if (ocr_renderer) ocr_renderer->cancel();
  }

  void fail(std::exception_ptr value) {
    {
      std::lock_guard<std::mutex> lock(failure_mutex);
      if (!failure) failure = std::move(value);
    }
    cancel();
  }

  std::exception_ptr get_failure() const {
    std::lock_guard<std::mutex> lock(failure_mutex);
    return failure;
  }

  // Single implementation of "return page credits and re-run the scheduler",
  // shared by the delivery callback and the public Ticket.
  static void release_slots(const std::shared_ptr<State>& state, size_t slots) {
    if (slots == 0 || state->finish_called.load()) return;
    {
      std::lock_guard<std::mutex> lock(state->schedule_mutex);
      state->available_slots = std::min(state->page_window, state->available_slots + slots);
    }
    if (state->wake_scheduler) state->wake_scheduler(state);
  }

  Callbacks callbacks;
  OcrTuning tuning;
  // What the document's pages are rendered from (set once at submit).
  RasterOrigin raster_origin = RasterOrigin::kImage;
  // Names the document on page timing lines; counts submissions from 1.
  uint64_t serial = 0;
  std::atomic<bool> cancelled{false};
  std::atomic<int> remaining_pages{0};
  std::atomic<bool> finish_called{false};
  std::atomic<bool> reschedule_pending{false};
  mutable std::mutex failure_mutex;
  std::exception_ptr failure;
  std::mutex schedule_mutex;
  std::shared_ptr<PageSource> source;
  // The document at the OCR DPI for image rectangles; set before any page
  // is scheduled, null when the rectangles are read from the page raster.
  std::shared_ptr<OcrRectRenderer> ocr_renderer;
  int total_pages = 0;
  int next_page_to_schedule = 1;
  size_t available_slots = 0;
  size_t page_window = 0;
  std::function<void(std::shared_ptr<State>)> wake_scheduler;
};

class PageScheduler::Impl final {
 public:
  struct DocumentJob {
    std::shared_ptr<const std::string> bytes;
    bool pdf = false;
    std::shared_ptr<Ticket::State> request;
  };

  struct PageJob {
    std::shared_ptr<PageSource> source;
    std::shared_ptr<Ticket::State> request;
    int page_number = 0;
    // What the source said about its read of this page
    // (PageSource::page_warnings), held from the render stage until the
    // page is assembled, so it reaches the delivered page whichever way the
    // page ends up being read. Stage-ordered like the timings below.
    std::vector<Warning> source_warnings;
    // This page's share of the host's memory, from render to delivery.
    std::optional<HostMemoryGate::Hold> memory;
    // Set when the page enters the render queue; delivery latency is measured
    // from here so it includes every queue wait, not just compute.
    std::chrono::steady_clock::time_point scheduled_at{};
    // Where this page's time went, printed under GRPARSE_PAGE_TIMINGS=on.
    // Each stage writes it while it holds the page, and the queues between
    // stages order those writes, so it needs no lock.
    struct Timings {
      Clock::time_point render_started{};
      Clock::time_point inference_queued{};
      Clock::time_point inference_started{};
      Clock::time_point assembly_queued{};
      Clock::time_point assembly_started{};
      double digital_ms = 0.0;
      double render_ms = 0.0;
      double ocr_ms = 0.0;
      double orientation_ms = 0.0;
      double layout_ms = 0.0;
      double tables_ms = 0.0;
      double figures_ms = 0.0;
      double encode_ms = 0.0;
      double deliver_ms = 0.0;
      int orientation_passes = 0;
      size_t lines = 0;
      size_t regions = 0;
      size_t tables = 0;
      size_t figures = 0;
    } timings;
  };

  struct InferenceJob {
    std::shared_ptr<PageJob> page;
    cv::Mat image;
    std::optional<OcrPage> digital_seed;
    // False when the digital layer is complete: layout still needs the raster
    // but RapidOCR does not.
    bool run_ocr = true;
  };

  struct AssemblyJob {
    std::shared_ptr<PageJob> page;
    std::shared_ptr<OcrPage> result;
  };

  Impl(PageRecognizer& recognizer, Options options, PageSourceFactory source_factory,
       RegionDetector* region_detector, TableStructurer* table_structurer,
       FigureClassifierBase* figure_classifier)
      : recognizer_(recognizer),
        region_detector_(region_detector),
        table_structurer_(table_structurer),
        figure_classifier_(figure_classifier),
        options_(options),
        source_factory_(std::move(source_factory)),
        host_memory_(options.host_memory),
        documents_(options.document_queue_capacity),
        render_(options.render_queue_capacity),
        inference_(options.inference_queue_capacity),
        assembly_(options.assembly_queue_capacity),
        layout_helpers_(options.inference_workers == 0 ? 1 : options.inference_workers) {
    if (options_.open_workers == 0 || options_.render_workers == 0 ||
        options_.inference_workers == 0 || options_.assembly_workers == 0 ||
        options_.page_window == 0 ||
        options_.max_active_documents == 0) {
      throw std::invalid_argument("Scheduler worker counts, page window, and document limit must be positive");
    }
    if (!source_factory_) {
      // Deferred: the source makes no backend call until coordinate() has
      // tied it to the request, so the opening Probe honors the request's
      // deadline and cancel.
      source_factory_ = [](std::shared_ptr<const std::string> bytes, bool pdf, double render_dpi,
                           const std::string& precomputed_sha256) {
        return open_in_memory_document(std::move(bytes), pdf, render_dpi,
                                       SourceOpening::kOnFirstUse, precomputed_sha256);
      };
    }
    // Any thread that fails to start must not leave the already-started ones
    // joinable at destruction time.
    try {
      for (size_t index = 0; index < options_.open_workers; ++index) {
        openers_.emplace_back([this] { coordinate(); });
      }
      rescheduler_ = std::thread([this] { reschedule_requests(); });
      for (size_t index = 0; index < options_.render_workers; ++index) {
        render_workers_.emplace_back([this] { render_pages(); });
      }
      for (size_t index = 0; index < options_.inference_workers; ++index) {
        inference_workers_.emplace_back([this] { recognize_pages(); });
      }
      for (size_t index = 0; index < options_.assembly_workers; ++index) {
        assembly_workers_.emplace_back([this] { assemble_pages(); });
      }
    } catch (...) {
      stop();
      throw;
    }
  }

  ~Impl() { stop(); }

  Ticket submit(std::shared_ptr<const std::string> bytes, bool pdf, OcrTuning tuning,
                Callbacks callbacks) {
    if (!bytes || bytes->empty()) throw InvalidDocument("Document bytes are empty");
    if (!callbacks.on_document || !callbacks.on_page || !callbacks.on_finish) {
      throw std::invalid_argument("All scheduler callbacks are required");
    }
    if (active_documents_.fetch_add(1) >= options_.max_active_documents) {
      active_documents_.fetch_sub(1);
      documents_rejected_.fetch_add(1);
      throw SchedulerSaturated("Active document limit reached");
    }
    auto state = std::make_shared<Ticket::State>(std::move(callbacks));
    state->tuning = tuning;
    state->raster_origin = pdf ? RasterOrigin::kPdf : RasterOrigin::kImage;
    state->serial = next_serial_.fetch_add(1) + 1;
    state->page_window = options_.page_window;
    state->wake_scheduler = [this](std::shared_ptr<Ticket::State> request) {
      queue_reschedule(std::move(request));
    };
    // The scheduler owns the request until it finishes.  Without this registry
    // the only strong references were the in-flight page jobs, so a document
    // whose whole page window was delivered but not yet credited could be
    // destroyed underneath its own Ticket: release() then silently did nothing
    // and the document never completed.
    {
      std::lock_guard<std::mutex> lock(active_mutex_);
      active_requests_.insert(state);
    }
    if (!documents_.try_push(DocumentJob{std::move(bytes), pdf, state})) {
      {
        std::lock_guard<std::mutex> lock(active_mutex_);
        active_requests_.erase(state);
      }
      active_documents_.fetch_sub(1);
      documents_rejected_.fetch_add(1);
      throw SchedulerSaturated("Document scheduler admission queue is full");
    }
    documents_submitted_.fetch_add(1);
    return Ticket(state);
  }

  HostMemoryGate& host_memory() { return host_memory_; }

  Metrics metrics() const {
    Metrics snapshot{documents_submitted_.load(),    documents_rejected_.load(),
                     pages_rendered_.load(),         pages_read_digitally_.load(),
                     pages_recognized_.load(),       pages_layout_labelled_.load(),
                     tables_structured_.load(),      figures_classified_.load(),
                     barcodes_decoded_.load(),       pages_cancelled_.load(),
                     documents_.size(),              render_.size(),
                     inference_.size(),              assembly_.size(),
                     render_busy_ns_.load(),         inference_busy_ns_.load(),
                     assembly_busy_ns_.load(),       {}};
    for (size_t bucket = 0; bucket < latency_buckets_.size(); ++bucket) {
      snapshot.page_latency[bucket] = latency_buckets_[bucket].load();
    }
    snapshot.page_latency_ns = latency_sum_ns_.load();
    const HostMemoryGate::Counts memory = host_memory_.counts();
    snapshot.pages_waited_for_host_memory = memory.waits;
    snapshot.pages_without_host_memory = memory.exhausted;
    snapshot.pages_rerecognized = pages_rerecognized_.load();
    snapshot.rerecognition_passes = rerecognition_passes_.load();
    snapshot.pages_picture_ocr_at_page_resolution = pages_picture_ocr_at_page_resolution_.load();
    for (size_t turn = 0; turn < rotations_applied_.size(); ++turn) {
      snapshot.rotations_applied[turn] = rotations_applied_[turn].load();
    }
    snapshot.layout_duration = snapshot_stage(layout_duration_);
    snapshot.tables_duration = snapshot_stage(tables_duration_);
    snapshot.figures_duration = snapshot_stage(figures_duration_);
    snapshot.encode_duration = snapshot_stage(encode_duration_);
    return snapshot;
  }

  size_t page_window() const { return options_.page_window; }
  bool captures_page_images() const { return options_.capture_page_images; }
  ModelPasses model_passes() const {
    const bool layout = region_detector_ != nullptr;
    return {.layout = layout,
            .table_structure = layout && table_structurer_ != nullptr,
            .figure_classification = layout && figure_classifier_ != nullptr};
  }

 private:
  // The page-image decision for one document: its own tuning when it says,
  // the server setting otherwise.
  bool captures_page_images(const OcrTuning& tuning) const {
    return tuning.capture_page_images.value_or(options_.capture_page_images);
  }

  bool captures_picture_images(const OcrTuning& tuning) const {
    return tuning.capture_picture_images.value_or(options_.capture_picture_images);
  }

  void stop() {
    documents_.close();
    {
      std::lock_guard<std::mutex> lock(reschedule_mutex_);
      stopping_ = true;
      pending_reschedules_.clear();
    }
    reschedule_changed_.notify_all();
    host_memory_.close();
    render_.close();
    inference_.close();
    assembly_.close();
    // An opener may sit in a backend's opening Probe; failing the
    // documents not yet open aborts those calls, so the join does not wait
    // out a backend's deadline.
    {
      std::vector<std::shared_ptr<Ticket::State>> active;
      {
        std::lock_guard<std::mutex> lock(active_mutex_);
        active.assign(active_requests_.begin(), active_requests_.end());
      }
      for (const auto& request : active) {
        bool opening = false;
        {
          std::lock_guard<std::mutex> lock(request->schedule_mutex);
          opening = request->total_pages == 0;
        }
        if (opening) {
          request->fail(std::make_exception_ptr(SchedulerShuttingDown("Scheduler is shutting down")));
        }
      }
    }
    for (auto& opener : openers_) {
      if (opener.joinable()) opener.join();
    }
    if (rescheduler_.joinable()) rescheduler_.join();
    for (auto& worker : render_workers_) {
      if (worker.joinable()) worker.join();
    }
    for (auto& worker : inference_workers_) {
      if (worker.joinable()) worker.join();
    }
    layout_helpers_.stop();
    for (auto& worker : assembly_workers_) {
      if (worker.joinable()) worker.join();
    }
    // No workers remain: settle anything still in flight so a caller waiting on
    // on_finish is not left hanging by a shutdown.
    std::vector<std::shared_ptr<Ticket::State>> abandoned;
    {
      std::lock_guard<std::mutex> lock(active_mutex_);
      abandoned.assign(active_requests_.begin(), active_requests_.end());
    }
    for (const auto& request : abandoned) {
      request->fail(std::make_exception_ptr(SchedulerShuttingDown("Scheduler is shutting down")));
      finish_request(request);
    }
  }

  void finish_request(const std::shared_ptr<Ticket::State>& request) {
    if (!request->finish_called.exchange(true)) {
      // Hold a reference of our own: the registry may own the last one.
      const std::shared_ptr<Ticket::State> owned = request;
      {
        std::lock_guard<std::mutex> lock(active_mutex_);
        active_requests_.erase(owned);
      }
      active_documents_.fetch_sub(1);
      owned->callbacks.on_finish(owned->get_failure());
    }
  }

  void queue_reschedule(std::shared_ptr<Ticket::State> request) {
    if (request->finish_called.load() || request->reschedule_pending.exchange(true)) return;
    {
      std::lock_guard<std::mutex> lock(reschedule_mutex_);
      if (stopping_) return;
      pending_reschedules_.push_back(std::move(request));
    }
    reschedule_changed_.notify_one();
  }

  void schedule_pages(const std::shared_ptr<Ticket::State>& request) {
    int cancelled_pages = 0;
    {
      std::lock_guard<std::mutex> lock(request->schedule_mutex);
      if (!request->source || request->total_pages <= 0) return;
      if (request->cancelled.load()) {
        if (request->next_page_to_schedule <= request->total_pages) {
          cancelled_pages = request->total_pages - request->next_page_to_schedule + 1;
          request->next_page_to_schedule = request->total_pages + 1;
        }
      } else {
        while (request->available_slots > 0 &&
               request->next_page_to_schedule <= request->total_pages) {
          auto page = std::make_shared<PageJob>();
          page->source = request->source;
          page->request = request;
          page->page_number = request->next_page_to_schedule;
          page->scheduled_at = std::chrono::steady_clock::now();
          // A full render queue parks this document until a render worker
          // dequeues.  The old code slept on the single scheduler thread, which
          // stalled every other document behind one saturated one.
          if (!render_.try_push(std::move(page),
                                [this, request] { queue_reschedule(request); })) {
            break;
          }
          ++request->next_page_to_schedule;
          --request->available_slots;
        }
      }
    }
    if (cancelled_pages > 0) {
      pages_cancelled_.fetch_add(static_cast<uint64_t>(cancelled_pages));
      if (request->remaining_pages.fetch_sub(cancelled_pages) == cancelled_pages) {
        finish_request(request);
      }
    }
  }

  void reschedule_requests() {
    while (true) {
      std::shared_ptr<Ticket::State> request;
      {
        std::unique_lock<std::mutex> lock(reschedule_mutex_);
        reschedule_changed_.wait(lock, [this] { return stopping_ || !pending_reschedules_.empty(); });
        if (stopping_) return;
        request = std::move(pending_reschedules_.front());
        pending_reschedules_.pop_front();
      }
      request->reschedule_pending.store(false);
      schedule_pages(request);
    }
  }

  void record_page_latency(std::chrono::steady_clock::time_point scheduled_at) {
    const auto elapsed = std::chrono::steady_clock::now() - scheduled_at;
    const auto elapsed_ms =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
    latency_sum_ns_.fetch_add(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()));
    size_t bucket = 0;
    while (bucket < kPageLatencyBoundsMs.size() && elapsed_ms > kPageLatencyBoundsMs[bucket]) {
      ++bucket;
    }
    latency_buckets_[bucket].fetch_add(1);
  }

  struct AtomicStageHistogram {
    std::array<std::atomic<uint64_t>, kStageDurationBoundsMs.size() + 1> buckets{};
    std::atomic<uint64_t> sum_ns{0};
  };

  static StageHistogram snapshot_stage(const AtomicStageHistogram& source) {
    StageHistogram out;
    for (size_t bucket = 0; bucket < source.buckets.size(); ++bucket) {
      out.buckets[bucket] = source.buckets[bucket].load();
    }
    out.sum_ns = source.sum_ns.load();
    return out;
  }

  static void observe_stage(AtomicStageHistogram& sink, double duration_ms) {
    const uint64_t duration_ns =
        duration_ms <= 0.0 ? 0 : static_cast<uint64_t>(duration_ms * 1'000'000.0);
    sink.sum_ns.fetch_add(duration_ns);
    size_t bucket = 0;
    const uint64_t duration_ms_u =
        duration_ms <= 0.0 ? 0 : static_cast<uint64_t>(duration_ms);
    while (bucket < kStageDurationBoundsMs.size() && duration_ms_u > kStageDurationBoundsMs[bucket]) {
      ++bucket;
    }
    sink.buckets[bucket].fetch_add(1);
  }

  void record_stage_timings(const PageJob::Timings& timings) {
    observe_stage(layout_duration_, timings.layout_ms);
    observe_stage(tables_duration_, timings.tables_ms);
    observe_stage(figures_duration_, timings.figures_ms);
    observe_stage(encode_duration_, timings.encode_ms);
  }

  // Counts one page's orientation recovery and, under GRPARSE_DATA_LOG=on,
  // prints what it tried and kept.
  void record_orientation(int page_number, const OrientationOutcome& outcome) {
    if (outcome.passes == 0) return;
    pages_rerecognized_.fetch_add(1);
    rerecognition_passes_.fetch_add(static_cast<uint64_t>(outcome.passes));
    for (size_t turn = 0; turn < kRotationDegrees.size(); ++turn) {
      if (kRotationDegrees[turn] == outcome.degrees) rotations_applied_[turn].fetch_add(1);
    }
    if (!data_log_enabled()) return;
    std::string tried;
    for (const int degrees : outcome.tried) {
      if (!tried.empty()) tried += '/';
      tried += std::to_string(degrees);
    }
    data_log(std::format("page {} orientation: re-read at {} degrees, kept {} (mean confidence "
                         "{:.2f} -> {:.2f})",
                         page_number, tried, outcome.degrees, outcome.first_confidence,
                         outcome.kept_confidence));
  }

  void complete_page(const std::shared_ptr<PageJob>& page, PageOutcome outcome) {
    if (outcome == PageOutcome::kCancelled) pages_cancelled_.fetch_add(1);
    if (page->request->cancelled.load()) queue_reschedule(page->request);
    if (page->request->remaining_pages.fetch_sub(1) == 1) finish_request(page->request);
  }

  // One GRPARSE_PAGE_TIMINGS line for a delivered page.
  static void log_page_timings(const PageJob& page, Clock::time_point delivered) {
    const auto& t = page.timings;
    std::println(
        "gRParse page timing: document={} page={}/{} total_ms={:.1f} render_wait_ms={:.1f} "
        "digital_ms={:.1f} render_ms={:.1f} inference_wait_ms={:.1f} ocr_ms={:.1f} "
        "orientation_ms={:.1f} orientation_passes={} layout_ms={:.1f} tables_ms={:.1f} "
        "figures_ms={:.1f} encode_ms={:.1f} assembly_wait_ms={:.1f} deliver_ms={:.1f} lines={} "
        "regions={} tables={} figures={}",
        page.request->serial, page.page_number, page.request->total_pages,
        ms_between(page.scheduled_at, delivered), ms_between(page.scheduled_at, t.render_started),
        t.digital_ms, t.render_ms, ms_between(t.inference_queued, t.inference_started), t.ocr_ms,
        t.orientation_ms, t.orientation_passes, t.layout_ms, t.tables_ms, t.figures_ms,
        t.encode_ms, ms_between(t.assembly_queued, t.assembly_started), t.deliver_ms, t.lines,
        t.regions, t.tables, t.figures);
  }

  void enqueue_assembly(const std::shared_ptr<PageJob>& page, std::shared_ptr<OcrPage> result) {
    page->timings.assembly_queued = Clock::now();
    page->timings.lines = result->lines.size();
    if (!assembly_.push(AssemblyJob{page, std::move(result)})) {
      page->request->fail(std::make_exception_ptr(std::runtime_error("Assembly queue closed")));
      complete_page(page, PageOutcome::kFailed);
    }
  }

  void coordinate() {
    DocumentJob document;
    while (documents_.pop(&document)) {
      if (document.request->cancelled.load()) {
        finish_request(document.request);
        continue;
      }
      try {
        // The per-document tuning resolves here: 0 means the scheduler
        // default, anything else reaches the source untouched.
        const double render_dpi = document.request->tuning.render_dpi > 0.0
                                      ? document.request->tuning.render_dpi
                                      : kDefaultRenderDpi;
        auto source = source_factory_(document.bytes, document.pdf, render_dpi,
                                      document.request->tuning.sha256_hex);
        if (!source) throw InvalidDocument("Document source could not be opened");
        source->set_deadline(document.request->tuning.deadline);
        source->set_passwords(document.request->tuning.passwords);
        // Published before the first backend call, so a cancel that lands
        // while the document opens aborts the opening Probe instead of
        // waiting it out.
        {
          std::lock_guard<std::mutex> lock(document.request->schedule_mutex);
          document.request->source = source;
          const auto& tuning = document.request->tuning;
          document.request->ocr_renderer = make_ocr_rect_renderer(
              source_factory_, document.bytes, document.pdf, render_dpi, options_.ocr_image_dpi,
              tuning.sha256_hex, tuning.deadline, tuning.passwords);
        }
        if (document.request->cancelled.load()) source->cancel();
        const int pages = source->page_count();
        if (pages <= 0) throw InvalidDocument("Document does not contain a page");
        // Docling page_range: inclusive 1-indexed span. Clamp the end to the
        // document; reject an empty or inverted span and a start past the end.
        int first_page = 1;
        int last_page = pages;
        if (document.request->tuning.page_range.has_value()) {
          first_page = document.request->tuning.page_range->first;
          last_page = document.request->tuning.page_range->second;
          if (first_page < 1 || last_page < first_page) {
            throw InvalidDocument("page_range must be a 1-indexed inclusive span");
          }
          if (first_page > pages) {
            throw InvalidDocument("page_range start is past the end of the document");
          }
          if (last_page > pages) last_page = pages;
        }
        const int page_count = last_page - first_page + 1;
        document.request->remaining_pages.store(page_count);
        {
          std::lock_guard<std::mutex> lock(document.request->schedule_mutex);
          document.request->total_pages = last_page;
          document.request->next_page_to_schedule = first_page;
          document.request->available_slots = document.request->page_window;
        }
        // Callers wait on the number of pages that will arrive, not the last
        // page index (which may be higher when the span does not start at 1).
        document.request->callbacks.on_document(page_count);
        queue_reschedule(document.request);
      } catch (...) {
        document.request->fail(std::current_exception());
        if (document.request->remaining_pages.load() == 0) {
          finish_request(document.request);
        } else {
          queue_reschedule(document.request);
        }
      }
      // Release the request and its bytes before blocking on the next document.
      document = DocumentJob{};
    }
  }

  void render_pages() {
    std::shared_ptr<PageJob> page;
    while (render_.pop(&page)) {
      page->timings.render_started = Clock::now();
      if (page->request->cancelled.load()) {
        complete_page(page, PageOutcome::kCancelled);
        page.reset();
        continue;
      }
      const OcrTuning::Mode mode = page->request->tuning.mode;
      // The pdf inspector's page set, when the document was routed by
      // classification: in kSelective mode it replaces the embedded-layer
      // coverage heuristic with the inspector's answer.
      const bool inspector_routed =
          mode == OcrTuning::Mode::kSelective && !page->request->tuning.ocr_pages.empty();
      try {
        page->memory = host_memory_.admit([&] { return page->request->cancelled.load(); },
                                          page->source->page_pixels(page->page_number),
                                          page->request->raster_origin);
        if (!page->memory.has_value()) {
          if (!page->request->cancelled.load()) {
            page->request->fail(std::make_exception_ptr(SchedulerShuttingDown("Scheduler is shutting down")));
          }
          complete_page(page, PageOutcome::kCancelled);
          page.reset();
          continue;
        }
        std::optional<OcrPage> digital;
        // Forced recognition never reads the embedded layer: dropping the
        // seed here is what makes the recognized text replace it instead of
        // merging with it.
        if (reads_text_layer(page->request->tuning, page->page_number)) {
          const BusyTimer timer(render_busy_ns_);
          const StageTimer stage(page->timings.digital_ms);
          digital = page->source->extract_digital_page(page->page_number);
        }
        const bool named = settle_named_page(page->request->tuning, page->page_number, &digital);
        if (digital.has_value()) {
          pages_read_digitally_.fetch_add(1);
          // A page the embedded layer settles needs no raster for OCR, but
          // layout and page previews both need pixels; either keeps the page
          // on the raster path.  kOff settles for the embedded layer whether
          // or not it is complete; kSelective settles only on full coverage.
          // An inspector-routed document settles every page the inspector
          // did not name, whatever the coverage heuristic would have said.
          const bool embedded_settles =
              inspector_routed
                  ? !named && !digital->text_layer_unreadable
                  : mode == OcrTuning::Mode::kOff || digital->skip_ocr;
          // Characters of the layer with no text are read from the raster.
          const bool reads_characters = mode == OcrTuning::Mode::kSelective &&
                                        !digital->unmapped_characters.empty();
          if (embedded_settles && !reads_characters && region_detector_ == nullptr &&
              !captures_page_images(page->request->tuning)) {
            // The text layer was this page's last read from its source.
            digital->source_warnings = page->source->page_warnings(page->page_number);
            enqueue_assembly(page, std::make_shared<OcrPage>(std::move(*digital)));
            page.reset();
            continue;
          }
        }
        // Inspector-routed pages recognize exactly the named set; a page the
        // inspector called text-bearing but the PDF backend reads as
        // layerless still recognizes, because an empty page is a worse
        // answer than the two extractors disagreeing.  Otherwise the mode
        // decides as always.
        const bool run_ocr =
            inspector_routed
                ? named || !digital.has_value() ||
                      digital->text_layer_unreadable
                : mode == OcrTuning::Mode::kForce ||
                      (mode == OcrTuning::Mode::kSelective &&
                       !(digital.has_value() && digital->skip_ocr));

        cv::Mat image;
        {
          const BusyTimer timer(render_busy_ns_);
          const StageTimer stage(page->timings.render_ms);
          image = page->source->render_page(page->page_number);
        }
        // Asked once the page's last read from its source is done, and
        // whether or not its text layer was read: a source can have learned
        // something on the render (a consensus backend taken out after its
        // renders kept failing), and forced recognition reads no text layer
        // yet must still hear what the source went without from its open on.
        page->source_warnings = page->source->page_warnings(page->page_number);
        pages_rendered_.fetch_add(1);
        if (page->request->cancelled.load()) {
          complete_page(page, PageOutcome::kCancelled);
          page.reset();
          continue;
        }
        InferenceJob job{page, std::move(image), std::move(digital), run_ocr};
        page->timings.inference_queued = Clock::now();
        if (!inference_.push(std::move(job))) {
          page->request->fail(std::make_exception_ptr(std::runtime_error("Inference queue closed")));
          complete_page(page, PageOutcome::kFailed);
        }
      } catch (...) {
        page->request->fail(std::current_exception());
        complete_page(page, PageOutcome::kFailed);
      }
      page.reset();
    }
  }

  void recognize_pages() {
    InferenceJob job;
    while (inference_.pop(&job)) {
      auto& timings = job.page->timings;
      timings.inference_started = Clock::now();
      if (job.page->request->cancelled.load()) {
        complete_page(job.page, PageOutcome::kCancelled);
        job = InferenceJob{};
        continue;
      }
      try {
        std::shared_ptr<OcrPage> result;
        {
          const BusyTimer timer(inference_busy_ns_);
          // Recognition runs first: its read decides whether the raster was
          // fed in turned, and every device call after it (layout, table
          // crops, figure crops, the preview) must see the upright raster.
          // A page with a digital text layer is upright by construction, so
          // layout can start beside OCR.
          OcrPage assembled;
          const bool settled_by_text_layer = !job.run_ocr && job.digital_seed.has_value();
          const bool digital_layer =
              job.digital_seed.has_value() && !job.digital_seed->lines.empty();
          // The page's printed rules outlive the text layer they came with:
          // a layer that recognition replaces or completes leaves the rules
          // where the page prints them.
          PrintedRules printed_rules;
          if (job.digital_seed.has_value()) {
            printed_rules = std::move(job.digital_seed->printed_rules);
          }
          std::future<std::pair<std::vector<LayoutRegion>, double>> layout_future;
          const bool overlap_layout =
              job.run_ocr && digital_layer && region_detector_ != nullptr;
          if (overlap_layout) {
            layout_future = layout_helpers_.submit([this, image = job.image] {
              const auto started = Clock::now();
              auto regions = region_detector_->detect_regions(image);
              return std::pair<std::vector<LayoutRegion>, double>{
                  std::move(regions), ms_between(started, Clock::now())};
            });
          }
          try {
          if (job.run_ocr) {
            OcrPage ocr;
            {
              const StageTimer stage(timings.ocr_ms);
              ocr = recognizer_.extract_page(job.image);
            }
            pages_recognized_.fetch_add(1);
            // A page with a digital layer is upright by construction (the
            // source applied its own rotation), so only layerless pages are
            // candidates for a turn.
            if (!digital_layer) {
              const auto detect = job.page->request->tuning.detect_orientation;
              // Unset or true: keep today's recovery. Explicit false skips it
              // (RapidOCR detect_orientation=false).
              if (!detect.has_value() || *detect) {
                OrientationOutcome outcome;
                {
                  const StageTimer stage(timings.orientation_ms);
                  auto orientation = options_.orientation;
                  if (detect.has_value()) orientation.enabled = *detect;
                  outcome = recover_orientation(recognizer_, orientation, &job.image, &ocr);
                }
                timings.orientation_passes = outcome.passes;
                record_orientation(job.page->page_number, outcome);
              }
            }
            if (digital_layer) {
              // replace_broken_text_layer: the embedded layer is incomplete
              // (we only OCR when skip_ocr is false), so drop it and keep the
              // OCR read alone, matching docling's broken-layer replacement.
              // A layer with no text for many of its characters still merges:
              // the rest of a page of formulas is exact. A layer of wrong
              // words never gets here (page_layer_route.h).
              if (job.page->request->tuning.replace_broken_text_layer) {
                assembled = std::move(ocr);
                assembled.text_layer_replaced = true;
              } else {
                assembled = merge_digital_and_ocr(std::move(*job.digital_seed), std::move(ocr));
              }
            } else {
              assembled = std::move(ocr);
            }
          } else if (job.digital_seed.has_value()) {
            // The embedded layer settles the page: the raster existed only
            // for layout or the preview.
            assembled = std::move(*job.digital_seed);
          } else {
            // Recognition is off and the page has no embedded layer: it
            // assembles empty at raster size, so layout regions still land
            // in a real coordinate space.
            assembled.width = job.image.cols;
            assembled.height = job.image.rows;
          }
          assembled.printed_rules = std::move(printed_rules);

          std::vector<LayoutRegion> regions;
          std::string layout_model;
          if (region_detector_ != nullptr) {
            if (layout_future.valid()) {
              auto detected = layout_future.get();
              regions = std::move(detected.first);
              timings.layout_ms = detected.second;
            } else {
              const StageTimer stage(timings.layout_ms);
              regions = region_detector_->detect_regions(job.image);
            }
            layout_model = region_detector_->model_name();
            // Settle overlapping detections before the table and figure
            // passes, so a duplicate table or a page-sized picture costs no
            // structure or classifier call.
            resolve_region_overlaps(regions, assembled.lines, job.image.cols, job.image.rows);
            pages_layout_labelled_.fetch_add(1);
          }
          // A digital page settled by its text layer still has words that
          // live only in its rasters (a chart's axes drawn into the image, a
          // screenshot, a scanned checklist). The reference OCRs every layout
          // cluster over a bitmap; here the picture regions and the PDF's own
          // image placements are read (ocr_image_regions.h), and their lines
          // join the page where the text layer has none (add_region_read).
          // Selective mode only: kOff means no recognition, and a page that
          // already ran OCR read its pictures with the rest.
          if (settled_by_text_layer &&
              job.page->request->tuning.mode == OcrTuning::Mode::kSelective) {
            const auto rects = ocr_image_rects(regions, assembled.image_placements, assembled.lines, job.image.cols,
                                               job.image.rows, kMinPictureReadSide);
            // Rectangles read sharper from a second render at the OCR DPI
            // when one is configured; the page raster otherwise.
            const auto& renderer = job.page->request->ocr_renderer;
            std::string sharp_failure;
            const cv::Mat sharp = rects.empty() || !renderer
                                      ? cv::Mat()
                                      : renderer->render(job.page->page_number, &sharp_failure);
            // A sharper render that was configured and failed leaves the
            // rectangles to the page raster, where small text reads worse
            // or not at all. The page and the pictures read that way keep
            // the fact, and assembly reports it, so the weaker read never
            // passes for the configured one.
            if (!sharp_failure.empty()) {
              pages_picture_ocr_at_page_resolution_.fetch_add(1);
              assembled.sharper_render_failure =
                  OcrPage::SharperRenderFailure{std::move(sharp_failure), rects.size()};
              for (auto& region : regions) {
                region.read_at_page_resolution = read_as_picture(
                    region, job.image.cols, job.image.rows, kMinPictureReadSide);
              }
            }
            for (const cv::Rect& roi : rects) {
              const StageTimer stage(timings.ocr_ms);
              if (sharp.empty()) {
                add_region_read(&assembled, recognizer_.extract_page(job.image(roi)), roi.x, roi.y);
                continue;
              }
              const cv::Rect fine = scaled_rect(roi, renderer->scale(), sharp.size());
              if (fine.empty()) continue;
              OcrPage read = recognizer_.extract_page(sharp(fine));
              scale_read(&read, renderer->scale());
              add_region_read(&assembled, std::move(read), roi.x, roi.y);
            }
            if (!assembled.unmapped_characters.empty()) {
              const StageTimer stage(timings.ocr_ms);
              const size_t unread = read_unmapped_characters(
                  &assembled, job.image, [this](const cv::Mat& crop) { return recognizer_.extract_page(crop); },
                  unmapped_options().min_confidence);
              if (auto warning = unread_characters_warning(unread, assembled.unmapped_characters.size(),
                                                           job.page->page_number)) {
                job.page->source_warnings.push_back(std::move(*warning));
              }
            }
          }
          settle_lone_cjk_marks(job.image, &assembled.lines, &regions);
          // Structure runs on table crops only, grouped with the other device
          // calls while the raster is alive; cells shift into page coordinates
          // so assembly and text binding share one space. Docling
          // do_table_structure=false skips this pass for the document.
          const bool run_tables =
              table_structurer_ != nullptr &&
              job.page->request->tuning.do_table_structure.value_or(true);
          for (const auto& region : regions) {
            if (region.label == "table") ++timings.tables;
            if (region.label == "picture") ++timings.figures;
          }
          timings.regions = regions.size();
          if (run_tables) {
            const StageTimer stage(timings.tables_ms);
            std::vector<cv::Mat> crops;
            std::vector<cv::Rect> rois;
            std::vector<LayoutRegion*> tables;
            for (auto& region : regions) {
              if (region.label != "table") continue;
              const cv::Rect roi = clip_region(region, job.image.cols, job.image.rows);
              if (roi.empty()) continue;
              crops.push_back(job.image(roi));
              rois.push_back(roi);
              tables.push_back(&region);
            }
            if (!crops.empty()) {
              std::vector<TableStructure> structures = table_structurer_->recognize(crops);
              if (structures.size() != tables.size()) {
                throw std::runtime_error("Table structure batch size mismatch");
              }
              for (size_t index = 0; index < tables.size(); ++index) {
                LayoutRegion& region = *tables[index];
                const cv::Rect& roi = rois[index];
                TableStructure& structure = structures[index];
                tables_structured_.fetch_add(1);
                region.structured_cells = std::move(structure.cells);
                if (!region.structured_cells.empty()) region.structure_score = structure.score;
                for (auto& cell : region.structured_cells) {
                  cell.left += roi.x;
                  cell.right += roi.x;
                  cell.top += roi.y;
                  cell.bottom += roi.y;
                }
                if (structure.truncated) {
                  // The cut is kept on the region before the rows under it
                  // are built from the page's lines: assembly reports it, and
                  // the cells past it are not the model's.
                  region.structure_cut = region.structured_cells.size();
                  extend_truncated_table(region, assembled.lines);
                }
                // A table the page draws with rules reads through them: the
                // printed grid replaces the model's cells, which stay only
                // where the rules frame groups of rows or columns.
                if (auto ruled = ruled_table_cells(assembled, region); ruled.has_value()) {
                  region.structured_cells = std::move(*ruled);
                  region.structure_score.reset();
                  region.structure_cut.reset();
                }
              }
            }
          }
          // Classification also runs on picture crops only, same grouping.
          // Docling do_picture_classification=false skips this pass.
          const bool run_figures =
              figure_classifier_ != nullptr &&
              job.page->request->tuning.do_picture_classification.value_or(true);
          if (run_figures) {
            const StageTimer stage(timings.figures_ms);
            std::vector<cv::Mat> crops;
            std::vector<LayoutRegion*> pictures;
            for (auto& region : regions) {
              if (region.label != "picture") continue;
              const cv::Mat crop = crop_region(job.image, region);
              if (crop.empty()) continue;
              crops.push_back(crop);
              pictures.push_back(&region);
            }
            if (!crops.empty()) {
              auto classes = figure_classifier_->classify(crops);
              if (classes.size() != pictures.size()) {
                throw std::runtime_error("Figure classification batch size mismatch");
              }
              for (size_t index = 0; index < pictures.size(); ++index) {
                pictures[index]->figure_classes = std::move(classes[index]);
                figures_classified_.fetch_add(1);
              }
            }
          }
          // Clone only the picture crops and the downscaled preview; the
          // full raster drops here. PNG encode and barcode decode run in
          // assembly, off the inference worker (B5: crops outlive the
          // inference stage, the page raster does not).
          const bool capture_pictures = captures_picture_images(job.page->request->tuning);
          if (!job.image.empty()) {
            for (auto& region : regions) {
              if (region.label != "picture") continue;
              const bool decode =
                  options_.barcode_mode == BarcodeMode::kAll ||
                  (options_.barcode_mode == BarcodeMode::kClassTriggered && barcode_class(region));
              if (!capture_pictures && !decode) continue;
              const cv::Mat crop = crop_region(job.image, region);
              if (crop.empty()) continue;
              region.pending_crop = crop.clone();
            }
          }
          if (captures_page_images(job.page->request->tuning) && !job.image.empty()) {
            assembled.pending_preview = preview_of(job.image).clone();
          }
          job.image.release();
          assembled.regions = std::move(regions);
          assembled.layout_model = std::move(layout_model);
          assembled.source_warnings = std::move(job.page->source_warnings);
          result = std::make_shared<OcrPage>(std::move(assembled));
          } catch (...) {
            if (layout_future.valid()) layout_future.wait();
            throw;
          }
        }
        enqueue_assembly(job.page, std::move(result));
      } catch (...) {
        job.page->request->fail(std::current_exception());
        complete_page(job.page, PageOutcome::kFailed);
      }
      job = InferenceJob{};
    }
  }

  void assemble_pages() {
    AssemblyJob job;
    while (assembly_.pop(&job)) {
      if (job.page->request->cancelled.load()) {
        complete_page(job.page, PageOutcome::kCancelled);
        job = AssemblyJob{};
        continue;
      }
      job.page->timings.assembly_started = Clock::now();
      try {
        DeliveryResult delivery = DeliveryResult::kCancelled;
        {
          const BusyTimer timer(assembly_busy_ns_);
          encode_assembled_page(*job.page, *job.result);
          const StageTimer stage(job.page->timings.deliver_ms);
          delivery =
              job.page->request->callbacks.on_page(job.page->page_number, std::move(job.result));
        }
        if (delivery == DeliveryResult::kAcceptedAndRelease) {
          Ticket::State::release_slots(job.page->request, 1);
        }
        if (delivery == DeliveryResult::kCancelled) {
          job.page->request->cancel();
          complete_page(job.page, PageOutcome::kCancelled);
        } else {
          record_page_latency(job.page->scheduled_at);
          record_stage_timings(job.page->timings);
          if (page_timings_enabled()) log_page_timings(*job.page, Clock::now());
          complete_page(job.page, PageOutcome::kCompleted);
        }
      } catch (...) {
        job.page->request->fail(std::current_exception());
        complete_page(job.page, PageOutcome::kFailed);
      }
      job = AssemblyJob{};
    }
  }

  void encode_assembled_page(PageJob& page, OcrPage& assembled) {
    if (options_.before_assembly_encode) options_.before_assembly_encode();
    const StageTimer stage(page.timings.encode_ms);
    const bool capture_pictures = captures_picture_images(page.request->tuning);
    const double scale = page.request->tuning.images_scale.value_or(1.0);
    for (auto& region : assembled.regions) {
      if (region.pending_crop.empty()) continue;
      if (capture_pictures) {
        cv::Mat crop = region.pending_crop;
        if (scale > 0.0 && std::fabs(scale - 1.0) > 1e-9) {
          cv::Mat resized;
          cv::resize(crop, resized, cv::Size(), scale, scale, cv::INTER_AREA);
          crop = std::move(resized);
        }
        cv::imencode(".png", crop, region.image_png, kPngEncodeParams);
      }
      if (options_.barcode_mode != BarcodeMode::kOff) {
        const bool decode = options_.barcode_mode == BarcodeMode::kAll ||
                            (options_.barcode_mode == BarcodeMode::kClassTriggered &&
                             barcode_class(region));
        if (decode) {
          region.barcodes = decode_barcodes(region.pending_crop);
          barcodes_decoded_.fetch_add(region.barcodes.size());
        }
      }
      region.pending_crop.release();
    }
    if (!assembled.pending_preview.empty()) {
      cv::imencode(".png", assembled.pending_preview, assembled.preview_png, kPngEncodeParams);
      assembled.pending_preview.release();
    }
  }

  PageRecognizer& recognizer_;
  RegionDetector* region_detector_;
  TableStructurer* table_structurer_;
  FigureClassifierBase* figure_classifier_;
  Options options_;
  PageSourceFactory source_factory_;
  // Ahead of the queues: the pages they hold give their shares back to it.
  HostMemoryGate host_memory_;
  BoundedQueue<DocumentJob> documents_;
  BoundedQueue<std::shared_ptr<PageJob>> render_;
  BoundedQueue<InferenceJob> inference_;
  BoundedQueue<AssemblyJob> assembly_;
  // Open documents (the source factory and its first backend calls), off
  // the rescheduler thread that schedules every request's pages, so a slow
  // backend open holds one opener and stalls nobody else.
  std::vector<std::thread> openers_;
  std::thread rescheduler_;
  std::vector<std::thread> render_workers_;
  std::vector<std::thread> inference_workers_;
  std::vector<std::thread> assembly_workers_;
  HelperPool layout_helpers_;
  std::mutex reschedule_mutex_;
  std::condition_variable reschedule_changed_;
  std::deque<std::shared_ptr<Ticket::State>> pending_reschedules_;
  std::atomic<uint64_t> next_serial_{0};
  bool stopping_ = false;
  mutable std::mutex active_mutex_;
  std::unordered_set<std::shared_ptr<Ticket::State>> active_requests_;
  std::atomic<size_t> active_documents_{0};
  std::atomic<uint64_t> documents_submitted_{0};
  std::atomic<uint64_t> documents_rejected_{0};
  std::atomic<uint64_t> pages_rendered_{0};
  std::atomic<uint64_t> pages_read_digitally_{0};
  std::atomic<uint64_t> pages_recognized_{0};
  std::atomic<uint64_t> pages_layout_labelled_{0};
  std::atomic<uint64_t> tables_structured_{0};
  std::atomic<uint64_t> figures_classified_{0};
  std::atomic<uint64_t> barcodes_decoded_{0};
  std::atomic<uint64_t> pages_cancelled_{0};
  std::atomic<uint64_t> render_busy_ns_{0};
  std::atomic<uint64_t> inference_busy_ns_{0};
  std::atomic<uint64_t> assembly_busy_ns_{0};
  std::array<std::atomic<uint64_t>, kPageLatencyBoundsMs.size() + 1> latency_buckets_{};
  std::atomic<uint64_t> latency_sum_ns_{0};
  std::atomic<uint64_t> pages_rerecognized_{0};
  std::atomic<uint64_t> rerecognition_passes_{0};
  std::array<std::atomic<uint64_t>, kRotationDegrees.size()> rotations_applied_{};
  std::atomic<uint64_t> pages_picture_ocr_at_page_resolution_{0};
  AtomicStageHistogram layout_duration_;
  AtomicStageHistogram tables_duration_;
  AtomicStageHistogram figures_duration_;
  AtomicStageHistogram encode_duration_;
};

PageScheduler::Ticket::Ticket(std::weak_ptr<State> state) : state_(std::move(state)) {}

void PageScheduler::Ticket::cancel() const {
  if (const auto state = state_.lock()) {
    state->cancel();
    if (state->wake_scheduler) state->wake_scheduler(state);
  }
}

void PageScheduler::Ticket::release(size_t page_slots) const {
  if (const auto state = state_.lock()) State::release_slots(state, page_slots);
}

bool PageScheduler::Ticket::valid() const { return !state_.expired(); }

PageScheduler::PageScheduler(PageRecognizer& recognizer, Options options,
                             PageSourceFactory source_factory, RegionDetector* region_detector,
                             TableStructurer* table_structurer,
                             FigureClassifierBase* figure_classifier)
    : impl_(std::make_unique<Impl>(recognizer, options, std::move(source_factory),
                                   region_detector, table_structurer, figure_classifier)) {}

PageScheduler::~PageScheduler() = default;

PageScheduler::Ticket PageScheduler::submit(std::shared_ptr<const std::string> bytes, bool pdf,
                                            Callbacks callbacks) {
  return impl_->submit(std::move(bytes), pdf, OcrTuning{}, std::move(callbacks));
}

PageScheduler::Ticket PageScheduler::submit(std::shared_ptr<const std::string> bytes, bool pdf,
                                            OcrTuning tuning, Callbacks callbacks) {
  return impl_->submit(std::move(bytes), pdf, tuning, std::move(callbacks));
}

PageScheduler::Metrics PageScheduler::metrics() const { return impl_->metrics(); }

HostMemoryGate& PageScheduler::host_memory_gate() { return impl_->host_memory(); }

size_t PageScheduler::page_window() const { return impl_->page_window(); }
bool PageScheduler::captures_page_images() const { return impl_->captures_page_images(); }
PageScheduler::ModelPasses PageScheduler::model_passes() const { return impl_->model_passes(); }

}  // namespace grparse
