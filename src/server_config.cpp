#include "server_config.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <format>
#include <initializer_list>
#include <print>
#include <stdexcept>
#include <string_view>
#include <thread>

#include "grparse/chart_derender.h"
#include "grparse/chart_extraction_policy.h"
#include "grparse/in_memory_document.h"
#include "grparse/lighton_ocr.h"
#include "grparse/ocr_rect_render.h"
#include "grparse/remote_page_source.h"
#include "grparse/vlm_convert.h"
#include "grparse_inference_model.h"
#include "grparse_session_ep.h"
#include "hailo/hailo_placement.h"
#include "hailo/hailo_runtime.h"
#include "model_placement.h"

namespace grparse {
namespace {

// A count with a floor of 1: unset takes `fallback`, anything set must parse
// as an integer inside [1, maximum] or the process refuses to start.
size_t configured_size(const char* name, size_t fallback, size_t maximum = 1024) {
  const char* configured = std::getenv(name);
  if (configured != nullptr) {
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(configured, &end, 10);
    if (end != configured && *end == '\0' && parsed > 0 && parsed <= maximum) {
      return static_cast<size_t>(parsed);
    }
    throw std::invalid_argument(std::string(name) + " must be an integer between 1 and " +
                                std::to_string(maximum));
  }
  return fallback;
}

// A millisecond setting inside [minimum, maximum]: unset takes `fallback`,
// anything else set refuses startup naming the variable and the range.
std::chrono::milliseconds configured_milliseconds(const char* name, int fallback, int minimum,
                                                  int maximum) {
  const char* configured = std::getenv(name);
  if (configured == nullptr) return std::chrono::milliseconds{fallback};
  char* end = nullptr;
  const long long parsed = std::strtoll(configured, &end, 10);
  if (end == configured || *end != '\0' || parsed < minimum || parsed > maximum) {
    throw std::invalid_argument(std::string(name) + " must be an integer number of " +
                                "milliseconds between " + std::to_string(minimum) + " and " +
                                std::to_string(maximum));
  }
  return std::chrono::milliseconds{parsed};
}

// An index or a switch whose 0 is meaningful: same contract, floor of 0.
int configured_index(const char* name, int fallback, int maximum = 63) {
  const char* configured = std::getenv(name);
  if (configured == nullptr) return fallback;
  char* end = nullptr;
  const long parsed = std::strtol(configured, &end, 10);
  if (end == configured || *end != '\0' || parsed < 0 || parsed > maximum) {
    throw std::invalid_argument(std::string(name) + " must be an integer between 0 and " +
                                std::to_string(maximum));
  }
  return static_cast<int>(parsed);
}

// An endpoint as the startup log may show it: VLM endpoints commonly carry
// credentials as userinfo (https://user:key@host) or in the query
// (?api_key=...), and container logs are no place for either.
std::string redacted_endpoint(std::string endpoint) {
  if (const size_t query = endpoint.find_first_of("?#"); query != std::string::npos) {
    endpoint.erase(query);
  }
  const size_t scheme = endpoint.find("://");
  const size_t authority = scheme == std::string::npos ? 0 : scheme + 3;
  const size_t path = endpoint.find('/', authority);
  const size_t at = endpoint.substr(0, path).rfind('@');
  if (at != std::string::npos && at >= authority) {
    endpoint.replace(authority, at + 1 - authority, "<redacted>@");
  }
  return endpoint;
}

// The accepted words of a mode variable, written the way the rejection has
// always read them out: "on or off" for a pair, "auto, on, or off" for more.
std::string spell_out(std::initializer_list<const char*> allowed) {
  std::string accepted;
  size_t remaining = allowed.size();
  for (const char* word : allowed) {
    --remaining;
    if (!accepted.empty()) accepted += allowed.size() > 2 ? ", " : " ";
    if (remaining == 0) accepted += "or ";
    accepted += word;
  }
  return accepted;
}

// A variable whose value is one of a small set of words; unset (or empty)
// takes `fallback`. The rejection names the variable and every word it
// accepts, which is the only thing a caller can act on.
std::string configured_mode(const char* name, const char* fallback,
                            std::initializer_list<const char*> allowed) {
  const char* configured = std::getenv(name);
  const std::string mode =
      configured == nullptr || *configured == '\0' ? std::string(fallback) : configured;
  if (std::ranges::find(allowed, mode) != allowed.end()) return mode;
  throw std::invalid_argument(std::string(name) + " must be " + spell_out(allowed));
}

// How GRPARSE_LAYOUT, GRPARSE_TABLE_STRUCTURE or GRPARSE_FIGURE_CLASSES
// reads. Unset is on: a pass is something a deployment runs unless it says
// otherwise. The two ways of being on are kept apart because a pass asked
// for by name cannot follow GRPARSE_LAYOUT=off quietly, while one nobody
// named does.
enum class PassSetting { kOff, kOnByDefault, kOnByName };

// on or off, nothing else. auto was the default before #410 and meant "on
// when the model file is there": a model volume missing one file then
// served every document without the pass, behind one line of startup log.
// It is refused by name instead of read as either word, so a deployment
// that still sets it decides which of the two it meant.
PassSetting pass_setting(const char* name) {
  const char* configured = std::getenv(name);
  if (configured == nullptr || *configured == '\0') return PassSetting::kOnByDefault;
  const std::string_view mode = configured;
  if (mode == "on") return PassSetting::kOnByName;
  if (mode == "off") return PassSetting::kOff;
  throw std::invalid_argument(
      std::string(name) + " must be on or off" +
      (mode == "auto" ? ": auto is no longer accepted, since it ran without the pass when the "
                        "model file was missing. on (the default) requires the file and off "
                        "runs without the pass"
                      : ""));
}

// A pass that is on needs its model file, and startup stops here when the
// file is not there, naming the setting, the path it looked at, and the one
// way to run without the pass. The engine constructors refuse a missing
// file too, but name neither the setting nor the way out.
void require_pass_model(const char* setting, std::string_view model_name,
                        const std::filesystem::path& model) {
  if (std::filesystem::exists(model)) return;
  throw std::invalid_argument(std::format(
      "{0}=on (the default) needs the {1} model at {2}, which is not there; fetch it "
      "(models/README.md), or set {0}=off to run without that pass",
      setting, model_name, model.string()));
}

std::string collector_env(const char* name) {
  const char* configured = std::getenv(name);
  return configured == nullptr ? std::string() : std::string(configured);
}

bool provider_available(const char* name) {
  const auto providers = Ort::GetAvailableProviders();
  return std::ranges::find(providers, std::string(name)) != providers.end();
}

std::string available_providers() {
  std::string joined;
  for (const auto& provider : Ort::GetAvailableProviders()) {
    if (!joined.empty()) joined += ", ";
    joined += provider;
  }
  return joined;
}

// GRPARSE_OPENVINO_DEVICE: GPU (default), GPU.<n>, NPU, NPU.<n>, or CPU.
// One device, never a list: AUTO:, HETERO:, MULTI: and BATCH: let OpenVINO
// move layers or whole models to its CPU plugin on its own, which is the
// silent fallback strict placement exists to rule out.  CPU is accepted
// because it is an explicit choice, and the placement metric reports it.
std::string configured_openvino_device() {
  const char* configured = std::getenv("GRPARSE_OPENVINO_DEVICE");
  const std::string device =
      configured == nullptr || *configured == '\0' ? "GPU" : configured;
  if (device == "CPU") return device;
  for (const std::string_view family : {"GPU", "NPU"}) {
    if (!device.starts_with(family)) continue;
    const std::string_view rest = std::string_view(device).substr(family.size());
    if (rest.empty()) return device;
    const bool indexed = rest.size() > 1 && rest.front() == '.' &&
                         std::all_of(rest.begin() + 1, rest.end(), [](char letter) {
                           return std::isdigit(static_cast<unsigned char>(letter)) != 0;
                         });
    if (indexed) return device;
  }
  throw std::invalid_argument(
      "GRPARSE_OPENVINO_DEVICE must be GPU, GPU.<n>, NPU, NPU.<n> or CPU (got " + device +
      "); AUTO, HETERO, MULTI and BATCH device lists can move work to CPU on their own");
}

// GRPARSE_OPENVINO_CACHE_DIR: where the OpenVINO plugin may keep compiled
// blobs, so a restart reuses the previous compile instead of repeating it.
// Unset means no cache, which is the safe default for a read-only container.
std::string configured_openvino_cache_dir() {
  const char* configured = std::getenv("GRPARSE_OPENVINO_CACHE_DIR");
  return configured == nullptr ? std::string() : std::string(configured);
}

// Builds the warm session pool with an explicit provider selection and proves
// the RapidOcr hook actually ran: a dependency tree built without
// patches/rapidocr-session-ep.patch would otherwise run CPU silently.
std::unique_ptr<grparse::OcrEnginePool> build_pool_with(grparse::OrtEp ep,
                                                        const std::filesystem::path& models,
                                                        size_t worker_count, int gpu_index) {
  grparse::OrtEpSelection selection{
      .ep = ep,
      .cuda_device = gpu_index,
      .openvino_device = configured_openvino_device(),
      .openvino_cache_dir = configured_openvino_cache_dir(),
  };
  grparse::set_ort_ep_selection(selection);
  grparse::reset_ort_placements();
  auto pool = std::make_unique<grparse::OcrEnginePool>(models, worker_count, -1);
  if (grparse::ep_hook_invocations() == 0) {
    throw std::runtime_error(
        "RapidOcr session hook never ran: the rapidocr dependency was built without "
        "patches/rapidocr-session-ep.patch; rebuild with a fresh dependency cache");
  }
  return pool;
}

// GRPARSE_HAILO_HEF_DIR: where the HEFs are; <models>/hailo10h when unset.
std::filesystem::path configured_hailo_hef_dir(const std::filesystem::path& models) {
  const char* configured = std::getenv("GRPARSE_HAILO_HEF_DIR");
  return configured == nullptr || *configured == '\0' ? models / "hailo10h"
                                                      : std::filesystem::path(configured);
}

// The HEF a device model of the selection loads.
std::filesystem::path hailo_hef(grparse::hailo::ModelId id) {
  return std::filesystem::path(grparse::ort_ep_selection().hailo_hef_dir) /
         std::string(grparse::hailo::placement_rule(id).hef);
}

// The warm OCR pool on the Hailo device.  The device is opened first, so a
// host without one stops here, before any model is read; then every engine
// loads (or shares) the three OCR HEFs.  There is no retry and no other
// provider behind it: any failure is the startup failure.
std::unique_ptr<grparse::OcrEnginePool> build_hailo_pool(const std::filesystem::path& models,
                                                         size_t worker_count) {
  grparse::hailo::DeviceIdentity device;
  try {
    device = grparse::hailo::open_device();
  } catch (const std::exception& error) {
    throw std::invalid_argument(std::string("GRPARSE_ORT_EP=hailo: ") + error.what());
  }
  const std::filesystem::path hef_dir = configured_hailo_hef_dir(models);
  grparse::set_ort_ep_selection(grparse::OrtEpSelection{
      .ep = grparse::OrtEp::kHailo,
      .hailo_device = device.architecture,
      .hailo_hef_dir = hef_dir.string(),
  });
  grparse::reset_ort_placements();
  auto pool = std::make_unique<grparse::OcrEnginePool>(models, worker_count, -1);
  std::println("gRParse OCR execution provider: Hailo ({} at {}, firmware {}, HEFs from {})",
               device.architecture, device.id, device.firmware, hef_dir.string());
  return pool;
}

size_t page_worker_count() {
  const unsigned int hardware = std::thread::hardware_concurrency();
  return std::min<size_t>(2, hardware == 0 ? 1 : hardware);
}

// GRPARSE_BARCODES: auto (default) decodes figure crops whose top classifier
// call is bar_code or qr_code, so it needs the classifier; on decodes every
// figure crop (needs only layout); off disables decoding.  ZXing is compiled
// in, so no model file gates this.
grparse::PageScheduler::BarcodeMode configure_barcode_mode(bool layout_active,
                                                           bool classifier_active) {
  using BarcodeMode = grparse::PageScheduler::BarcodeMode;
  const std::string mode = configured_mode("GRPARSE_BARCODES", "auto", {"auto", "on", "off"});
  if (mode == "off") {
    std::println("gRParse barcodes: disabled (GRPARSE_BARCODES=off)");
    return BarcodeMode::kOff;
  }
  if (mode == "on") {
    if (!layout_active) {
      throw std::invalid_argument("GRPARSE_BARCODES=on needs layout enabled to find figure regions");
    }
    std::println("gRParse barcodes: enabled for all figure crops (GRPARSE_BARCODES=on)");
    return BarcodeMode::kAll;
  }
  if (!classifier_active) {
    std::println("gRParse barcodes: disabled (figure classes are disabled; "
                 "GRPARSE_BARCODES=on decodes without the classifier)");
    return BarcodeMode::kOff;
  }
  std::println("gRParse barcodes: enabled for bar_code/qr_code figure classes");
  return BarcodeMode::kClassTriggered;
}

// GRPARSE_PICTURE_IMAGES=on embeds PNG crops of figure regions in picture
// items.  Off by default: crops inflate page events on figure-heavy docs.
bool configure_picture_images(bool layout_active) {
  const std::string mode = configured_mode("GRPARSE_PICTURE_IMAGES", "off", {"on", "off"});
  const bool capture = mode == "on" && layout_active;
  if (mode == "on" && !layout_active) {
    std::println("gRParse picture images: disabled (layout is disabled)");
  } else if (capture) {
    std::println("gRParse picture images: enabled");
  }
  return capture;
}

// GRPARSE_PAGE_IMAGES=on embeds a downscaled PNG preview of every page
// raster in the page event, so clients can paint boxes over the real
// page.  Off by default: previews add bytes to every page event.  Unlike
// picture images this needs no layout model; it forces rasterization of
// full-digital pages instead.
bool configure_page_images() {
  const bool capture = configured_mode("GRPARSE_PAGE_IMAGES", "off", {"on", "off"}) == "on";
  if (capture) std::println("gRParse page images: enabled");
  return capture;
}

// GRPARSE_OCR_ROTATION=on (default) re-reads a layerless page whose
// first read says the raster was turned (tall line boxes, an upside-down
// classifier vote, or a poor read) at the turns the evidence names and
// keeps the best read; off never re-reads.
bool configure_ocr_rotation() {
  const bool enabled = configured_mode("GRPARSE_OCR_ROTATION", "on", {"on", "off"}) == "on";
  std::println("gRParse OCR orientation recovery: {}",
               enabled ? "enabled" : "disabled (GRPARSE_OCR_ROTATION=off)");
  return enabled;
}

}  // namespace

EmbeddingConfig read_embedding_config(const std::filesystem::path& models_dir) {
  EmbeddingConfig config;
  const auto backend = configured_mode("GRPARSE_EMBEDDING_BACKEND", "off",
                                       {"off", "cpu", "openvino", "tensorrt"});
  if (backend == "off") return config;
  if (backend == "cpu") config.backend = EmbeddingBackend::cpu;
  if (backend == "openvino") config.backend = EmbeddingBackend::openvino;
  if (backend == "tensorrt") config.backend = EmbeddingBackend::tensorrt;
  const auto directory = collector_env("GRPARSE_EMBEDDING_MODEL_DIR");
  config.model_dir = directory.empty() ? models_dir / "embeddings" : std::filesystem::path(directory);
  const auto device = collector_env("GRPARSE_EMBEDDING_DEVICE");
  if (!device.empty()) config.device = device;
  // Require a native Intel GPU selection; AUTO/HETERO/MULTI could silently
  // route the model to a different device and contradict reported provenance.
  if (config.backend == EmbeddingBackend::openvino) {
    const bool indexed_gpu = config.device.starts_with("GPU.") && config.device.size() > 4 &&
        std::all_of(config.device.begin() + 4, config.device.end(),
                    [](unsigned char c) { return c >= '0' && c <= '9'; });
    if (config.device != "GPU" && !indexed_gpu) {
      throw std::invalid_argument("GRPARSE_EMBEDDING_DEVICE must be GPU or GPU.<index>");
    }
  }
  config.gpu_index = configured_index("GRPARSE_EMBEDDING_GPU_INDEX", 0);
  config.max_batch_size = configured_size("GRPARSE_EMBEDDING_BATCH_SIZE", 32, 1024);
  config.max_batch_bytes = configured_size("GRPARSE_EMBEDDING_BATCH_BYTES", 1024 * 1024,
                                           64 * 1024 * 1024);
  config.max_response_bytes = configured_size("GRPARSE_EMBEDDING_RESPONSE_BYTES", 64 * 1024 * 1024,
                                              256 * 1024 * 1024);
  return config;
}

ProcessConfig read_process_config() {
  const char* models = std::getenv("GRPARSE_MODELS_DIR");
  const char* address = std::getenv("GRPARSE_LISTEN_ADDRESS");
  return ProcessConfig{
      .listen_address = address == nullptr ? "0.0.0.0:50051" : address,
      .models_dir = models == nullptr ? "/models" : models,
  };
}

WorkerConfig read_worker_config() {
  WorkerConfig workers;
  workers.inference_workers = configured_size("GRPARSE_PAGE_WORKERS", page_worker_count(), 64);
  const unsigned int hardware = std::thread::hardware_concurrency();
  workers.render_workers = configured_size(
      "GRPARSE_RENDER_WORKERS", std::min<size_t>(4, hardware == 0 ? 2 : hardware), 256);
  workers.gpu_index = configured_index("GRPARSE_CUDA_DEVICE", 0);
  // Pooled sessions split the machine instead of each claiming all of it.
  // ONNX Runtime's default is every core per session, so a pool of them is
  // oversubscribed by exactly the worker count - which on small machines
  // costs more than the extra worker earns.  The single shared layout
  // session is exempt and asks for all cores itself.
  workers.cores = hardware == 0 ? 1 : hardware;
  workers.intra_op_threads = configured_index(
      "GRPARSE_INTRA_OP_THREADS",
      static_cast<int>(std::max<size_t>(1, workers.cores / workers.inference_workers)), 1024);
  return workers;
}

GrpcLimits read_grpc_limits() {
  return GrpcLimits{
      .memory_mib = configured_size("GRPARSE_GRPC_MEMORY_MIB", 640, 16384),
      .max_threads = configured_size("GRPARSE_GRPC_MAX_THREADS", 64, 1024),
      // Per connection, not per server: one client channel may have 32 RPCs in
      // flight while the unary executor admits many more across all clients.
      // Deliberate: the cap is a per-peer fairness bound, so a single client
      // cannot fill the conversion queue on its own, and a client that wants
      // more concurrency opens more channels.
      .max_concurrent_streams = configured_size("GRPARSE_MAX_CONCURRENT_STREAMS", 32, 1024),
  };
}

uint64_t read_inflight_byte_budget() {
  // Four of the largest uploads a stream accepts at once, or a few dozen
  // ordinary ones: room for the configured concurrency without letting a
  // burst of large requests outgrow the container.
  constexpr size_t kDefaultBytes = size_t{4} * 1024 * 1024 * 1024;
  constexpr size_t kMaximumBytes = size_t{1} << 40;
  return configured_size("GRPARSE_MAX_INFLIGHT_BYTES", kDefaultBytes, kMaximumBytes);
}

size_t read_remote_fetch_concurrency() {
  // A fetch holds its body and the body's base64 copy, up to
  // GRPARSE_SOURCE_MAX_BYTES and a third more, before the in-flight budget
  // can be charged for them; the slot count is what bounds those bytes.
  return configured_size("GRPARSE_REMOTE_FETCH_CONCURRENCY", kDefaultRemoteFetchConcurrency,
                         1024);
}

uint64_t read_response_byte_cap() {
  // What the server accepts on its own port is what it sends by default: a
  // client built to the same limit can take everything it is sent. The
  // ceiling is the in-flight budget's; a larger message than that fits no
  // transport anyway.
  constexpr size_t kMaximumBytes = size_t{1} << 40;
  return configured_size("GRPARSE_MAX_RESPONSE_BYTES", static_cast<size_t>(kMaxMessageBytes),
                         kMaximumBytes);
}

MetricsConfig read_metrics_config() {
  MetricsConfig metrics;
  // GRPARSE_METRICS_PORT exposes the scheduler counters in Prometheus text
  // format at /metrics.  0 (the default) keeps the listener off; a
  // configured port that cannot be bound fails startup loudly.
  metrics.port = configured_index("GRPARSE_METRICS_PORT", 0, 65535);
  // Pipeline visibility: one metrics line per interval on stdout, where
  // container logging already looks.  0 disables.
  metrics.interval_seconds = configured_index("GRPARSE_METRICS_INTERVAL_SECONDS", 60, 86400);
  return metrics;
}

PageScheduler::Options read_scheduler_options(const WorkerConfig& workers, bool layout_active,
                                              bool classifier_active) {
  // Named assignment on purpose: a positional brace list of nine same-typed
  // sizes is one reordering away from a silent misconfiguration.
  PageScheduler::Options options;
  options.document_queue_capacity = configured_size("GRPARSE_DOCUMENT_QUEUE", 8);
  options.render_queue_capacity = configured_size("GRPARSE_RENDER_QUEUE", 8);
  options.inference_queue_capacity = configured_size("GRPARSE_INFERENCE_QUEUE", 4);
  options.assembly_queue_capacity = configured_size("GRPARSE_ASSEMBLY_QUEUE", 8);
  options.render_workers = workers.render_workers;
  options.inference_workers = workers.inference_workers;
  options.assembly_workers = configured_size("GRPARSE_ASSEMBLY_WORKERS", 2, 64);
  options.page_window = configured_size("GRPARSE_PAGE_WINDOW", 4, 64);
  options.max_active_documents = configured_size("GRPARSE_MAX_ACTIVE_DOCUMENTS", 32, 1024);
  options.capture_picture_images = configure_picture_images(layout_active);
  options.capture_page_images = configure_page_images();
  // OCR DPI for image rectangles on text-layer pages; at or below the render
  // DPI (200) they are read from the page raster, as before this setting.
  options.ocr_image_dpi = static_cast<double>(
      configured_size("GRPARSE_OCR_IMAGE_DPI", static_cast<size_t>(kDefaultOcrImageDpi), 1200));
  options.barcode_mode = configure_barcode_mode(layout_active, classifier_active);
  options.orientation.enabled = configure_ocr_rotation();
  // Read per input; read here too so a malformed value fails startup.
  max_image_pixels();
  remote_pdf_backend_target();
  return options;
}

CollectorTargets read_collector_targets() {
  ChartDerenderOptions derender;
  derender.target = collector_env("GRPARSE_ENRICH_TARGET");
  derender.timeout = std::chrono::milliseconds(
      configured_size("GRPARSE_ENRICH_TIMEOUT_MS", 5000, 600000));
  derender.vlm_endpoint = collector_env("GRPARSE_ENRICH_VLM_ENDPOINT");
  // auto lets the enrich service pick the formula prompt by model; the others
  // pin it (codeformula = Docling's "<formula>" token, for like-for-like runs).
  namespace enrichv1 = ai::pipestream::enrich::v1;
  const std::string formula_prompt = configured_mode("GRPARSE_ENRICH_FORMULA_PROMPT", "auto",
                                                     {"auto", "codeformula", "latex", "latex_hint"});
  if (formula_prompt == "codeformula") derender.formula_prompt = enrichv1::FORMULA_PROMPT_CODEFORMULA_TOKEN;
  if (formula_prompt == "latex") derender.formula_prompt = enrichv1::FORMULA_PROMPT_LATEX;
  if (formula_prompt == "latex_hint") {
    derender.formula_prompt = enrichv1::FORMULA_PROMPT_LATEX_WITH_TEXT_HINT;
  }
  VlmConvertOptions vlm;
  vlm.target = collector_env("GRPARSE_VLM_CONVERT_TARGET");
  // The leg gets the per-page budget for every page it sends, up to the
  // whole-leg ceiling (vlm_leg_budget). A VLM endpoint decodes one page at a
  // time, so a long document needs far longer than a short one.
  vlm.timeout = std::chrono::milliseconds(
      configured_size("GRPARSE_VLM_CONVERT_TIMEOUT_MS", 3600000, 86400000));
  vlm.page_timeout = std::chrono::milliseconds(
      configured_size("GRPARSE_VLM_CONVERT_PAGE_TIMEOUT_MS", 120000, 3600000));
  vlm.endpoint = collector_env("GRPARSE_VLM_CONVERT_ENDPOINT");
  LightonOcrOptions lighton;
  lighton.target = collector_env("GRPARSE_LIGHTON_TARGET");
  lighton.timeout = std::chrono::milliseconds(
      configured_size("GRPARSE_LIGHTON_TIMEOUT_MS", 300000, 3600000));
  // The checkpoint grpc-lighton-ocr serves (its GRPC_LIGHTON_MODEL); the
  // wire names it on every call and the peer refuses any other.
  if (configured_mode("GRPARSE_LIGHTON_MODEL", "0.8b", {"0.8b", "4b"}) == "4b") {
    lighton.model = ai::pipestream::lightonocr::v1::LIGHTON_MODEL_4B;
  }
  return CollectorTargets{
      .libreoffice = collector_env("GRPARSE_LIBREOFFICE_TARGET"),
      .asr = collector_env("GRPARSE_ASR_TARGET"),
      .asr_model = collector_env("GRPARSE_ASR_MODEL"),
      .email = collector_env("GRPARSE_EMAIL_TARGET"),
      .xml = collector_env("GRPARSE_XML_TARGET"),
      .ebcdic = collector_env("GRPARSE_EBCDIC_TARGET"),
      .epub = collector_env("GRPARSE_EPUB_TARGET"),
      .markup = collector_env("GRPARSE_MARKUP_TARGET"),
      .lol_html = collector_env("GRPARSE_LOL_HTML_TARGET"),
      .fastwarc = collector_env("GRPARSE_FASTWARC_TARGET"),
      .pdf = collector_env("GRPARSE_PDF_TARGET"),
      .calamine = collector_env("GRPARSE_CALAMINE_TARGET"),
      // The chart derender leg through grpc-enrich: off unless a target
      // is named; the timeout bounds the whole leg per parse.
      .derender = std::move(derender),
      // Which chart-extraction presets, engines and custom configs a
      // Convert request may use (docling-serve's five chart settings).
      .chart_policy = chart_extraction_policy_from_env(
          [](const char* name) -> const char* { return std::getenv(name); }),
      // Which ocr_preset names a Convert request may use (docling-serve's
      // OCR preset settings, custom presets included).
      .ocr_policy = ocr_preset_policy_from_env(
          [](const char* name) -> const char* { return std::getenv(name); }),
      // The VLM convert leg through grpc-vlm-convert: off unless a target
      // is named; PROCESSING_PIPELINE_VLM requires it.
      .vlm = std::move(vlm),
      // The LightOnOCR leg through grpc-lighton-ocr: off unless a target is
      // named; a VLM request naming the LightOnOCR model then goes there.
      .lighton = std::move(lighton),
      // Request-named model endpoints: off unless the operator opts in.
      .enable_remote_services =
          configured_mode("GRPARSE_ENABLE_REMOTE_SERVICES", "off", {"on", "off"}) == "on",
      // How many HTTP/2 connections each collector is dialed over, and the
      // client keepalive of every collector and backend channel.
      .channel_options = CollectorChannelOptions{
          .channels = configured_size("GRPARSE_COLLECTOR_CHANNELS", kDefaultCollectorChannels,
                                      kMaxCollectorChannels),
          .keepalive_time = configured_milliseconds(
              "GRPARSE_COLLECTOR_KEEPALIVE_TIME_MS", kDefaultCollectorKeepaliveTimeMs,
              kMinCollectorKeepaliveTimeMs, kMaxCollectorKeepaliveTimeMs),
          .keepalive_timeout = configured_milliseconds(
              "GRPARSE_COLLECTOR_KEEPALIVE_TIMEOUT_MS", kDefaultCollectorKeepaliveTimeoutMs,
              kMinCollectorKeepaliveTimeoutMs, kMaxCollectorKeepaliveTimeoutMs),
      },
  };
}

void report_collector_targets(const CollectorTargets& targets, bool layout_active,
                              bool classifier_active) {
  const auto report_collector = [](const char* name, const std::string& target) {
    std::println("gRParse {} collector: {}", name,
                 target.empty() ? "not configured" : target);
  };
  report_collector("libreoffice", targets.libreoffice);
  report_collector("asr", targets.asr);
  if (!targets.asr.empty()) {
    std::println("gRParse asr model: {}",
                 targets.asr_model.empty() ? "NOT CONFIGURED (GRPARSE_ASR_MODEL)"
                                           : targets.asr_model);
  }
  report_collector("email", targets.email);
  report_collector("xml", targets.xml);
  report_collector("ebcdic", targets.ebcdic);
  report_collector("epub", targets.epub);
  report_collector("markup", targets.markup);
  report_collector("lol-html", targets.lol_html);
  report_collector("fastwarc", targets.fastwarc);
  report_collector("pdf", targets.pdf);
  report_collector("calamine", targets.calamine);
  std::println("gRParse collector channels: {} per collector (GRPARSE_COLLECTOR_CHANNELS), "
               "keepalive {} ms (GRPARSE_COLLECTOR_KEEPALIVE_TIME_MS), {} ms timeout "
               "(GRPARSE_COLLECTOR_KEEPALIVE_TIMEOUT_MS)",
               targets.channel_options.channels, targets.channel_options.keepalive_time.count(),
               targets.channel_options.keepalive_timeout.count());
  if (targets.derender.enabled()) {
    std::println("gRParse chart derender (enrich): {} ({} ms{})", targets.derender.target,
                 targets.derender.timeout.count(),
                 targets.derender.vlm_endpoint.empty()
                     ? std::string()
                     : ", vlm " + redacted_endpoint(targets.derender.vlm_endpoint));
  } else {
    std::println("gRParse chart derender (enrich): not configured");
  }
  {
    std::string presets;
    for (const std::string& id : targets.ocr_policy.preset_ids()) {
      presets += (presets.empty() ? "" : ", ") + id;
    }
    std::println("gRParse OCR preset policy: default {}, presets [{}]",
                 ocr_kind_name(targets.ocr_policy.settings().default_preset), presets);
  }
  {
    const ChartExtractionPolicy& policy = targets.chart_policy;
    std::string presets;
    for (const std::string& id : policy.preset_ids()) {
      presets += (presets.empty() ? "" : ", ") + id;
    }
    const auto default_preset = policy.resolve("default");
    std::println("gRParse chart extraction policy: default {} ({}{}), presets [{}], engines {}, "
                 "custom config {}",
                 policy.settings().default_preset,
                 default_preset.has_value() && !default_preset->model.empty()
                     ? default_preset->model
                     : "endpoint default model",
                 default_preset.has_value() && !default_preset->vlm_endpoint.empty()
                     ? ", vlm " + redacted_endpoint(default_preset->vlm_endpoint)
                     : std::string(),
                 presets,
                 policy.settings().allowed_engines.has_value() ? "restricted" : "any",
                 policy.settings().allow_custom_config ? "allowed" : "disabled");
  }
  if (targets.vlm.enabled()) {
    std::println("gRParse vlm convert: {} ({} ms a page (GRPARSE_VLM_CONVERT_PAGE_TIMEOUT_MS), "
                 "at most {} ms a document (GRPARSE_VLM_CONVERT_TIMEOUT_MS){})",
                 targets.vlm.target, targets.vlm.page_timeout.count(), targets.vlm.timeout.count(),
                 targets.vlm.endpoint.empty()
                     ? std::string()
                     : ", endpoint " + redacted_endpoint(targets.vlm.endpoint));
  } else {
    std::println("gRParse vlm convert: not configured");
  }
  if (targets.lighton.enabled()) {
    std::println("gRParse lighton ocr: {} ({} ms, {})", targets.lighton.target,
                 targets.lighton.timeout.count(),
                 ai::pipestream::lightonocr::v1::LightonModel_Name(targets.lighton.model));
  } else {
    std::println("gRParse lighton ocr: not configured");
  }
  std::println("gRParse request-named remote services: {}",
               targets.enable_remote_services
                   ? "enabled (GRPARSE_ENABLE_REMOTE_SERVICES=on)"
                   : "disabled (picture_description_api.url and an http(s) "
                     "vlm_pipeline_model_api.url are refused)");
  if (!targets.libreoffice.empty()) {
    std::println("gRParse office CV enrichment: {}",
                 layout_active ? "enabled (layout"
                                     + std::string(classifier_active ? " + figure classes" : "")
                                     + ")"
                               : "disabled (layout is disabled)");
  }
}

void report_retired_settings() {
  if (std::getenv("GRPARSE_POI_TARGET") != nullptr) {
    std::println(stderr,
                 "gRParse warning: GRPARSE_POI_TARGET is set but ignored; grPOIc is no "
                 "longer used and libreoffice is the office text collector");
  }
}

EngineInventory read_engine_inventory(const BuiltEngines& built,
                                      const EmbeddingConfig& embeddings) {
  const auto switched_off = [](const char* setting) {
    return pass_setting(setting) == PassSetting::kOff;
  };
  const bool layout_off = switched_off("GRPARSE_LAYOUT");
  const auto state = [](bool was_built, bool off) {
    return was_built ? EngineState::kLoaded : off ? EngineState::kDisabled : EngineState::kNotLoaded;
  };
  return EngineInventory{
      .ocr = EngineState::kLoaded,
      .layout = state(built.layout, layout_off),
      .table_structure =
          state(built.table_structure, layout_off || switched_off("GRPARSE_TABLE_STRUCTURE")),
      .figure_classifier =
          state(built.figure_classifier, layout_off || switched_off("GRPARSE_FIGURE_CLASSES")),
      .embeddings = state(built.embeddings, embeddings.backend == EmbeddingBackend::disabled),
  };
}

std::string openvino_device_setting() { return configured_openvino_device(); }

std::string placement_runtimes() {
  std::vector<std::string> runtimes;
  for (const grparse::OrtPlacement& placement : grparse::ort_placements()) {
    const std::string name(grparse::ort_ep_name(placement.actual));
    if (std::ranges::find(runtimes, name) == runtimes.end()) runtimes.push_back(name);
  }
  if (runtimes.empty()) return "no image models";
  std::string text;
  for (const std::string& name : runtimes) text += (text.empty() ? "" : ", ") + name;
  return text;
}

void report_model_placements() {
  for (const grparse::OrtPlacement& placement : grparse::ort_placements()) {
    std::println("gRParse model placement: {} on {}", placement.model,
                 grparse::describe_placement(placement));
  }
}

CallExecutor::Options read_executor_options() {
  // The unary surfaces run on gRPC's callback API, so their parsing blocks
  // on this pool instead of on an event-manager thread. A worker spends
  // nearly all its life waiting on the scheduler or on a collector, so the
  // count bounds concurrent conversions rather than CPU use; past the queue
  // a conversion is refused with RESOURCE_EXHAUSTED instead of queued behind
  // its own deadline.
  CallExecutor::Options executor_options;
  executor_options.workers = configured_size("GRPARSE_UNARY_WORKERS", 16, 512);
  executor_options.queue_capacity = configured_size("GRPARSE_UNARY_QUEUE", 64, 4096);
  return executor_options;
}

StreamingLimits read_streaming_limits() {
  // StreamProcessDocument's own bounds. The stream cap counts open calls
  // server wide, where GRPARSE_MAX_CONCURRENT_STREAMS counts them per
  // connection; the pool runs every stream's plan and collector legs, so
  // the threads a stream costs come out of it instead of out of the OS.
  // Size the pool at or above the stream cap times the common leg count.
  StreamingLimits limits;
  limits.max_active_streams = configured_size("GRPARSE_MAX_ACTIVE_STREAMS", 64, 4096);
  limits.executor.workers = configured_size("GRPARSE_STREAM_WORKERS", 64, 4096);
  limits.executor.queue_capacity = configured_size("GRPARSE_STREAM_QUEUE", 256, 4096);
  return limits;
}

TaskRegistryOptions read_task_registry_options() {
  TaskRegistryOptions options;
  options.max_tasks = configured_size("GRPARSE_MAX_TASKS", kDefaultMaxTasks, 65536);
  options.result_ttl = std::chrono::seconds(configured_size(
      "GRPARSE_TASK_RESULT_TTL_SECONDS", static_cast<size_t>(kDefaultTaskResultTtl.count()),
      7 * 24 * 3600));
  options.max_watchers = configured_size("GRPARSE_MAX_WATCHERS", kDefaultMaxTaskWatchers, 65536);
  return options;
}

std::optional<RepairOptions> configure_repair() {
  const char* configured = std::getenv("GRPARSE_REPAIR");
  const std::string mode = configured == nullptr ? "on" : configured;
  if (mode != "on" && mode != "off" && mode != "debug") {
    throw std::invalid_argument("GRPARSE_REPAIR must be on, off, or debug");
  }
  if (mode == "off") {
    std::println("gRParse document repair: disabled (GRPARSE_REPAIR=off)");
    return std::nullopt;
  }
  RepairOptions options;
  options.log_report = mode == "debug";
  std::println("gRParse document repair: enabled{}",
               options.log_report ? " with per-document log lines (GRPARSE_REPAIR=debug)" : "");
  return options;
}

std::unique_ptr<OcrEnginePool> build_engine_pool(const std::filesystem::path& models,
                                                 size_t worker_count, int gpu_index) {
  const char* configured = std::getenv("GRPARSE_ORT_EP");
  const std::string ep = configured == nullptr || *configured == '\0' ? "cuda" : configured;
  // In a build that carries native TensorRT a CUDA selection runs the image
  // models on TensorRT and creates no ONNX Runtime session for them, so
  // ONNX Runtime's own CUDA provider is neither needed nor asked about.
  const bool tensorrt = grparse::native_tensorrt_build();
  if (ep == "cuda") {
    if (!tensorrt && !provider_available("CUDAExecutionProvider")) {
      throw std::invalid_argument(
          "GRPARSE_ORT_EP=cuda: this build's ONNX Runtime has no CUDA execution provider "
          "(available: " + available_providers() + ")");
    }
    auto pool = build_pool_with(grparse::OrtEp::kCuda, models, worker_count, gpu_index);
    std::println("gRParse OCR execution provider: {} (device {})",
                 tensorrt ? "TensorRT on CUDA" : "CUDA", gpu_index);
    return pool;
  }
  if (ep == "openvino") {
    if (!provider_available("OpenVINOExecutionProvider")) {
      throw std::invalid_argument(
          "GRPARSE_ORT_EP=openvino: this build's ONNX Runtime has no OpenVINO execution "
          "provider (available: " + available_providers() + "); use the image built from "
          "Dockerfile.openvino");
    }
    auto pool = build_pool_with(grparse::OrtEp::kOpenVino, models, worker_count, gpu_index);
    std::println("gRParse OCR execution provider: OpenVINO ({})", configured_openvino_device());
    return pool;
  }
  if (ep == "hailo") return build_hailo_pool(models, worker_count);
  if (ep == "cpu") {
    auto pool = build_pool_with(grparse::OrtEp::kCpu, models, worker_count, gpu_index);
    std::println("gRParse OCR execution provider: CPU (GRPARSE_ORT_EP=cpu)");
    return pool;
  }
  if (ep == "auto") {
    // Refused by name, like the passes' auto (#410): it started on the CPU
    // when a GPU failed to initialize, and the same host could come up on a
    // GPU one start and on the CPU the next (#409).
    throw std::invalid_argument(
        "GRPARSE_ORT_EP=auto is no longer accepted: it started on the CPU when a GPU failed to "
        "initialize. Name the device: cuda, openvino or cpu");
  }
  throw std::invalid_argument("GRPARSE_ORT_EP must be cuda, openvino, hailo or cpu");
}

std::unique_ptr<LayoutEngine> build_layout_engine(const std::filesystem::path& models_dir) {
  const PassSetting setting = pass_setting("GRPARSE_LAYOUT");
  const grparse::LayoutModel selection = grparse::configured_layout_model();
  // On the Hailo device the anchor-free detector is a HEF; the query detector
  // stays an ONNX file on CPU (src/hailo/hailo_placement.cpp says why).
  const bool on_hailo = grparse::ort_ep_selection().ep == grparse::OrtEp::kHailo &&
                        selection == grparse::LayoutModel::kPicoDet;
  const std::filesystem::path model =
      on_hailo ? hailo_hef(grparse::hailo::ModelId::kLayoutAnchorFree)
               : models_dir / grparse::layout_model_file(selection);
  if (setting == PassSetting::kOff) {
    std::println("gRParse layout: disabled (GRPARSE_LAYOUT=off)");
    return nullptr;
  }
  require_pass_model("GRPARSE_LAYOUT",
                     std::format("layout (GRPARSE_LAYOUT_MODEL={})",
                                 grparse::layout_model_name(selection)),
                     model);
  // One session serves every inference worker.
  auto engine = std::make_unique<grparse::LayoutEngine>(model, selection);
  std::println("gRParse layout: enabled ({}, {} labels, one shared session, {})",
               grparse::layout_model_name(selection), engine->labels().size(), model.string());
  return engine;
}

std::unique_ptr<TableStructureEnginePool> build_table_structure_pool(
    const std::filesystem::path& models_dir, size_t worker_count, bool layout_active) {
  const PassSetting setting = pass_setting("GRPARSE_TABLE_STRUCTURE");
  const std::filesystem::path model = models_dir / "slanet_plus.onnx";
  if (setting == PassSetting::kOff) {
    std::println("gRParse table structure: disabled (GRPARSE_TABLE_STRUCTURE=off)");
    return nullptr;
  }
  if (!layout_active) {
    if (setting == PassSetting::kOnByName) {
      throw std::invalid_argument(
          "GRPARSE_TABLE_STRUCTURE=on needs layout enabled to find table regions");
    }
    // Said whether or not the model file is there: the pass is off either
    // way, and the log is where an operator reads which passes run.
    std::println("gRParse table structure: disabled (GRPARSE_LAYOUT=off)");
    return nullptr;
  }
  require_pass_model("GRPARSE_TABLE_STRUCTURE", "table structure", model);
  auto pool = std::make_unique<grparse::TableStructureEnginePool>(model, worker_count);
  std::println("gRParse table structure: enabled ({} sessions, {})", pool->size(),
               model.string());
  return pool;
}

std::unique_ptr<FigureClassifierPool> build_figure_classifier_pool(
    const std::filesystem::path& models_dir, size_t worker_count, bool layout_active) {
  const PassSetting setting = pass_setting("GRPARSE_FIGURE_CLASSES");
  // On the Hailo device the classifier is a HEF, not the ONNX file.
  const std::filesystem::path model =
      grparse::ort_ep_selection().ep == grparse::OrtEp::kHailo
          ? hailo_hef(grparse::hailo::ModelId::kFigureClasses)
          : models_dir / "figure_classifier.onnx";
  if (setting == PassSetting::kOff) {
    std::println("gRParse figure classes: disabled (GRPARSE_FIGURE_CLASSES=off)");
    return nullptr;
  }
  if (!layout_active) {
    if (setting == PassSetting::kOnByName) {
      throw std::invalid_argument(
          "GRPARSE_FIGURE_CLASSES=on needs layout enabled to find figure regions");
    }
    std::println("gRParse figure classes: disabled (GRPARSE_LAYOUT=off)");
    return nullptr;
  }
  require_pass_model("GRPARSE_FIGURE_CLASSES", "figure classifier", model);
  auto pool = std::make_unique<grparse::FigureClassifierPool>(model, worker_count);
  std::println("gRParse figure classes: enabled ({} sessions, {})", pool->size(),
               model.string());
  return pool;
}

}  // namespace grparse
