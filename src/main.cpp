#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>

#include <grpc/impl/channel_arg_names.h>
#include <grpcpp/ext/proto_server_reflection_plugin.h>
#include <grpcpp/grpcpp.h>
#include <grpcpp/health_check_service_interface.h>

#include "grparse/document_parser_service.h"
#include "grparse/office_cv_enrichment.h"
#include "grparse/page_scheduler.h"
#include "grparse/prometheus_metrics.h"
#include "grparse/remote_page_source.h"
#include "grparse/service_health.h"
#include "grparse_session_ep.h"
#include "chunking/chunk_engine.h"
#include "embeddings/turboembed_chunker.h"
#include "server_config.h"
#include "targets/repository_target.h"

namespace {

volatile sig_atomic_t shutdown_signal_fd = -1;

void request_shutdown(int signal_number) {
  if (shutdown_signal_fd < 0) return;
  const unsigned char signal_byte = static_cast<unsigned char>(signal_number);
  const ssize_t ignored = write(static_cast<int>(shutdown_signal_fd), &signal_byte,
                                sizeof(signal_byte));
  (void)ignored;
}

unsigned busy_percent(uint64_t busy_ns_delta, double elapsed_seconds, size_t workers) {
  if (elapsed_seconds <= 0.0 || workers == 0) return 0;
  const double fraction =
      static_cast<double>(busy_ns_delta) / (elapsed_seconds * 1e9 * static_cast<double>(workers));
  return static_cast<unsigned>(std::min(100.0, fraction * 100.0));
}

// One line per interval, deltas where rates matter and totals where they
// don't.  Render and inference busy% climbing together under load is the
// anti-seesaw doctrine holding; inference pegged while render idles (or the
// reverse) says which stage to give workers.
std::string format_metrics(const grparse::PageScheduler::Metrics& current,
                           const grparse::PageScheduler::Metrics& previous,
                           const grparse::OcrEnginePool::Stats& ocr, double elapsed_seconds,
                           const grparse::PageScheduler::Options& options,
                           const grparse::RepairTotals& repairs,
                           const grparse::OfficeCvTotals& office_cv) {
  std::ostringstream line;
  line << "gRParse metrics:"
       << " docs{submitted=" << current.documents_submitted
       << ",rejected=" << current.documents_rejected << ",queued=" << current.documents_queued
       << "}"
       << " pages{digital=" << current.pages_read_digitally
       << ",rendered=" << current.pages_rendered << ",ocr=" << current.pages_recognized << ",layout=" << current.pages_layout_labelled
       << ",tables=" << current.tables_structured
       << ",figures=" << current.figures_classified
       << ",barcodes=" << current.barcodes_decoded
       << ",cancelled=" << current.pages_cancelled
       << ",picture_ocr_at_page_resolution=" << current.pages_picture_ocr_at_page_resolution << "}"
       << " rotation{rerecognized=" << current.pages_rerecognized
       << ",passes=" << current.rerecognition_passes;
  for (size_t turn = 0; turn < grparse::PageScheduler::kRotationDegrees.size(); ++turn) {
    line << "," << grparse::PageScheduler::kRotationDegrees[turn] << "="
         << current.rotations_applied[turn];
  }
  line << "}"
       << " repairs{furniture=" << repairs.furniture_demoted
       << ",hyphens=" << repairs.hyphens_rejoined << ",paragraphs=" << repairs.paragraphs_merged
       << ",titles=" << repairs.titles_merged << ",levels=" << repairs.heading_levels_assigned
       << ",reordered=" << repairs.body_items_reordered << ",splits=" << repairs.headings_split
       << ",demoted=" << repairs.headings_demoted << ",form_rows=" << repairs.form_rows_split
       << ",furniture_tree=" << repairs.furniture_tree_migrated
       << ",orphans=" << repairs.orphans_repaired
       << ",list_wraps=" << repairs.list_children_wrapped
       << ",empty_groups=" << repairs.empty_groups_removed << "}"
       << " office_cv{added=" << office_cv.pictures_added
       << ",anchored=" << office_cv.pictures_anchored << "}"
       << " queues{render=" << current.pages_waiting_for_render
       << ",inference=" << current.pages_waiting_for_inference
       << ",assembly=" << current.pages_waiting_for_assembly << "}"
       << " busy%{render="
       << busy_percent(current.render_busy_ns - previous.render_busy_ns, elapsed_seconds,
                       options.render_workers)
       << ",inference="
       << busy_percent(current.inference_busy_ns - previous.inference_busy_ns, elapsed_seconds,
                       options.inference_workers)
       << ",assembly="
       << busy_percent(current.assembly_busy_ns - previous.assembly_busy_ns, elapsed_seconds,
                       options.assembly_workers)
       << "}"
       << " ocr_pool{acquires=" << ocr.acquires << ",discards=" << ocr.discards
       << ",wait_ms=" << ocr.wait_ns / 1000000 << "}";
  line << " latency_ms{";
  for (size_t bucket = 0; bucket < current.page_latency.size(); ++bucket) {
    if (bucket > 0) line << ",";
    if (bucket < grparse::PageScheduler::kPageLatencyBoundsMs.size()) {
      line << "<=" << grparse::PageScheduler::kPageLatencyBoundsMs[bucket];
    } else {
      line << ">" << grparse::PageScheduler::kPageLatencyBoundsMs.back();
    }
    line << ":" << current.page_latency[bucket];
  }
  line << "}";
  return line.str();
}

// The interval line's own bookkeeping: rates are deltas, so the previous
// sample and the moment it was taken belong to the reporter, not the caller.
class MetricsLine {
 public:
  MetricsLine(const grparse::PageScheduler& scheduler, const grparse::OcrEnginePool& engines,
              const grparse::PageScheduler::Options& options)
      : scheduler_(scheduler),
        engines_(engines),
        options_(options),
        previous_(scheduler.metrics()),
        previous_time_(std::chrono::steady_clock::now()) {}

  std::string next() {
    const auto current = scheduler_.metrics();
    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double>(now - previous_time_).count();
    std::string line = format_metrics(current, previous_, engines_.stats(), elapsed, options_,
                                      grparse::repair_totals(), grparse::office_cv_totals());
    previous_ = current;
    previous_time_ = now;
    return line;
  }

 private:
  const grparse::PageScheduler& scheduler_;
  const grparse::OcrEnginePool& engines_;
  const grparse::PageScheduler::Options& options_;
  grparse::PageScheduler::Metrics previous_;
  std::chrono::steady_clock::time_point previous_time_;
};

// The metrics line on its own thread, one line per interval until stopped.
// An interval of 0 starts no thread, which is what disables the line.
class MetricsLogLoop {
 public:
  MetricsLogLoop(int interval_seconds, std::function<std::string()> line) {
    if (interval_seconds <= 0) return;
    thread_ = std::thread([this, interval_seconds, line = std::move(line)] {
      std::unique_lock<std::mutex> lock(mutex_);
      while (!stop_changed_.wait_for(lock, std::chrono::seconds(interval_seconds),
                                     [this] { return stop_; })) {
        lock.unlock();
        std::println("{}", line());
        lock.lock();
      }
    });
  }

  MetricsLogLoop(const MetricsLogLoop&) = delete;
  MetricsLogLoop& operator=(const MetricsLogLoop&) = delete;

  ~MetricsLogLoop() { stop(); }

  void stop() {
    if (!thread_.joinable()) return;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_ = true;
    }
    stop_changed_.notify_all();
    thread_.join();
  }

 private:
  std::mutex mutex_;
  std::condition_variable stop_changed_;
  bool stop_ = false;
  std::thread thread_;
};

void install_shutdown_signal_pipe(int* signal_pipe) {
  if (pipe2(signal_pipe, O_CLOEXEC) != 0) {
    throw std::runtime_error("Could not create graceful shutdown signal pipe");
  }
  shutdown_signal_fd = signal_pipe[1];
  struct sigaction action {};
  action.sa_handler = request_shutdown;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, nullptr) != 0 || sigaction(SIGTERM, &action, nullptr) != 0) {
    close(signal_pipe[0]);
    close(signal_pipe[1]);
    shutdown_signal_fd = -1;
    throw std::runtime_error("Could not install graceful shutdown signal handlers");
  }
}

// Binds the port and registers both parsing surfaces. Null when the address
// could not be listened on, which the caller reports and exits over. gRPC's
// default health service answers SERVING as soon as the server exists, so
// `health`, still starting, is published before this returns.
std::unique_ptr<grpc::Server> start_server(const std::string& listen_address,
                                           grparse::DocumentParserService& service,
                                           grparse::DocumentStreamingService& streaming_service,
                                           const grparse::GrpcLimits& limits,
                                           const grparse::ServiceHealth& health) {
  grpc::EnableDefaultHealthCheckService(true);
  grpc::reflection::InitProtoReflectionServerBuilderPlugin();
  grpc::ServerBuilder builder;
  builder.AddListeningPort(listen_address, grpc::InsecureServerCredentials());
  builder.SetMaxReceiveMessageSize(grparse::kMaxMessageBytes);
  grpc::ResourceQuota quota;
  quota.Resize(limits.memory_mib * 1024U * 1024U);
  quota.SetMaxThreads(static_cast<int>(limits.max_threads));
  builder.SetResourceQuota(quota);
  builder.AddChannelArgument(GRPC_ARG_MAX_CONCURRENT_STREAMS,
                             static_cast<int>(limits.max_concurrent_streams));
  // Keepalive both ways: the server probes its clients on the schedule the
  // collector channels use, and lets a client probe it as often as every
  // 20 s, idle or not, without a GOAWAY too_many_pings.
  builder.AddChannelArgument(GRPC_ARG_KEEPALIVE_TIME_MS, grparse::kServerKeepaliveTimeMs);
  builder.AddChannelArgument(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, grparse::kServerKeepaliveTimeoutMs);
  builder.AddChannelArgument(grparse::kPingTimeoutArgument, grparse::kServerKeepaliveTimeoutMs);
  builder.AddChannelArgument(GRPC_ARG_HTTP2_MIN_RECV_PING_INTERVAL_WITHOUT_DATA_MS,
                             grparse::kServerMinRecvPingIntervalMs);
  builder.AddChannelArgument(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, 1);
  builder.RegisterService(&service);
  builder.RegisterService(&streaming_service);
  auto server = builder.BuildAndStart();
  if (server) grparse::publish_serving_status(health, server->GetHealthCheckService());
  return server;
}

std::unique_ptr<grparse::MetricsHttpServer> start_metrics_exporter(
    int port, const grparse::PageScheduler& scheduler, const grparse::OcrEnginePool& engines,
    const grparse::PageScheduler::Options& options) {
  if (port <= 0) return nullptr;
  auto exporter = std::make_unique<grparse::MetricsHttpServer>(
      static_cast<uint16_t>(port), [&scheduler, &engines, &options] {
        return grparse::render_prometheus_metrics(scheduler.metrics(), engines.stats(), options,
                                                  grparse::repair_totals());
      });
  std::println("gRParse metrics exporter: http://0.0.0.0:{}/metrics", exporter->port());
  return exporter;
}

// Serves until SIGINT or SIGTERM arrives on the signal pipe, then drains:
// the interval line stops first, then the pipe's reader is woken even when
// Wait() returned without a signal, so join() cannot hang on a read nothing
// will satisfy.
void serve_until_signal(grpc::Server& server, const int* signal_pipe, MetricsLogLoop& metrics) {
  std::atomic<bool> serving{true};
  std::thread shutdown_thread([&] {
    unsigned char received_signal = 0;
    if (read(signal_pipe[0], &received_signal, sizeof(received_signal)) ==
            static_cast<ssize_t>(sizeof(received_signal)) &&
        serving.load()) {
      server.Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(10));
    }
  });
  server.Wait();
  metrics.stop();
  serving.store(false);
  const unsigned char wakeup = 0;
  if (write(signal_pipe[1], &wakeup, sizeof(wakeup)) < 0) {
    // The reader has already exited; nothing left to wake.
  }
  shutdown_thread.join();
  shutdown_signal_fd = -1;
  close(signal_pipe[0]);
  close(signal_pipe[1]);
}

}  // namespace

int main() {
  // Container stdout is a pipe (fully buffered); line-buffer it explicitly so
  // the old endl-flushing behaviour survives println, which does not flush.
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  const grparse::ProcessConfig process = grparse::read_process_config();
  try {
    int signal_pipe[2];
    install_shutdown_signal_pipe(signal_pipe);
    const grparse::WorkerConfig workers = grparse::read_worker_config();
    grparse::set_ort_intra_op_threads(workers.intra_op_threads);
    std::println("gRParse inference threads: {} per pooled session, {} workers, {} cores",
                 workers.intra_op_threads, workers.inference_workers, workers.cores);
    const grparse::HostMemoryOptions host_memory = grparse::read_host_memory_options();
    if (host_memory.page_bytes != 0 || host_memory.startup_bytes != 0) {
      std::println("gRParse host memory: a page starts with {} MiB free (GRPARSE_PAGE_MEMORY_MIB), the model load "
                   "with {} MiB (GRPARSE_STARTUP_MEMORY_MIB); each waits up to {} s (GRPARSE_MEMORY_WAIT_SECONDS)",
                   host_memory.page_bytes >> 20, host_memory.startup_bytes >> 20,
                   std::chrono::duration_cast<std::chrono::seconds>(host_memory.wait).count());
      std::println("gRParse host memory: a large page asks for {} bytes per pixel of a PDF page "
                   "(GRPARSE_PDF_PAGE_BYTES_PER_PIXEL), {} of an image (GRPARSE_IMAGE_PAGE_BYTES_PER_PIXEL)",
                   host_memory.pdf_bytes_per_pixel, host_memory.image_bytes_per_pixel);
    }
    grparse::await_startup_memory(host_memory);
    // From before the engines are built: that is when the most is freed.
    const grparse::HostMemoryRelief host_memory_relief(host_memory);
    const auto engines =
        grparse::build_engine_pool(process.models_dir, workers.inference_workers, workers.gpu_index);
    const auto layout = grparse::build_layout_engine(process.models_dir);
    const auto table_structure = grparse::build_table_structure_pool(
        process.models_dir, workers.inference_workers, layout != nullptr);
    const auto figure_classes = grparse::build_figure_classifier_pool(
        process.models_dir, workers.inference_workers, layout != nullptr);
    const grparse::PageScheduler::Options options =
        grparse::read_scheduler_options(workers, layout != nullptr, figure_classes != nullptr);
    grparse::PageScheduler scheduler(*engines, options, grparse::PageSourceFactory{},
                                     layout.get(), table_structure.get(), figure_classes.get());
    const grparse::CollectorTargets targets = grparse::read_collector_targets();
    // Before any parse can dial a PDF backend: its channels take the same
    // keepalive as the collector channels.
    grparse::set_pdf_backend_channel_options(targets.channel_options);
    // The hybrid leg: office documents' page renders run through the same
    // layout/classifier/barcode engines the CV path uses, sharing its pools.
    const grparse::OfficeCvEnrichment office_cv{
        .detector = layout.get(),
        .classifier = figure_classes.get(),
        .barcode_mode = options.barcode_mode,
        .page_window = grparse::read_office_page_window(),
        .host_memory = &scheduler.host_memory_gate(),
    };
    const auto endpoints = std::make_shared<grparse::CollectorEndpoints>(targets, office_cv);
    grparse::report_collector_targets(targets, layout != nullptr, figure_classes != nullptr);
    // Read here so a repository setting the server cannot use stops the
    // startup instead of failing the first save that names the target.
    std::println("{}", grparse::targets::describe_repository_setting());
    grparse::report_retired_settings();
    // Built before the placement report so the embedding model is listed
    // with the image models.
    const auto embedding_config = grparse::read_embedding_config(process.models_dir);
    const auto embedding_engine = grparse::make_embedding_engine(embedding_config);
    grparse::chunking::install_chunk_engines(
        grparse::embedding::build_chunk_engines(embedding_config));
    grparse::report_model_placements();
    const grparse::CallExecutor::Options executor_options = grparse::read_executor_options();
    std::println("gRParse unary executor: {} workers, queue {}", executor_options.workers,
                 executor_options.queue_capacity);
    const std::optional<grparse::RepairOptions> repair = grparse::configure_repair();
    const auto inflight =
        std::make_shared<grparse::InflightBytes>(grparse::read_inflight_byte_budget());
    std::println("gRParse in-flight document bytes: at most {} MiB (GRPARSE_MAX_INFLIGHT_BYTES)",
                 inflight->limit() / (1024 * 1024));
    grparse::DocumentParserService service(scheduler, endpoints, executor_options, repair,
                                          embedding_engine, embedding_config, inflight);
    service.set_remote_fetch_slots(
        std::make_shared<grparse::RemoteFetchSlots>(grparse::read_remote_fetch_concurrency()));
    std::println("gRParse remote source fetches: at most {} at once "
                 "(GRPARSE_REMOTE_FETCH_CONCURRENCY)",
                 service.remote_fetch_slots()->limit());
    service.set_response_byte_cap(grparse::read_response_byte_cap());
    std::println("gRParse unary response: at most {} MiB (GRPARSE_MAX_RESPONSE_BYTES)",
                 service.response_byte_cap() / (1024 * 1024));
    const grparse::TaskRegistryOptions task_options = grparse::read_task_registry_options();
    service.set_task_options(task_options);
    std::println("gRParse async tasks: at most {} held, results kept {} s, at most {} watchers "
                 "(GRPARSE_MAX_TASKS, GRPARSE_TASK_RESULT_TTL_SECONDS, GRPARSE_MAX_WATCHERS)",
                 task_options.max_tasks,
                 std::chrono::duration_cast<std::chrono::seconds>(task_options.result_ttl).count(),
                 task_options.max_watchers);
    const grparse::StreamingLimits streaming_limits = grparse::read_streaming_limits();
    std::println("gRParse streaming: at most {} streams open (GRPARSE_MAX_ACTIVE_STREAMS), "
                 "{} workers, queue {}",
                 streaming_limits.max_active_streams, streaming_limits.executor.workers,
                 streaming_limits.executor.queue_capacity);
    grparse::DocumentStreamingService streaming_service(scheduler, endpoints, repair, inflight,
                                                        {}, streaming_limits);
    streaming_service.set_remote_fetch_slots(service.remote_fetch_slots());
    // What Health and grpc.health.v1 report: the engines as built above and
    // the targets as configured, not serving until the last startup step.
    const auto health = std::make_shared<grparse::ServiceHealth>(
        grparse::read_engine_inventory({.layout = layout != nullptr,
                                        .table_structure = table_structure != nullptr,
                                        .figure_classifier = figure_classes != nullptr,
                                        .embeddings = embedding_engine != nullptr},
                                       embedding_config),
        endpoints);
    service.set_health(health);
    const auto server = start_server(process.listen_address, service, streaming_service,
                                     grparse::read_grpc_limits(), *health);
    if (!server) {
      std::println(stderr, "Unable to listen on {}", process.listen_address);
      return 1;
    }
    std::println("gRParse listening on {} ({})", process.listen_address,
                 grparse::placement_runtimes());
    const grparse::MetricsConfig metrics_config = grparse::read_metrics_config();
    const auto metrics_exporter =
        start_metrics_exporter(metrics_config.port, scheduler, *engines, options);
    MetricsLine metrics_line(scheduler, *engines, options);
    MetricsLogLoop metrics_log(metrics_config.interval_seconds,
                               [&metrics_line] { return metrics_line.next(); });
    // Nothing is left to build or bind: from here both health surfaces say
    // serving, and Health says with what.
    health->mark_startup_complete();
    grparse::publish_serving_status(*health, server->GetHealthCheckService());
    serve_until_signal(*server, signal_pipe, metrics_log);
  } catch (const std::exception& error) {
    std::println(stderr, "Startup failed: {}", error.what());
    return 1;
  }
}
