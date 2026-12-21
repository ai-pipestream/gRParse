#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>

#include "grparse/host_memory_gate.h"
#include "grparse/in_memory_document.h"
#include "grparse/figure_classifier.h"
#include "grparse/layout_engine.h"
#include "grparse/table_structure_engine.h"
#include "grparse/ocr_engine.h"
#include "grparse/ocr_types.h"
#include "grparse/orientation_recovery.h"

namespace grparse {

class SchedulerSaturated final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// The scheduler stopped with the document still in flight: the server is
// going away, which is UNAVAILABLE to a caller, not a full queue.
class SchedulerShuttingDown final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

class PageScheduler final {
 public:
  // What sends a figure crop through barcode decoding.  kClassTriggered
  // decodes only crops whose top figure class is bar_code or qr_code (so it
  // needs the classifier); kAll decodes every figure crop regardless.
  enum class BarcodeMode { kOff, kClassTriggered, kAll };

  struct Options {
    size_t document_queue_capacity = 8;
    size_t render_queue_capacity = 8;
    size_t inference_queue_capacity = 4;
    size_t assembly_queue_capacity = 8;
    size_t render_workers = 2;
    size_t inference_workers = 1;
    size_t assembly_workers = 2;
    size_t page_window = 4;
    size_t max_active_documents = 32;
    // PNG-encode figure crops onto their regions in the assembly stage,
    // after inference has cloned the crops and released the page raster.
    // Off by default: image bytes inflate every page event that has figures.
    bool capture_picture_images = false;
    // PNG-encode a downscaled preview of every page raster onto the page in
    // the assembly stage, so clients can paint boxes over the real page.
    // Forces rasterization of full-digital pages (like layout does).  Off by
    // default: previews add bytes to every page event.
    bool capture_page_images = false;
    // DPI the image rectangles of a text-layer page are OCRed at
    // (ocr_rect_render.h); the page raster and layout stay at the render DPI.
    // At or below the render DPI the rectangles are read from the page raster.
    double ocr_image_dpi = 0.0;
    // Decode barcode/QR payloads from figure crops in the assembly stage.
    BarcodeMode barcode_mode = BarcodeMode::kOff;
    // Orientation recovery for recognized pages (orientation_recovery.h):
    // a page whose first read says the raster was turned is re-read at the
    // turns the evidence names, at most once per turn, never when the page
    // has a digital text layer.
    OrientationOptions orientation = {};
    // Threads that open admitted documents: the source factory and, for a
    // PDF, the backend's opening Probe. A slow open holds one of them, and
    // the request's deadline and cancel reach it; pages of documents that
    // are already open keep being scheduled meanwhile.
    size_t open_workers = 4;
    // Holds pages back while the host is short of memory; off by default.
    HostMemoryOptions host_memory = {};
    // Test seam: invoked in assembly immediately before PNG encode and
    // barcode decode, after inference has released the page raster.
    // Production leaves this empty.
    std::function<void()> before_assembly_encode = {};
  };

  // Per-document recognition tuning, resolved by the caller from request
  // options.  kSelective is the default: a page whose embedded text layer is
  // complete skips recognition.  kOff never recognizes, so only the embedded
  // layer is read and a page without one assembles empty.  kForce recognizes
  // every page at full-page scope and the recognized text replaces the
  // embedded layer.
  struct OcrTuning {
    enum class Mode { kSelective, kForce, kOff };
    Mode mode = Mode::kSelective;
    // Rasterization DPI for this document's source; 0 keeps the scheduler
    // default (kDefaultRenderDpi).  Raster inputs are already pixels and
    // ignore it.
    double render_dpi = 0.0;
    // The pdf inspector's OCR page set: 1-indexed page numbers, matching the
    // scheduler's own page numbering, so the wire values pass straight
    // through.  Consulted in kSelective mode only: when non-empty it
    // replaces the embedded-layer coverage heuristic — exactly the listed
    // pages run recognition, and every other page trusts its embedded text
    // layer.  kForce and kOff ignore it: an explicit recognition override
    // outranks the classification.
    std::unordered_set<int> ocr_pages;
    // Pages whose embedded layer the inspector says holds the wrong
    // characters (broken font encodings): a subset of ocr_pages, and the
    // recognized text replaces their layer, as kForce does for every page.
    std::unordered_set<int> distrusted_layers;
    // The distrusted pages whose text still reads as language, so that only
    // some characters are bad. Their layer is kept when the PDF backend has
    // text for enough of its characters (page_layer_route.h).
    std::unordered_set<int> layers_to_check;
    // When true, a page whose embedded layer is incomplete (skip_ocr false)
    // is recognized and the OCR text replaces that layer instead of merging
    // with it. Complete pages (skip_ocr true) keep their embedded text.
    // Unset/false keeps the selective merge. Distinct from Mode::kForce.
    bool replace_broken_text_layer = false;
    // RapidOCR detect_orientation (slim 2.145.0). Unset keeps today's
    // orientation recovery policy; false skips recovery; true forces it on
    // layerless pages (same as today's on behaviour).
    std::optional<bool> detect_orientation;
    // Inclusive 1-indexed page span to process (Docling page_range). Unset
    // means every page. Original PDF page numbers are preserved on emitted
    // pages; only which pages run changes.
    std::optional<std::pair<int, int>> page_range;
    // Whether this document's pages carry a preview image
    // (OcrPage::preview_png). Unset defers to Options::capture_page_images;
    // a value overrides it for this document alone.
    std::optional<bool> capture_page_images;
    // Whether figure crops are PNG-encoded onto picture regions (Docling
    // include_images → generate_picture_images). Unset defers to
    // Options::capture_picture_images.
    std::optional<bool> capture_picture_images;
    // Scale applied when encoding picture crops (Docling images_scale).
    // 1.0 / unset leaves the crop at native raster size; other positive
    // values resize before PNG encode.
    std::optional<double> images_scale;
    // Whether table regions run structure recognition (Docling
    // do_table_structure). Unset keeps the scheduler default (run when a
    // TableStructurer is installed). false skips; true runs when available.
    std::optional<bool> do_table_structure;
    // Whether picture regions run classification (Docling
    // do_picture_classification). Unset keeps the scheduler default (run when
    // a FigureClassifier is installed). false skips; true runs when available.
    std::optional<bool> do_picture_classification;
    // The absolute ceiling of the call that asked for this document: no PDF
    // backend call made for it runs past it. max() means the call carried
    // none, and each backend call keeps its own cap.
    std::chrono::system_clock::time_point deadline = std::chrono::system_clock::time_point::max();
    // The call's candidate passwords for an encrypted PDF, handed to the
    // document's source before its opening backend call. Empty means none.
    DocumentPasswords passwords;
    // The lowercase hex SHA-256 of the submitted bytes when the caller
    // already computed it, handed to the source factory so the PDF source
    // does not read the whole document again to address its backend.
    // Empty means the source hashes the bytes itself.
    std::string sha256_hex;
  };

  // The optional model passes this scheduler runs, each true when its engine
  // was installed. A served deployment leaves one false only by its setting
  // (GRPARSE_LAYOUT, GRPARSE_TABLE_STRUCTURE or GRPARSE_FIGURE_CLASSES=off):
  // a model file that is missing stops startup. The parse surfaces read
  // this to say on each document which pass it went without, and to turn
  // down a request that asks for one by name (src/model_pass_report.h).
  struct ModelPasses {
    bool layout = false;
    bool table_structure = false;
    bool figure_classification = false;
  };

  enum class DeliveryResult { kAccepted, kAcceptedAndRelease, kCancelled };

  struct Callbacks {
    std::function<void(int total_pages)> on_document;
    std::function<DeliveryResult(int page_number, std::shared_ptr<const OcrPage> page)> on_page;
    std::function<void(std::exception_ptr failure)> on_finish;
  };

  // Upper bounds in milliseconds for Metrics::page_latency buckets; the last
  // bucket counts everything slower than the final bound.
  static constexpr std::array<uint64_t, 9> kPageLatencyBoundsMs = {25,   50,   100,  250, 500,
                                                                   1000, 2500, 5000, 10000};

  // The clockwise turns orientation recovery can keep; Metrics::rotations_applied
  // counts them in this order.
  static constexpr std::array<int, 3> kRotationDegrees = {90, 180, 270};

  // Upper bounds in milliseconds for per-page stage histograms
  // (layout, tables, figures, encode). The last bucket counts everything
  // slower than the final bound.
  static constexpr std::array<uint64_t, 12> kStageDurationBoundsMs = {
      10, 25, 50, 100, 250, 500, 1000, 2500, 5000, 10000, 30000, 60000};

  struct StageHistogram {
    std::array<uint64_t, kStageDurationBoundsMs.size() + 1> buckets = {};
    uint64_t sum_ns = 0;
  };

  struct Metrics {
    uint64_t documents_submitted = 0;
    uint64_t documents_rejected = 0;
    uint64_t pages_rendered = 0;
    uint64_t pages_read_digitally = 0;
    uint64_t pages_recognized = 0;
    // Pages that went through layout region detection.
    uint64_t pages_layout_labelled = 0;
    // Table regions that went through structure recognition.
    uint64_t tables_structured = 0;
    // Figure regions that went through classification.
    uint64_t figures_classified = 0;
    // Barcode payloads decoded from figure crops.
    uint64_t barcodes_decoded = 0;
    uint64_t pages_cancelled = 0;
    size_t documents_queued = 0;
    size_t pages_waiting_for_render = 0;
    size_t pages_waiting_for_inference = 0;
    size_t pages_waiting_for_assembly = 0;
    // Cumulative nanoseconds each stage's workers spent doing page work (not
    // blocked on queues).  Divide the delta between two samples by the sample
    // interval times the stage's worker count for a busy fraction; render and
    // inference both being busy is the anti-seesaw overlap made measurable.
    uint64_t render_busy_ns = 0;
    uint64_t inference_busy_ns = 0;
    uint64_t assembly_busy_ns = 0;
    // Completed pages by schedule-to-delivered latency, kPageLatencyBoundsMs
    // bucket bounds plus one overflow bucket.
    std::array<uint64_t, kPageLatencyBoundsMs.size() + 1> page_latency = {};
    // Summed schedule-to-delivered latency of those pages, the histogram's
    // _sum series.
    uint64_t page_latency_ns = 0;
    // Pages read more than once to recover their orientation, the extra
    // recognition passes that cost, and the turns kept, by kRotationDegrees
    // index.  A page counts in pages_rerecognized whether or not a turn won.
    uint64_t pages_rerecognized = 0;
    uint64_t rerecognition_passes = 0;
    std::array<uint64_t, kRotationDegrees.size()> rotations_applied = {};
    // Pages whose image areas were read from the page raster because the
    // sharper render at Options::ocr_image_dpi failed. Each is also a typed
    // warning on its document; this is the same loss, seen across documents.
    uint64_t pages_picture_ocr_at_page_resolution = 0;
    // Pages that waited for host memory and then ran, and pages that failed
    // because none came back in time (HostMemoryGate::Counts).
    uint64_t pages_waited_for_host_memory = 0;
    uint64_t pages_without_host_memory = 0;
    // Per-page stage durations of completed pages.
    StageHistogram layout_duration = {};
    StageHistogram tables_duration = {};
    StageHistogram figures_duration = {};
    StageHistogram encode_duration = {};
  };

  class Ticket {
   public:
    Ticket() = default;
    void cancel() const;
    void release(size_t page_slots = 1) const;
    bool valid() const;

   private:
    struct State;
    friend class PageScheduler;
    explicit Ticket(std::weak_ptr<State> state);
    std::weak_ptr<State> state_;
  };

  // An empty source_factory installs the in-memory PDF/image source sized from
  // Options; either way the factory receives each document's resolved render
  // DPI.  A null region_detector disables layout labelling; when present,
  // every page (including full-digital ones) is rasterized so layout can see
  // pixels, and OCR remains selective.  A non-null table_structurer runs on
  // crops of each detected table region (it never sees a full page) and needs
  // the region detector to find those tables first.
  PageScheduler(PageRecognizer& recognizer, Options options,
                PageSourceFactory source_factory = PageSourceFactory{},
                RegionDetector* region_detector = nullptr,
                TableStructurer* table_structurer = nullptr,
                FigureClassifierBase* figure_classifier = nullptr);
  PageScheduler(const PageScheduler&) = delete;
  PageScheduler& operator=(const PageScheduler&) = delete;
  ~PageScheduler();

  // The tuning-free overload keeps the defaults: selective recognition at
  // the scheduler's render DPI.
  Ticket submit(std::shared_ptr<const std::string> bytes, bool pdf, Callbacks callbacks);
  Ticket submit(std::shared_ptr<const std::string> bytes, bool pdf, OcrTuning tuning,
                Callbacks callbacks);
  Metrics metrics() const;

  // Where pages wait for host memory, for page work that does not run on the
  // scheduler (the renders of an office document). Lives as long as this.
  HostMemoryGate& host_memory_gate();
  // Pages a single document may hold undelivered before it needs credits back.
  // Stream reactors must size their own buffers from this, not from a constant.
  size_t page_window() const;
  // Whether page previews are captured: the CV path paints them off its
  // rasters, and a collector-folded PDF gets them rendered on purpose.
  bool captures_page_images() const;
  // Which optional model passes run. Table structure and figure
  // classification work on layout's regions, so neither runs without it.
  ModelPasses model_passes() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace grparse
