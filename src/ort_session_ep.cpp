#include "grparse_session_ep.h"

#include "grparse_inference_model.h"
#include "model_placement.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <format>
#include <mutex>
#include <optional>
#include <print>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace grparse {
namespace {

// ONNX Runtime's release builds for Linux send usage events to Microsoft for
// as long as the process runs, and keep a device id in the user's cache
// directory. This switch is read when the process makes its first Ort::Env,
// so it is set before main. Env::DisableTelemetryEvents is no substitute: by
// then the sender runs, and it keeps running.
[[maybe_unused]] const bool ort_telemetry_off =
    ::setenv("ORT_DISABLE_TELEMETRY", "1", 1) == 0;

std::mutex selection_mutex;
OrtEpSelection current_selection;
bool explicitly_selected = false;
std::atomic<uint64_t> hook_invocations{0};
std::atomic<uint64_t> ep_fallbacks{0};
std::atomic<uint64_t> ep_build_retries{0};
std::atomic<int> injected_build_failures{0};
std::atomic<int> intra_op_threads{0};

OrtEpSelection selection_copy() {
  std::lock_guard<std::mutex> lock(selection_mutex);
  return current_selection;
}

// One initial build plus two retries for a model on the OpenVINO provider.
// Its toolchain fails intermittently even on a healthy host, and most of
// those failures are transient, so a small bounded retry converts most
// would-be crashes into successful GPU builds; retrying stays on the GPU.
// What the retry cannot fix is the other failure class: heap corruption and
// longjmp-across-stack inside the toolchain kill the process outright, with
// no exception to catch; those stay fatal (see README "Intel GPUs").
constexpr int kEpBuildMaxAttempts = 3;

// The one lock OvCompileGate takes.  Deliberately not the selection mutex:
// session builds read the selection, so holding this while building must
// never block a caller that only wants to change or read it.
std::mutex compile_mutex;

void append_cuda(Ort::SessionOptions& options, int device) {
  Ort::CUDAProviderOptions cuda_options;
  std::unordered_map<std::string, std::string> settings;
  for (auto& [key, value] :
       cuda_provider_options(device, cuda_conv_search(), cuda_tf32_enabled())) {
    settings.emplace(std::move(key), std::move(value));
  }
  cuda_options.Update(settings);
  options.AppendExecutionProvider_CUDA_V2(*cuda_options);
}

// Resolves what a session actually asks for: its own explicit count, or the
// process-wide one, or nothing at all (ONNX Runtime's every-core default).
int resolved_intra_op_threads(int requested) {
  if (requested == kIntraOpAllCores) return 0;
  if (requested > 0) return requested;
  return intra_op_threads.load();
}

// Every session this process builds asks for the same optimization level; the
// engines differ in their models, not in how ORT should compile them.
Ort::SessionOptions session_options(OrtPrecision precision, int threads) {
  Ort::SessionOptions options;
  options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_EXTENDED);
  append_execution_provider(options, -1, precision, threads);
  return options;
}

// The CPU-only options make_session and the patched OCR nets build with.
void configure_cpu_options(Ort::SessionOptions& options, int requested_intra_op_threads) {
  options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_EXTENDED);
  const int threads = resolved_intra_op_threads(requested_intra_op_threads);
  if (threads > 0) options.SetIntraOpNumThreads(threads);
}

bool build_failure_injection_pending() {
  return injected_build_failures.load(std::memory_order_relaxed) > 0;
}

// Throws the synthetic failure while the test-injection counter is positive.
// Only the ort_session_ep test sets that counter; production builds never
// throw here.
void throw_if_build_failure_injected() {
  if (injected_build_failures.load(std::memory_order_relaxed) > 0) {
    injected_build_failures.fetch_sub(1, std::memory_order_relaxed);
    throw std::runtime_error("injected transient execution-provider build failure");
  }
}

// Short growing backoff with jitter, so several sessions whose builds fail
// together do not retry in lockstep and hammer the same JIT compiler.
std::chrono::milliseconds ep_retry_backoff(int failed_attempt) {
  thread_local std::mt19937 rng(std::random_device{}());
  std::uniform_int_distribution<int> jitter(0, 100);
  return std::chrono::milliseconds(100 * failed_attempt + jitter(rng));
}

// Runs `attempt` up to kEpBuildMaxAttempts times, returning the first
// success; after the last attempt the exception escapes.  Retries are scoped
// to the OpenVINO provider, whose toolchain fails intermittently even on a
// healthy host and whose retry stays on the GPU; every other provider keeps
// its single-attempt behavior.  The test-injection counter opts into retries
// too, so the loop is exercisable without a GPU.  `what` names the model in
// the retry log lines.
template <typename Build>
decltype(auto) build_with_ep_retries(std::string_view what, OrtEp ep, Build&& attempt) {
  const bool retryable = ep == OrtEp::kOpenVino || build_failure_injection_pending();
  for (int attempt_number = 1;; ++attempt_number) {
    try {
      return std::forward<Build>(attempt)();
    } catch (const std::exception& error) {
      if (!retryable || attempt_number >= kEpBuildMaxAttempts) throw;
      ep_build_retries.fetch_add(1);
      std::println(stderr,
                   "gRParse {}: the {} execution provider failed to build it (attempt {}/{}, "
                   "{}); retrying",
                   what, ort_ep_name(ep), attempt_number, kEpBuildMaxAttempts, error.what());
      std::this_thread::sleep_for(ep_retry_backoff(attempt_number));
    }
  }
}

}  // namespace

bool native_tensorrt_build() {
#ifdef GRPARSE_NATIVE_TENSORRT
  return true;
#else
  return false;
#endif
}

// GRPARSE_CUDA_TF32: "off" (the default) computes convolutions and matmuls in
// full FP32; "on" allows TF32, the ONNX Runtime default on Ampere and newer.
// On 101 ACM papers TF32 moved layout detections near the threshold on an
// RTX 4080 (3 papers with one picture more or less than the CPU and B70
// runs); FP32 removed those differences for +18% total time.  Any other value
// throws.
bool cuda_tf32_enabled() {
  const char* value = std::getenv("GRPARSE_CUDA_TF32");
  if (value == nullptr || *value == '\0') return false;
  const std::string mode = value;
  if (mode == "on") return true;
  if (mode == "off") return false;
  throw std::invalid_argument("GRPARSE_CUDA_TF32 must be on or off");
}

std::string_view cuda_conv_search_name(CudaConvSearch search) {
  switch (search) {
    case CudaConvSearch::kHeuristic: return "heuristic";
    case CudaConvSearch::kExhaustive: return "exhaustive";
    case CudaConvSearch::kDefault: return "default";
  }
  throw std::invalid_argument("Unknown CudaConvSearch value");
}

CudaConvSearch parse_cuda_conv_search(const char* value) {
  if (value == nullptr || *value == '\0') return CudaConvSearch::kHeuristic;
  const std::string_view configured(value);
  for (const CudaConvSearch search :
       {CudaConvSearch::kHeuristic, CudaConvSearch::kExhaustive, CudaConvSearch::kDefault}) {
    if (configured == cuda_conv_search_name(search)) return search;
  }
  throw std::invalid_argument("GRPARSE_CUDA_CONV_SEARCH must be heuristic, exhaustive, or default");
}

CudaConvSearch cuda_conv_search() {
  return parse_cuda_conv_search(std::getenv("GRPARSE_CUDA_CONV_SEARCH"));
}

std::vector<std::pair<std::string, std::string>> cuda_provider_options(int device,
                                                                      CudaConvSearch search,
                                                                      bool use_tf32) {
  std::string algo_search;
  switch (search) {
    case CudaConvSearch::kHeuristic: algo_search = "HEURISTIC"; break;
    case CudaConvSearch::kExhaustive: algo_search = "EXHAUSTIVE"; break;
    case CudaConvSearch::kDefault: algo_search = "DEFAULT"; break;
  }
  if (algo_search.empty()) {
    throw std::invalid_argument("Unknown CudaConvSearch value");
  }
  return {
      {"device_id", std::to_string(device)},
      {"arena_extend_strategy", "kNextPowerOfTwo"},
      {"gpu_mem_limit", std::to_string(2ULL * 1024ULL * 1024ULL * 1024ULL)},
      {"cudnn_conv_algo_search", std::move(algo_search)},
      {"cudnn_conv_use_max_workspace", "1"},
      {"do_copy_in_default_stream", "1"},
      {"use_tf32", use_tf32 ? "1" : "0"},
  };
}

namespace {

std::optional<int> parse_nonnegative_decimal(std::string_view text) {
  if (text.empty()) return std::nullopt;
  for (const char letter : text) {
    if (letter < '0' || letter > '9') return std::nullopt;
  }
  int value = -1;
  const char* const begin = text.data();
  const char* const end = begin + text.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end || value < 0) return std::nullopt;
  return value;
}

}  // namespace

std::string parse_openvino_device(const char* configured) {
  const std::string device = configured == nullptr || *configured == '\0' ? "GPU" : configured;
  if (device == "CPU") return device;
  for (const std::string_view family : {"GPU", "NPU"}) {
    if (!device.starts_with(family)) continue;
    const std::string_view rest = std::string_view(device).substr(family.size());
    if (rest.empty()) return device;
    if (rest.front() == '.' && parse_nonnegative_decimal(rest.substr(1)).has_value()) {
      return device;
    }
  }
  throw std::invalid_argument(
      "GRPARSE_OPENVINO_DEVICE must be GPU, GPU.<n>, NPU, NPU.<n> or CPU (got " + device +
      "); AUTO, HETERO, MULTI and BATCH device lists can move work to CPU on their own");
}

int openvino_gpu_index(std::string_view device) {
  if (device == "GPU") return 0;
  if (!device.starts_with("GPU.")) return -1;
  return parse_nonnegative_decimal(device.substr(4)).value_or(-1);
}

std::string_view ort_ep_name(OrtEp ep) {
  switch (ep) {
    case OrtEp::kCuda: return "CUDA";
    case OrtEp::kTensorRt: return "TensorRT";
    case OrtEp::kOpenVino: return "OpenVINO";
    case OrtEp::kLevelZero: return "LevelZero";
    case OrtEp::kTurboEmbed: return "TurboEmbed";
    case OrtEp::kCpu: break;
  }
  return "CPU";
}

void set_ort_ep_selection(OrtEpSelection selection) {
  if (selection.ep == OrtEp::kTensorRt) {
    throw std::invalid_argument(
        "TensorRT is not a selection: select CUDA in a build that carries native TensorRT");
  }
  if (selection.ep == OrtEp::kLevelZero) {
    throw std::invalid_argument("Level Zero is not a selection: select OpenVINO on a GPU device");
  }
  if (selection.ep == OrtEp::kTurboEmbed) {
    throw std::invalid_argument(
        "turboembed is not a selection: it is the embedding backend (GRPARSE_TURBOEMBED_TARGET)");
  }
  std::lock_guard<std::mutex> lock(selection_mutex);
  current_selection = std::move(selection);
  explicitly_selected = true;
}

OrtEpSelection ort_ep_selection() {
  std::lock_guard<std::mutex> lock(selection_mutex);
  return current_selection;
}

uint64_t ep_hook_invocations() { return hook_invocations.load(); }

uint64_t ep_fallback_count() { return ep_fallbacks.load(); }

uint64_t ep_build_retry_count() { return ep_build_retries.load(); }

void ort_ep_test_inject_build_failures(int failures) {
  injected_build_failures.store(failures < 0 ? 0 : failures, std::memory_order_relaxed);
}

OvCompileGate::OvCompileGate() {
  if (ort_ep_selection().ep == OrtEp::kOpenVino) lock_ = std::unique_lock<std::mutex>(compile_mutex);
}

OvCompileGate::~OvCompileGate() = default;

namespace {

// GRPARSE_OCR_BATCH when set, 1 to 256; 0 when it is not.
size_t configured_ocr_batch() {
  static const size_t configured = [] {
    const char* value = std::getenv("GRPARSE_OCR_BATCH");
    if (value == nullptr || *value == '\0') return size_t{0};
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (*end != '\0' || parsed < 1 || parsed > 256) {
      throw std::invalid_argument("GRPARSE_OCR_BATCH must be an integer between 1 and 256");
    }
    return static_cast<size_t>(parsed);
  }();
  return configured;
}

}  // namespace

size_t ocr_batch_size() {
  const size_t configured = configured_ocr_batch();
  if (configured != 0) return configured;
  return ort_ep_selection().ep == OrtEp::kCuda || level_zero_ocr() ? 16 : 1;
}

size_t ocr_direction_batch_size() {
  const size_t configured = configured_ocr_batch();
  if (configured != 0) return configured;
  return level_zero_ocr() ? 256 : ocr_batch_size();
}

void set_ort_intra_op_threads(int threads) { intra_op_threads.store(threads > 0 ? threads : 0); }

int ort_intra_op_threads() { return intra_op_threads.load(); }

void append_execution_provider(Ort::SessionOptions& options, int legacy_gpu_index) {
  // Only the patched RapidOCR nets' setGpuIndex calls this overload, on
  // session options they no longer build from: under native TensorRT the
  // nets run through src/inference_model.cpp, so the hook counts and appends
  // nothing, and ONNX Runtime's CUDA provider is never loaded.  The same
  // where they run on the Level Zero graph runtime: appending the OpenVINO
  // provider there would load it and its GPU plugin for a session nobody
  // builds.
  if ((native_tensorrt_build() && ort_ep_selection().ep == OrtEp::kCuda) || level_zero_ocr()) {
    hook_invocations.fetch_add(1);
    return;
  }
  append_execution_provider(options, legacy_gpu_index, OrtPrecision::kProviderDefault,
                            kIntraOpProcessDefault);
}

void append_execution_provider(Ort::SessionOptions& options, int legacy_gpu_index,
                               OrtPrecision precision, int requested_intra_op_threads) {
  hook_invocations.fetch_add(1);
  const int threads = resolved_intra_op_threads(requested_intra_op_threads);
  if (threads > 0) options.SetIntraOpNumThreads(threads);
  OrtEpSelection selection;
  bool selected = false;
  {
    std::lock_guard<std::mutex> lock(selection_mutex);
    selection = current_selection;
    selected = explicitly_selected;
  }
  if (!selected) {
    // Upstream RapidOcrOnnx behaviour for callers that never chose a provider.
    if (legacy_gpu_index >= 0) append_cuda(options, legacy_gpu_index);
    return;
  }
  switch (selection.ep) {
    case OrtEp::kCuda:
      append_cuda(options, selection.cuda_device);
      return;
    case OrtEp::kOpenVino: {
      // Throws if this ONNX Runtime build lacks the OpenVINO provider or the
      // device cannot initialize; make_session decides what that costs.
      std::unordered_map<std::string, std::string> openvino_options{
          {"device_type", selection.openvino_device}};
      // The GPU plugin picks half precision on its own.  A session that says
      // it needs single precision gets it, on every device.
      if (precision == OrtPrecision::kFloat32) openvino_options["precision"] = "FP32";
      if (!selection.openvino_cache_dir.empty()) {
        openvino_options["cache_dir"] = selection.openvino_cache_dir;
      }
      // The OpenVINO plugin runs its own subgraphs on its own pool, so the
      // ONNX Runtime intra-op setting above never reaches them; this is the
      // knob that does.
      if (threads > 0) openvino_options["num_of_threads"] = std::to_string(threads);
      // Every node runs on the OpenVINO device or the session does not
      // build: without this, nodes the provider does not claim run on ONNX
      // Runtime's CPU provider with no error and no log line.
      apply_strict_placement(options, OrtEp::kOpenVino);
      options.AppendExecutionProvider_OpenVINO_V2(openvino_options);
      return;
    }
    case OrtEp::kTensorRt:  // never selections (set_ort_ep_selection refuses them)
    case OrtEp::kLevelZero:
    case OrtEp::kTurboEmbed:
    case OrtEp::kCpu:
      return;
  }
}

std::runtime_error ep_refusal(std::string_view what, const std::filesystem::path& model_path,
                              std::string_view detail) {
  const OrtEpSelection selection = selection_copy();
  ep_fallbacks.fetch_add(1);
  std::string message = std::format(
      "gRParse {}: the {} execution provider ({}) refused {} ({}); GPU placement is strict "
      "and this model will not run on CPU",
      what, ort_ep_name(selection.ep), device_label(selection.ep, selection),
      model_path.string(), detail);
  std::println(stderr, "{}", message);
  return std::runtime_error(message);
}

std::runtime_error tensorrt_refusal(std::string_view what, const std::filesystem::path& model_path,
                                    std::string_view detail) {
  ep_fallbacks.fetch_add(1);
  std::string message = std::format(
      "gRParse {}: TensorRT (CUDA device {}) refused {} ({}); GPU placement is strict and this "
      "model will not run on ONNX Runtime or on CPU",
      what, selection_copy().cuda_device, model_path.string(), detail);
  std::println(stderr, "{}", message);
  return std::runtime_error(message);
}

namespace {

// In a build that carries native TensorRT a CUDA selection belongs to it
// alone: the image models go through make_inference_model, and nothing may
// build an ONNX Runtime CUDA session beside or instead of an engine.
void refuse_ort_session_under_tensorrt(OrtEp ep, std::string_view what,
                                       const std::filesystem::path& model_path) {
  if (!native_tensorrt_build() || ep != OrtEp::kCuda) return;
  throw tensorrt_refusal(what, model_path,
                         "this build runs CUDA selections on TensorRT and builds no ONNX "
                         "Runtime session for them");
}

}  // namespace

void apply_strict_placement(Ort::SessionOptions& options, OrtEp ep) {
  if (ep == OrtEp::kOpenVino) options.AddConfigEntry(kDisableCpuEpFallbackKey, "1");
}

namespace {

// Hands a session's placement to the caller that asked for it, or keeps it
// counted for the life of the process.
void hand_over(PlacementHandle handle, PlacementHandle* placement) {
  if (placement != nullptr) {
    *placement = std::move(handle);
  } else {
    handle.keep();
  }
}

}  // namespace

Ort::Session make_session(Ort::Env& env, const std::filesystem::path& model_path,
                          std::string_view what, OrtPrecision precision,
                          int intra_op_threads) {
  return make_session(env, model_path, what, precision, intra_op_threads, nullptr);
}

Ort::Session make_session(Ort::Env& env, const std::filesystem::path& model_path,
                          std::string_view what, OrtPrecision precision, int intra_op_threads,
                          PlacementHandle* placement) {
  const OrtEp ep = ort_ep_selection().ep;
  refuse_ort_session_under_tensorrt(ep, what, model_path);
  // A CPU failure is a broken model file, deterministic, and the caller wants
  // the error now, so CPU builds skip the retry loop.  The test-injection
  // counter routes through it anyway so the tests can exercise retries
  // without a GPU.
  if (ep == OrtEp::kCpu && !build_failure_injection_pending()) {
    Ort::Session session = make_cpu_session(env, model_path, intra_op_threads);
    hand_over(record_placement(what, OrtEp::kCpu, {}), placement);
    return session;
  }
  Ort::Session session{nullptr};
  try {
    session = build_with_ep_retries(what, ep, [&]() -> Ort::Session {
      // The OpenVINO provider compiles the model inside the Session
      // constructor; serialize those compiles process-wide, one attempt at a
      // time.  The gate is per attempt so the backoff sleeps between attempts
      // never block another session's build.
      const OvCompileGate compile_gate;
      if (ep == OrtEp::kCpu) {
        // Only reachable under test failure injection.
        throw_if_build_failure_injected();
        return make_cpu_session(env, model_path, intra_op_threads);
      }
      Ort::SessionOptions options = session_options(precision, intra_op_threads);
      throw_if_build_failure_injected();
      return Ort::Session(env, model_path.c_str(), options);
    });
  } catch (const std::exception& error) {
    if (ep == OrtEp::kCpu) throw;
    // Strict placement: no CPU rebuild.  The model either runs on the
    // provider the process selected or the build fails, loudly and counted.
    throw ep_refusal(what, model_path, error.what());
  }
  hand_over(record_placement(what, ep, {}), placement);
  return session;
}

Ort::Session* make_rapidocr_session(Ort::Env& env, const std::filesystem::path& model_path,
                                    std::string_view what, int num_thread) {
  return make_rapidocr_session(env, model_path, what, num_thread, nullptr);
}

Ort::Session* make_rapidocr_session(Ort::Env& env, const std::filesystem::path& model_path,
                                    std::string_view what, int num_thread,
                                    PlacementHandle* placement) {
  const OrtEp ep = ort_ep_selection().ep;
  refuse_ort_session_under_tensorrt(ep, what, model_path);
  const auto cpu_build = [&]() -> Ort::Session* {
    Ort::SessionOptions options;
    configure_cpu_options(options, num_thread);
    return new Ort::Session(env, model_path.c_str(), options);
  };
  // A CPU failure is a broken model file, deterministic, and the caller wants
  // the error now, so CPU builds skip the retry loop.  The test-injection
  // counter routes through it anyway so the tests can exercise retries
  // without a GPU.
  if (ep == OrtEp::kCpu && !build_failure_injection_pending()) {
    Ort::Session* session = cpu_build();
    hand_over(record_placement(what, OrtEp::kCpu, {}), placement);
    return session;
  }
  // After the retries exhaust, the refusal propagates out of the net's
  // initModel and takes the engine down with a clear error.  No OCR model
  // ever degrades to CPU.
  Ort::Session* session = nullptr;
  try {
    session = build_with_ep_retries(what, ep, [&]() -> Ort::Session* {
      // Same gate discipline as make_session: one attempt under the gate at
      // a time, backoff sleeps outside it.
      const OvCompileGate compile_gate;
      if (ep == OrtEp::kCpu) {
        // Only reachable under test failure injection.
        throw_if_build_failure_injected();
        return cpu_build();
      }
      // The same options the patched nets used to configure themselves: the
      // central provider hook with the net's own thread count, exactly what
      // cpu_build() honours, so a provider never changes the threading.
      Ort::SessionOptions options;
      options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_EXTENDED);
      append_execution_provider(options, -1, OrtPrecision::kProviderDefault, num_thread);
      throw_if_build_failure_injected();
      return new Ort::Session(env, model_path.c_str(), options);
    });
  } catch (const std::exception& error) {
    if (ep == OrtEp::kCpu) throw;
    throw ep_refusal(what, model_path, error.what());
  }
  hand_over(record_placement(what, ep, {}), placement);
  return session;
}

Ort::Session make_cpu_session(Ort::Env& env, const std::filesystem::path& model_path,
                              int intra_op_threads) {
  Ort::SessionOptions cpu_options;
  configure_cpu_options(cpu_options, intra_op_threads);
  return Ort::Session(env, model_path.c_str(), cpu_options);
}

Ort::Session make_pinned_cpu_session(Ort::Env& env, const std::filesystem::path& model_path,
                                     std::string_view what, std::string_view reason,
                                     int intra_op_threads) {
  if (reason.empty()) {
    throw std::invalid_argument(std::format("gRParse {}: a CPU pin needs a reason", what));
  }
  Ort::Session session = make_cpu_session(env, model_path, intra_op_threads);
  const OrtEp requested = ort_ep_selection().ep;
  if (requested != OrtEp::kCpu) {
    std::println(stderr, "gRParse {}: pinned to CPU under the {} execution provider ({})", what,
                 ort_ep_name(requested), reason);
  }
  record_placement(what, OrtEp::kCpu, requested == OrtEp::kCpu ? std::string_view{} : reason)
      .keep();
  return session;
}

}  // namespace grparse
