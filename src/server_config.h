#pragma once

// Every environment variable the server reads at startup, grouped by the
// concern that owns it. Each group is read where the startup sequence needs
// it, so a value the server refuses still stops the process at the point
// that value would have mattered, and the process prints what it had already
// settled. Two are not read here: GRPARSE_PDF_BACKEND and
// GRPARSE_PDF_BACKEND_HANDSHAKE are read per document by the PDF page source
// (remote_page_source.cpp and its page_source_session.cpp,
// in_memory_document.cpp), so they are neither validated nor reported at
// startup.
//
// Nothing here is silently defaulted past a bad value: a variable that is
// set but unusable throws std::invalid_argument naming the variable and the
// range it accepts, which main reports as "Startup failed: ...".

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include "grparse/document_parser_service.h"
#include "grparse/document_repair.h"
#include "grparse/figure_classifier.h"
#include "grparse/layout_engine.h"
#include "grparse/ocr_engine.h"
#include "grparse/page_scheduler.h"
#include "grparse/service_health.h"
#include "grparse/table_structure_engine.h"
#include "task_registry.h"

namespace grparse {

// GRPARSE_MODELS_DIR and GRPARSE_LISTEN_ADDRESS: the two values the process
// needs before it builds anything. Neither can fail; an unset variable takes
// its default.
struct ProcessConfig {
  std::string listen_address;
  std::filesystem::path models_dir;
};

ProcessConfig read_process_config();

// The sizing every model pool and the page scheduler are built from.
// GRPARSE_PAGE_WORKERS, GRPARSE_RENDER_WORKERS, GRPARSE_CUDA_DEVICE and
// GRPARSE_INTRA_OP_THREADS, plus the machine's own core count.
struct WorkerConfig {
  size_t inference_workers = 0;
  size_t render_workers = 0;
  int gpu_index = 0;
  size_t cores = 1;
  int intra_op_threads = 1;
};

WorkerConfig read_worker_config();

// The gRPC server's own resource bounds: GRPARSE_GRPC_MEMORY_MIB,
// GRPARSE_GRPC_MAX_THREADS and GRPARSE_MAX_CONCURRENT_STREAMS.
struct GrpcLimits {
  size_t memory_mib = 0;
  size_t max_threads = 0;
  size_t max_concurrent_streams = 0;
};

GrpcLimits read_grpc_limits();

// GRPARSE_MAX_INFLIGHT_BYTES (default 4 GiB): the process-wide ceiling on
// document bytes the parsing surfaces hold at once (see InflightBytes).
uint64_t read_inflight_byte_budget();

// GRPARSE_REMOTE_FETCH_CONCURRENCY (default 4): how many remote source
// fetches run at once (see RemoteFetchSlots).
size_t read_remote_fetch_concurrency();

// GRPARSE_MAX_RESPONSE_BYTES (default kMaxMessageBytes, 520 MiB): the largest
// serialized response a unary surface sends (see refuse_oversized_response).
uint64_t read_response_byte_cap();

// GRPARSE_METRICS_PORT (0 keeps the Prometheus listener off) and
// GRPARSE_METRICS_INTERVAL_SECONDS (0 keeps the stdout line off).
struct MetricsConfig {
  int port = 0;
  int interval_seconds = 0;
};

MetricsConfig read_metrics_config();

// GRPARSE_PAGE_MEMORY_MIB and GRPARSE_STARTUP_MEMORY_MIB (default 0, off):
// the host memory a page and the model load each need before they start.
// GRPARSE_PDF_PAGE_BYTES_PER_PIXEL (default 44) and
// GRPARSE_IMAGE_PAGE_BYTES_PER_PIXEL (default 16): what a large page needs
// instead, when that is more.
// GRPARSE_MEMORY_WAIT_SECONDS (default 300): how long they wait for it.
HostMemoryOptions read_host_memory_options();

// GRPARSE_OFFICE_PAGE_WINDOW (default 8): how many page renders of an office
// document are held as pixels at once while figures are looked for.
size_t read_office_page_window();

// The queue capacities, worker counts and page options the scheduler runs
// with, plus the recognition switches whose answer depends on which engines
// actually came up. Prints the lines that say which optional features are
// on, in the order the startup log has always carried them.
PageScheduler::Options read_scheduler_options(const WorkerConfig& workers, bool layout_active,
                                              bool classifier_active);

// GRPARSE_<COLLECTOR>_TARGET names each remote collector's endpoint.
// Unset leaves that collector unconfigured: documents routed to it then
// fail that collector with a clear error instead of being converted
// through any intermediate. GRPARSE_ASR_MODEL names the whisper model
// grpc-asr must serve; the asr wire requires one. GRPARSE_COLLECTOR_CHANNELS
// (default 2, 1 to 64) sizes every collector's channel pool;
// GRPARSE_COLLECTOR_KEEPALIVE_TIME_MS (default 330000, 10000 to 7200000) and
// GRPARSE_COLLECTOR_KEEPALIVE_TIMEOUT_MS (default 20000, 1000 to 600000) set
// the client keepalive of every collector and backend channel.
CollectorTargets read_collector_targets();

// One startup line per collector, then the chart derender leg and the
// office CV enrichment leg, whose answers depend on which engines came up.
void report_collector_targets(const CollectorTargets& targets, bool layout_active,
                              bool classifier_active);

// Settings this server no longer reads. A deployment that still sets one
// gets a one-line warning on stderr naming it, since the value is otherwise
// ignored without a word: GRPARSE_POI_TARGET (grPOIc is no longer used).
void report_retired_settings();

// One startup line per model naming the execution provider and device its
// sessions run on, after every engine is built, e.g.
// "gRParse model placement: layout on OpenVINO (GPU), 1 session".  A model
// pinned to CPU under a GPU selection says so with its reason.
void report_model_placements();

// The runtimes the recorded models actually run on, read from the placement
// list in first-built order, e.g. "LevelZero, OpenVINO" or "TensorRT": what
// the "gRParse listening on" line names, instead of a fixed string.
std::string placement_runtimes();

// The optional engines startup built, as main holds them once the build_*
// functions below have returned.
struct BuiltEngines {
  bool layout = false;
  bool table_structure = false;
  bool figure_classifier = false;
  bool embeddings = false;
};

// How startup left each in-process engine, for Health (service_health.h).
// OCR is always loaded: a pool that cannot be built stops startup. An
// optional engine that was built is loaded. One that was not is disabled
// when its own setting says off (GRPARSE_LAYOUT, GRPARSE_TABLE_STRUCTURE,
// GRPARSE_FIGURE_CLASSES, `embeddings.backend`), or when GRPARSE_LAYOUT=off
// took away the regions table structure and the figure classifier work on.
// Anything else is not loaded: its setting asked for it and nothing was
// built, which the build_* functions below no longer let startup reach for
// layout, table structure or the figure classifier (a missing model file
// stops it), so Health cannot report one of those three ready while it is
// absent.
EngineInventory read_engine_inventory(const BuiltEngines& built,
                                      const EmbeddingConfig& embeddings);

// GRPARSE_OPENVINO_DEVICE, validated: GPU (the default), GPU.<n>, NPU,
// NPU.<n> or CPU.  Device lists (AUTO:, HETERO:, MULTI:, BATCH:) throw
// std::invalid_argument, since they let OpenVINO move work to CPU itself.
std::string openvino_device_setting();

// The unary executor's pool: GRPARSE_UNARY_WORKERS and GRPARSE_UNARY_QUEUE.
CallExecutor::Options read_executor_options();

// The streaming surface's admission cap and pool: GRPARSE_MAX_ACTIVE_STREAMS
// (default 64), GRPARSE_STREAM_WORKERS (default 64) and GRPARSE_STREAM_QUEUE
// (default 256), each 1 to 4096.
StreamingLimits read_streaming_limits();

// The async task registry's bounds: GRPARSE_MAX_TASKS (default 256),
// GRPARSE_TASK_RESULT_TTL_SECONDS (default 3600) and GRPARSE_MAX_WATCHERS
// (default 256).
TaskRegistryOptions read_task_registry_options();

// GRPARSE_EMBEDDING_BACKEND=off (default), cpu, openvino, tensorrt, or
// turboembed. This selection is independent of OCR's GRPARSE_ORT_EP. Model
// artifacts are read only when a local backend is explicitly enabled. See
// embedding.h for the backend factory.
//
// GRPARSE_TURBOEMBED_TARGET (host:port) selects the turboembed backend by
// itself: the vectors come from that turboembed server, and no model is
// loaded here. Naming another backend beside it throws, as does the
// turboembed backend without a target. GRPARSE_TURBOEMBED_MODEL is the served
// bundle's name (default all-minilm-l6-v2), GRPARSE_TURBOEMBED_DEVICE the
// device kind the bundle must run on (gpu by default, npu, or cpu as a
// deliberate choice), GRPARSE_TURBOEMBED_CONNECT_SECONDS how long startup
// waits for the server (default 60) and GRPARSE_TURBOEMBED_BATCH_SECONDS the
// cap on one batch (default 120).
EmbeddingConfig read_embedding_config(const std::filesystem::path& models_dir);

// GRPARSE_REPAIR: on (default) runs the post-merge repair pass on every
// finished Document (running headers and footers demoted to furniture,
// line-break hyphenation rejoined, paragraphs a page break split merged);
// off skips it; debug runs it and prints one line per document it changed.
std::optional<RepairOptions> configure_repair();

// GRPARSE_ORT_EP selects where the image models run.  cuda is the default
// and keeps the fail-loud behaviour; cpu is a deliberate choice, never a
// silent fallback; openvino targets Intel GPUs/NPUs.  auto, which fell back
// to the CPU when a GPU failed to initialize, is refused by name (#409).
// Requesting a provider this binary was not built with fails with the list
// that is actually available.
std::unique_ptr<OcrEnginePool> build_engine_pool(const std::filesystem::path& models,
                                                 size_t worker_count, int gpu_index);

// GRPARSE_LAYOUT: on (the default) requires the layout model and stops
// startup when its file is absent, naming the setting and the path; off is
// the only way to run without layout labelling, and returns null.
// GRPARSE_LAYOUT_MODEL picks which detector that file is. auto, the default
// before #410, is refused: it let a missing file switch the pass off.
// A parse on a deployment whose pass is off says so on every document it
// touches (src/model_pass_report.h).
std::unique_ptr<LayoutEngine> build_layout_engine(const std::filesystem::path& models_dir);

// GRPARSE_TABLE_STRUCTURE follows the same on/off contract as layout.
// Structure only ever sees crops of layout-detected table regions, so with
// layout off it is off too when its setting is unset, and a contradiction
// that stops startup when its setting says on.
std::unique_ptr<TableStructureEnginePool> build_table_structure_pool(
    const std::filesystem::path& models_dir, size_t worker_count, bool layout_active);

// GRPARSE_FIGURE_CLASSES follows the same on/off contract; the classifier
// only ever sees crops of layout-detected figure regions, so it follows
// layout the way table structure does.
std::unique_ptr<FigureClassifierPool> build_figure_classifier_pool(
    const std::filesystem::path& models_dir, size_t worker_count, bool layout_active);

}  // namespace grparse
