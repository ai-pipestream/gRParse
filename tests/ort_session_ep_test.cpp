#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <unistd.h>

#include "grparse_inference_model.h"
#include "grparse_session_ep.h"
#include "support/check.h"
#include "support/tiny_onnx_model.h"

namespace {

using grparse_test::require;
using grparse_test::require_equal;

int threads_running() {
  const std::filesystem::directory_iterator tasks("/proc/self/task");
  return static_cast<int>(std::distance(begin(tasks), end(tasks)));
}

// ONNX Runtime sends usage events unless ORT_DISABLE_TELEMETRY is set before
// the first Env of the process: it starts a thread and writes a device id
// below the home directory then. This runs before any other Env is made.
void verify_onnx_runtime_reports_to_nobody() {
  std::string home = (std::filesystem::temp_directory_path() / "ort-home-XXXXXX").string();
  require(::mkdtemp(home.data()) != nullptr, "a home directory of its own");
  ::setenv("HOME", home.c_str(), 1);
  ::unsetenv("XDG_CACHE_HOME");
  const int threads = threads_running();
  {
    const Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "grparse-test");
    require_equal(threads_running(), threads, "an Env starts no thread");
  }
  require(std::filesystem::is_empty(home), "an Env writes nothing below the home directory");
  std::filesystem::remove_all(home);
}

// The selection state and the hook counter are process-global and the
// explicit-selection latch never resets, so the checks run in one fixed
// order: default state first, then the legacy (never-selected) path, then
// explicit selections.

void verify_default_selection_is_cpu() {
  grparse::OrtEpSelection selection = grparse::ort_ep_selection();
  require(selection.ep == grparse::OrtEp::kCpu,
          "the default execution provider is CPU");
  require(selection.cuda_device == 0,
          "the default CUDA device index is zero");
  require(selection.openvino_device == "GPU",
          "the default OpenVINO device type is GPU");
  require(grparse::ep_hook_invocations() == 0,
          "no session has passed through the hook yet");
}

void verify_legacy_negative_index_appends_nothing_but_counts() {
  // Upstream semantics before any explicit selection: a negative GPU index
  // means CPU. The options must stay usable and the hook must still count,
  // because a zero count is how the server detects an unpatched dependency.
  Ort::SessionOptions options;
  grparse::append_execution_provider(options, -1);
  require(grparse::ep_hook_invocations() == 1,
          "the legacy CPU path counts one hook invocation");
  grparse::append_execution_provider(options, -1);
  require(grparse::ep_hook_invocations() == 2,
          "every call increments the invocation count by one");
}

void verify_selection_round_trips_and_copies() {
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kCpu;
  selection.cuda_device = 3;
  selection.openvino_device = "NPU";
  grparse::set_ort_ep_selection(selection);
  // Mutating the caller's struct after the set must not leak through.
  selection.cuda_device = 9;
  selection.openvino_device = "CPU";
  grparse::OrtEpSelection stored = grparse::ort_ep_selection();
  require(stored.ep == grparse::OrtEp::kCpu,
          "the stored selection keeps its provider");
  require(stored.cuda_device == 3,
          "the stored selection keeps its CUDA device index");
  require(stored.openvino_device == "NPU",
          "the stored selection keeps its OpenVINO device type");
}

void verify_explicit_cpu_overrides_legacy_gpu_index() {
  // An explicit CPU selection wins over a legacy GPU index: nothing is
  // appended (appending CUDA here would throw on a CPU-only ONNX Runtime),
  // and the hook still counts the session.
  uint64_t before = grparse::ep_hook_invocations();
  Ort::SessionOptions options;
  grparse::append_execution_provider(options, 5);
  require(grparse::ep_hook_invocations() == before + 1,
          "the explicit CPU path counts its hook invocation");
}

void verify_latest_selection_wins() {
  grparse::OrtEpSelection replacement;
  replacement.ep = grparse::OrtEp::kCpu;
  replacement.cuda_device = 1;
  replacement.openvino_device = "GPU.1";
  grparse::set_ort_ep_selection(replacement);
  grparse::OrtEpSelection stored = grparse::ort_ep_selection();
  require(stored.cuda_device == 1 && stored.openvino_device == "GPU.1",
          "a later selection replaces the earlier one");
  uint64_t before = grparse::ep_hook_invocations();
  Ort::SessionOptions options;
  grparse::append_execution_provider(options, -1);
  require(grparse::ep_hook_invocations() == before + 1,
          "the replaced selection still routes through the counting hook");
}

// Where the image models run on Level Zero (the Intel image under an
// OpenVINO GPU selection), the patched nets' hook must not load the OpenVINO
// provider: it counts and appends nothing.  Appending would throw here, on a
// host with no GPU, and on a host with one it would load the plugin for a
// session nobody builds.
void verify_level_zero_hook_loads_no_provider() {
  const grparse::OrtEpSelection kept = grparse::ort_ep_selection();
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kOpenVino;
  selection.openvino_device = "GPU";
  grparse::set_ort_ep_selection(selection);
  if (grparse::level_zero_ocr()) {
    const uint64_t before = grparse::ep_hook_invocations();
    const uint64_t refused = grparse::ep_fallback_count();
    Ort::SessionOptions options;
    grparse::append_execution_provider(options, -1);
    require_equal(grparse::ep_hook_invocations(), before + 1, "the hook still counts under Level Zero");
    require_equal(grparse::ep_fallback_count(), refused, "and refuses nothing");
  }
  grparse::set_ort_ep_selection(kept);
}

// With GRPARSE_OCR_BATCH unset, line crops go 16 to a call under CUDA and
// one at a time under CPU and OpenVINO.
void verify_ocr_batch_size_follows_provider() {
  require(std::getenv("GRPARSE_OCR_BATCH") == nullptr, "the test runs without GRPARSE_OCR_BATCH");
  const grparse::OrtEpSelection kept = grparse::ort_ep_selection();
  require(kept.ep == grparse::OrtEp::kCpu, "the test starts on the CPU provider");
  require_equal(grparse::ocr_batch_size(), size_t{1}, "CPU reads one crop per call");
  grparse::OrtEpSelection other = kept;
  other.ep = grparse::OrtEp::kOpenVino;
  grparse::set_ort_ep_selection(other);
  // On a GPU device the Intel image runs the nets on the Level Zero runtime,
  // which batches as CUDA does; the OpenVINO provider reads one crop per call.
  require_equal(grparse::ocr_batch_size(), grparse::level_zero_ocr() ? size_t{16} : size_t{1},
                "OpenVINO on a GPU reads 16 crops per call on Level Zero and one on the provider");
  other.openvino_device = "CPU";
  grparse::set_ort_ep_selection(other);
  require_equal(grparse::ocr_batch_size(), size_t{1}, "OpenVINO on its CPU device reads one crop per call");
  other.ep = grparse::OrtEp::kCuda;
  grparse::set_ort_ep_selection(other);
  require_equal(grparse::ocr_batch_size(), size_t{16}, "CUDA reads 16 crops per call");
  grparse::set_ort_ep_selection(kept);
}

// The direction net's batch is the line batch on backends that run through
// ONNX Runtime or TensorRT; the Level Zero runtime, which these selections
// do not place the nets on, is the one that raises it.
void verify_direction_batch_follows_line_batch() {
  require(std::getenv("GRPARSE_OCR_BATCH") == nullptr, "the test runs without GRPARSE_OCR_BATCH");
  const grparse::OrtEpSelection kept = grparse::ort_ep_selection();
  grparse::OrtEpSelection other = kept;
  for (const grparse::OrtEp ep : {grparse::OrtEp::kCpu, grparse::OrtEp::kCuda}) {
    other.ep = ep;
    grparse::set_ort_ep_selection(other);
    require_equal(grparse::ocr_direction_batch_size(), grparse::ocr_batch_size(),
                  "the direction batch is the line batch off Level Zero");
  }
  grparse::set_ort_ep_selection(kept);
}

// Runs `build` and returns the message of the exception it must throw.
template <typename Build>
std::string refusal_message(Build&& build) {
  try {
    build();
  } catch (const std::exception& error) {
    return error.what();
  }
  require(false, "a refused provider must throw, never return a session");
  return {};
}

// GRPARSE_CUDA_CONV_SEARCH takes heuristic, exhaustive, or default; unset or
// empty is heuristic, and anything else throws at startup on every provider.
void verify_cuda_conv_search_parses_strictly() {
  using grparse::CudaConvSearch;
  require(std::getenv("GRPARSE_CUDA_CONV_SEARCH") == nullptr,
          "the test runs without GRPARSE_CUDA_CONV_SEARCH");
  require(grparse::cuda_conv_search() == CudaConvSearch::kHeuristic,
          "unset defaults to heuristic");
  require(grparse::parse_cuda_conv_search(nullptr) == CudaConvSearch::kHeuristic,
          "null parses to heuristic");
  require(grparse::parse_cuda_conv_search("") == CudaConvSearch::kHeuristic,
          "empty parses to heuristic");
  require(grparse::parse_cuda_conv_search("heuristic") == CudaConvSearch::kHeuristic,
          "heuristic parses");
  require(grparse::parse_cuda_conv_search("exhaustive") == CudaConvSearch::kExhaustive,
          "exhaustive parses");
  require(grparse::parse_cuda_conv_search("default") == CudaConvSearch::kDefault,
          "default parses");
  for (const CudaConvSearch search :
       {CudaConvSearch::kHeuristic, CudaConvSearch::kExhaustive, CudaConvSearch::kDefault}) {
    const std::string name(grparse::cuda_conv_search_name(search));
    require(grparse::parse_cuda_conv_search(name.c_str()) == search,
            "mode round-trips through name: " + name);
  }
  for (const char* malformed : {"Heuristic", "HEURISTIC", " heuristic", "heuristic ", "fast",
                                "0", "1", "heuristic,exhaustive", "exhaustive\n"}) {
    const std::string message =
        refusal_message([&] { (void)grparse::parse_cuda_conv_search(malformed); });
    require(message.find("GRPARSE_CUDA_CONV_SEARCH") != std::string::npos,
            std::format("{:?} must be refused naming GRPARSE_CUDA_CONV_SEARCH",
                        std::string(malformed)));
  }
}

// Verify the ORT CUDA V2 option table preserves arena/TF32 policy and sets
// cudnn_conv_algo_search + cudnn_conv_use_max_workspace.
void verify_cuda_provider_options() {
  using grparse::CudaConvSearch;
  const auto value_of = [](const std::vector<std::pair<std::string, std::string>>& options,
                           const std::string& key) {
    std::string found;
    int count = 0;
    for (const auto& [name, value] : options) {
      if (name == key) {
        found = value;
        ++count;
      }
    }
    require_equal(count, 1, "CUDA options set " + key + " once");
    return found;
  };
  const auto heuristic = grparse::cuda_provider_options(3, CudaConvSearch::kHeuristic, false);
  require_equal(heuristic.size(), size_t{7}, "CUDA options set seven keys");
  require_equal(value_of(heuristic, "device_id"), "3", "selected CUDA device");
  require_equal(value_of(heuristic, "arena_extend_strategy"), "kNextPowerOfTwo",
                "main arena extend strategy preserved");
  require_equal(value_of(heuristic, "gpu_mem_limit"), "2147483648", "2 GiB arena limit");
  require_equal(value_of(heuristic, "cudnn_conv_algo_search"), "HEURISTIC",
                "heuristic cuDNN search");
  require_equal(value_of(heuristic, "cudnn_conv_use_max_workspace"), "1",
                "max workspace enabled");
  require_equal(value_of(heuristic, "do_copy_in_default_stream"), "1",
                "default stream copies");
  require_equal(value_of(heuristic, "use_tf32"), "0", "TF32 disabled when false");
  require_equal(
      value_of(grparse::cuda_provider_options(0, CudaConvSearch::kExhaustive, true), "use_tf32"),
      "1", "TF32 enabled when true");
  require_equal(
      value_of(grparse::cuda_provider_options(0, CudaConvSearch::kExhaustive, false),
               "cudnn_conv_algo_search"),
      "EXHAUSTIVE", "exhaustive cuDNN search");
  require_equal(
      value_of(grparse::cuda_provider_options(0, CudaConvSearch::kDefault, false),
               "cudnn_conv_algo_search"),
      "DEFAULT", "default cuDNN search");
}

const grparse::OrtPlacement* find_placement(const std::vector<grparse::OrtPlacement>& placements,
                                            std::string_view model) {
  for (const auto& placement : placements) {
    if (placement.model == model) return &placement;
  }
  return nullptr;
}

void verify_make_session_refuses_and_counts() {
  const std::filesystem::path model = grparse_test::write_tiny_model();
  // CUDA is never available in the test binaries (CPU and OpenVINO ONNX
  // Runtime packages reject the provider outright; CI has no GPU for the
  // CUDA package), so a CUDA selection is a refused build every time.  Strict
  // placement: the build throws, counts one refusal, records no placement,
  // and never hands back a CPU session.  Retries are scoped to OpenVINO, so
  // CUDA makes exactly one attempt.
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kCuda;
  grparse::set_ort_ep_selection(selection);
  grparse::reset_ort_placements();
  const uint64_t before = grparse::ep_fallback_count();
  const uint64_t retries_before = grparse::ep_build_retry_count();
  Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "grparse-test");
  const std::string message =
      refusal_message([&] { (void)grparse::make_session(env, model, "tiny test model"); });
  // A build that carries native TensorRT refuses before ONNX Runtime is
  // asked at all: a CUDA selection there never gets an ONNX Runtime session.
  const bool native = grparse::native_tensorrt_build();
  require(message.contains(native ? "TensorRT (CUDA device 0)" : "CUDA execution provider") &&
              message.contains("tiny test model") &&
              message.contains(native ? "will not run on ONNX Runtime or on CPU"
                                      : "will not run on CPU"),
          "the refusal names the backend, the model and the strict policy: " + message);
  require_equal(grparse::ep_fallback_count(), before + 1, "a refused provider counts once");
  require_equal(grparse::ep_build_retry_count(), retries_before,
                "a refused CUDA build is not retried");
  require(grparse::ort_placements().empty(), "a refused build records no placement");
  std::filesystem::remove(model);
}

void verify_make_session_retries_on_openvino_then_refuses() {
  // The OpenVINO provider is unusable in the test binaries too (absent from
  // the CPU package, present but device-less in the OpenVINO package), but
  // it is the retryable provider: three attempts, then the refusal.
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kOpenVino;
  grparse::set_ort_ep_selection(selection);
  grparse::reset_ort_placements();
  const std::filesystem::path model = grparse_test::write_tiny_model();
  const uint64_t before = grparse::ep_fallback_count();
  const uint64_t retries_before = grparse::ep_build_retry_count();
  Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "grparse-test");
  const std::string message =
      refusal_message([&] { (void)grparse::make_session(env, model, "tiny test model"); });
  require(message.contains("OpenVINO execution provider (GPU)"),
          "the refusal names the OpenVINO device: " + message);
  require_equal(grparse::ep_build_retry_count(), retries_before + 2,
                "a refused OpenVINO build retries twice before refusing");
  require_equal(grparse::ep_fallback_count(), before + 1, "the refusal counts once");
  require(grparse::ort_placements().empty(), "a refused build records no placement");
  std::filesystem::remove(model);
}

void verify_strict_placement_options() {
  // The switch that stops ONNX Runtime from running unclaimed nodes on its
  // CPU provider: on for OpenVINO, off for CPU (nothing to fall back from)
  // and CUDA (whose provider keeps shape ops on CPU by design).
  Ort::SessionOptions openvino;
  grparse::apply_strict_placement(openvino, grparse::OrtEp::kOpenVino);
  require(openvino.HasConfigEntry(grparse::kDisableCpuEpFallbackKey) &&
              openvino.GetConfigEntry(grparse::kDisableCpuEpFallbackKey) == "1",
          "OpenVINO sessions refuse CPU-placed nodes");
  for (const grparse::OrtEp ep : {grparse::OrtEp::kCpu, grparse::OrtEp::kCuda}) {
    Ort::SessionOptions options;
    grparse::apply_strict_placement(options, ep);
    require(!options.HasConfigEntry(grparse::kDisableCpuEpFallbackKey),
            "only OpenVINO sessions set the CPU-node switch");
  }
  require(std::string_view(grparse::kDisableCpuEpFallbackKey) == "session.disable_cpu_ep_fallback",
          "the key is ONNX Runtime's own spelling");
}

void verify_cpu_builds_record_placement() {
  // Two builds of one model on one provider are one entry with two sessions:
  // the ledger is what the startup log and grparse_ort_sessions read.
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kCpu;
  grparse::set_ort_ep_selection(selection);
  grparse::reset_ort_placements();
  const std::filesystem::path model = grparse_test::write_tiny_model();
  Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "grparse-test");
  (void)grparse::make_session(env, model, "pooled model");
  (void)grparse::make_session(env, model, "pooled model");
  std::unique_ptr<Ort::Session> net(grparse::make_rapidocr_session(env, model, "ocr net", 1));
  const auto placements = grparse::ort_placements();
  require_equal(placements.size(), size_t{2}, "one entry per model");
  require(placements[0].model == "pooled model" && placements[0].sessions == 2 &&
              placements[0].requested == grparse::OrtEp::kCpu &&
              placements[0].actual == grparse::OrtEp::kCpu && placements[0].pin_reason.empty(),
          "the pooled model has two CPU sessions, first-built order");
  require(placements[1].model == "ocr net" && placements[1].sessions == 1,
          "the OCR builder records its net too");
  std::filesystem::remove(model);
}

// TensorRT is where a model runs under a CUDA selection, never a selection
// itself, and its engines sit in the same ledger as the sessions.
void verify_native_tensorrt_placement_and_refusal() {
  require(grparse::ort_ep_name(grparse::OrtEp::kTensorRt) == "TensorRT", "the backend has a name");
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kTensorRt;
  const std::string rejected = refusal_message([&] { grparse::set_ort_ep_selection(selection); });
  require(rejected.contains("not a selection"), "TensorRT cannot be selected: " + rejected);

  selection.ep = grparse::OrtEp::kCuda;
  selection.cuda_device = 1;
  grparse::set_ort_ep_selection(selection);
  grparse::reset_ort_placements();
  const grparse::DeviceIdentity card{"NVIDIA GeForce RTX 4080", "0000:01:00.0"};
  std::vector<grparse::PlacementHandle> held;
  held.push_back(grparse::record_native_placement("layout", card));
  held.push_back(grparse::record_native_placement("layout", card));
  held.push_back(grparse::record_native_placement("OCR detection", card));
  const auto placements = grparse::ort_placements();
  require_equal(placements.size(), size_t{2}, "one entry per model");
  require(placements[0].model == "layout" && placements[0].sessions == 2 &&
              placements[0].requested == grparse::OrtEp::kCuda &&
              placements[0].actual == grparse::OrtEp::kTensorRt && placements[0].device == "1" &&
              placements[0].identity.name == card.name && placements[0].identity.pci == card.pci &&
              placements[0].pin_reason.empty(),
          "CUDA was asked for, TensorRT runs it, on the selected device as CUDA names it");

  const uint64_t before = grparse::ep_fallback_count();
  const std::string message =
      grparse::tensorrt_refusal("layout", "/models/layout_heron.onnx", "the builder said no").what();
  require(message.contains("TensorRT (CUDA device 1) refused /models/layout_heron.onnx") &&
              message.contains("the builder said no") &&
              message.contains("will not run on ONNX Runtime or on CPU"),
          "the refusal carries the builder's words and the policy: " + message);
  require_equal(grparse::ep_fallback_count(), before + 1, "a TensorRT refusal counts once");

  if (grparse::native_tensorrt_build()) {
    // The patched nets' hook must not load ONNX Runtime's CUDA provider:
    // it counts and appends nothing (this would throw without a GPU).
    const uint64_t hooks = grparse::ep_hook_invocations();
    Ort::SessionOptions options;
    grparse::append_execution_provider(options, 0);
    require_equal(grparse::ep_hook_invocations(), hooks + 1, "the hook still counts");
    const std::filesystem::path model = grparse_test::write_tiny_model();
    Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "grparse-test");
    const std::string net = refusal_message(
        [&] { delete grparse::make_rapidocr_session(env, model, "ocr net", 1); });
    require(net.contains("builds no ONNX Runtime session"),
            "no OCR net gets an ONNX Runtime session under CUDA: " + net);
    std::filesystem::remove(model);
  }
  grparse::reset_ort_placements();
  grparse::set_ort_ep_selection(grparse::OrtEpSelection{});
}

// A model gives its session back when it is destroyed (#413): a pool that
// discards an engine after a device error and builds another must not count
// both.  keep() holds a session for the life of the process, and a handle
// that outlives reset_ort_placements touches nothing.
void verify_placement_handles_give_sessions_back() {
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kOpenVino;
  grparse::set_ort_ep_selection(selection);
  grparse::reset_ort_placements();
  const grparse::DeviceIdentity card{"Intel(R) Graphics [0xe223]", "0000:03:00.0"};
  const auto sessions_of = [](std::string_view model) {
    const auto placements = grparse::ort_placements();
    const grparse::OrtPlacement* found = find_placement(placements, model);
    return found == nullptr ? uint64_t{999} : found->sessions;
  };
  {
    grparse::PlacementHandle first = grparse::record_level_zero_placement("OCR detection", card);
    grparse::PlacementHandle second = grparse::record_level_zero_placement("OCR detection", card);
    require_equal(sessions_of("OCR detection"), uint64_t{2}, "two live models, two sessions");
    first = std::move(second);
    require_equal(sessions_of("OCR detection"), uint64_t{1},
                  "a handle replaced by another gives its session back");
  }
  require_equal(sessions_of("OCR detection"), uint64_t{0}, "a destroyed model counts no more");
  grparse::record_level_zero_placement("layout", card).keep();
  require_equal(sessions_of("layout"), uint64_t{1}, "a kept placement stays counted");
  const auto entries = grparse::ort_placements();
  require(entries.back().actual == grparse::OrtEp::kLevelZero && entries.back().device == "GPU" &&
              entries.back().identity.pci == card.pci,
          "the configured device and the read-back identity are both recorded");

  grparse::PlacementHandle stale = grparse::record_level_zero_placement("figure classes", card);
  grparse::reset_ort_placements();
  grparse::PlacementHandle fresh = grparse::record_level_zero_placement("figure classes", card);
  stale = grparse::PlacementHandle();
  require_equal(sessions_of("figure classes"), uint64_t{1},
                "a handle from before the reset leaves the new entry alone");
  fresh = grparse::PlacementHandle();
  grparse::reset_ort_placements();
  grparse::set_ort_ep_selection(grparse::OrtEpSelection{});
}

// A different device is a different entry, so two cards never merge.
void verify_identity_separates_entries() {
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kCuda;
  grparse::set_ort_ep_selection(selection);
  grparse::reset_ort_placements();
  grparse::record_native_placement("layout", {"card A", "0000:01:00.0"}).keep();
  grparse::record_native_placement("layout", {"card A", "0000:02:00.0"}).keep();
  require_equal(grparse::ort_placements().size(), size_t{2}, "one entry per card");
  grparse::reset_ort_placements();
  grparse::set_ort_ep_selection(grparse::OrtEpSelection{});
}

// Every counter asked for under one name is the same counter, listed once.
void verify_model_run_counters() {
  std::atomic<uint64_t>& first = grparse::model_run_counter("run counter test model");
  std::atomic<uint64_t>& again = grparse::model_run_counter("run counter test model");
  require(&first == &again, "one counter per model name");
  const uint64_t before = first.load();
  again.fetch_add(3);
  uint64_t listed = 0;
  size_t entries = 0;
  for (const auto& [model, runs] : grparse::model_runs()) {
    if (model != "run counter test model") continue;
    listed = runs;
    ++entries;
  }
  require_equal(entries, size_t{1}, "the model is listed once");
  require_equal(listed, before + 3, "the list reads the counter");
}

void verify_pinned_cpu_session_is_declared() {
  // The one way to run on CPU under a GPU selection: a pin with a reason,
  // visible in the ledger as requested=OpenVINO, actual=CPU.
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kOpenVino;
  grparse::set_ort_ep_selection(selection);
  grparse::reset_ort_placements();
  const std::filesystem::path model = grparse_test::write_tiny_model();
  Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "grparse-test");
  const uint64_t before = grparse::ep_fallback_count();
  Ort::Session session =
      grparse::make_pinned_cpu_session(env, model, "pinned model", "test reason");
  require(session.GetInputCount() == 1, "the pinned session loads the model");
  const auto placements = grparse::ort_placements();
  const grparse::OrtPlacement* pinned = find_placement(placements, "pinned model");
  require(pinned != nullptr && pinned->requested == grparse::OrtEp::kOpenVino &&
              pinned->actual == grparse::OrtEp::kCpu && pinned->pin_reason == "test reason" &&
              pinned->device.empty(),
          "the pin is recorded with what was asked for and why");
  require_equal(grparse::ep_fallback_count(), before, "a pin is not a refusal");
  const std::string message = refusal_message(
      [&] { (void)grparse::make_pinned_cpu_session(env, model, "pinned model", ""); });
  require(message.contains("needs a reason"), "a pin without a reason is rejected");
  std::filesystem::remove(model);
}

void verify_make_session_retries_then_succeeds() {
  // The injection hook makes the next N builds throw from inside the build,
  // standing in for the OpenVINO toolchain's intermittent failures.  With a
  // CPU selection (no GPU exists in the test binaries) two injected failures
  // must be retried away and the third attempt must return a working
  // session.
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kCpu;
  grparse::set_ort_ep_selection(selection);
  const std::filesystem::path model = grparse_test::write_tiny_model();
  grparse::ort_ep_test_inject_build_failures(2);
  const uint64_t retries_before = grparse::ep_build_retry_count();
  Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "grparse-test");
  Ort::Session session = grparse::make_session(env, model, "tiny test model");
  require_equal(grparse::ep_build_retry_count(), retries_before + 2,
                "two transient failures count two retries");
  require(session.GetInputCount() == 1 && session.GetOutputCount() == 1,
          "the retried build loads the tiny model");
  std::filesystem::remove(model);
}

void verify_injected_failures_exhaust_and_throw_on_cpu() {
  // More injected failures than attempts: the loop gives up and the CPU
  // policy rethrows the last error.
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kCpu;
  grparse::set_ort_ep_selection(selection);
  const std::filesystem::path model = grparse_test::write_tiny_model();
  grparse::ort_ep_test_inject_build_failures(5);
  const uint64_t retries_before = grparse::ep_build_retry_count();
  Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "grparse-test");
  bool threw = false;
  try {
    (void)grparse::make_session(env, model, "tiny test model");
  } catch (const std::exception&) {
    threw = true;
  }
  require(threw, "exhausted injected failures rethrow");
  require_equal(grparse::ep_build_retry_count(), retries_before + 2,
                "every attempt but the last counts a retry");
  std::filesystem::remove(model);
}

void verify_make_rapidocr_session_retries_then_succeeds() {
  // The patched OCR nets build through this helper; it must retry transient
  // failures the same way make_session does.  Injected failures under a CPU
  // selection exercise the loop without a GPU.
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kCpu;
  grparse::set_ort_ep_selection(selection);
  const std::filesystem::path model = grparse_test::write_tiny_model();
  grparse::ort_ep_test_inject_build_failures(1);
  const uint64_t retries_before = grparse::ep_build_retry_count();
  Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "grparse-test");
  std::unique_ptr<Ort::Session> session =
      std::unique_ptr<Ort::Session>(grparse::make_rapidocr_session(env, model, "test net", 1));
  require_equal(grparse::ep_build_retry_count(), retries_before + 1,
                "the OCR builder retries a transient failure");
  require(session->GetInputCount() == 1 && session->GetOutputCount() == 1,
          "the retried OCR build loads the tiny model");
  std::filesystem::remove(model);
}

void verify_make_rapidocr_session_fails_loudly_on_openvino() {
  // The no-degradation contract: with the OpenVINO provider unusable, the
  // OCR builder must retry and then THROW - never return a CPU session.  A
  // returned CPU session here would be the openvino flavor silently running
  // OCR on CPU.
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kOpenVino;
  grparse::set_ort_ep_selection(selection);
  const std::filesystem::path model = grparse_test::write_tiny_model();
  const uint64_t before = grparse::ep_fallback_count();
  const uint64_t retries_before = grparse::ep_build_retry_count();
  Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "grparse-test");
  bool threw = false;
  try {
    std::unique_ptr<Ort::Session> session(
        grparse::make_rapidocr_session(env, model, "test net", 1));
  } catch (const std::exception&) {
    threw = true;
  }
  require(threw, "an exhausted OCR build throws instead of degrading to CPU");
  require_equal(grparse::ep_build_retry_count(), retries_before + 2,
                "the OCR builder retries twice before giving up");
  require_equal(grparse::ep_fallback_count(), before + 1,
                "the OCR builder counts its refusal like every other builder");
  std::filesystem::remove(model);
}

void verify_openvino_gpu_index() {
  require_equal(grparse::openvino_gpu_index("GPU"), 0, "bare GPU maps to device 0");
  require_equal(grparse::openvino_gpu_index("GPU.0"), 0, "explicit GPU.0 maps to device 0");
  require_equal(grparse::openvino_gpu_index("GPU.12"), 12, "GPU.12 maps to device 12");
  for (const char* refused : {"CPU", "NPU", "NPU.0", "GPU.", "GPU.foo", "GPU.-0", "GPU.-1",
                              "GPU.+1", "GPU.1x", "GPU. 1", "GPU.999999999999999", ""}) {
    require_equal(grparse::openvino_gpu_index(refused), -1,
                  std::string("malformed or non-GPU device is refused: ") + refused);
  }
}

void verify_cpu_selection_failure_does_not_count() {
  grparse::OrtEpSelection selection;
  selection.ep = grparse::OrtEp::kCpu;
  grparse::set_ort_ep_selection(selection);
  const uint64_t before = grparse::ep_fallback_count();
  Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "grparse-test");
  bool threw = false;
  try {
    (void)grparse::make_session(env, "/nonexistent/model.onnx", "tiny test model");
  } catch (const std::exception&) {
    threw = true;
  }
  require(threw, "a missing model on CPU throws");
  require_equal(grparse::ep_fallback_count(), before,
                "a CPU failure is not an execution-provider refusal");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("ort-session-ep-test", "all checks passed", {
      verify_onnx_runtime_reports_to_nobody,
      verify_default_selection_is_cpu,
      verify_legacy_negative_index_appends_nothing_but_counts,
      verify_selection_round_trips_and_copies,
      verify_explicit_cpu_overrides_legacy_gpu_index,
      verify_latest_selection_wins,
      verify_level_zero_hook_loads_no_provider,
      verify_ocr_batch_size_follows_provider,
      verify_direction_batch_follows_line_batch,
      verify_cuda_conv_search_parses_strictly,
      verify_cuda_provider_options,
      verify_make_session_refuses_and_counts,
      verify_openvino_gpu_index,
      verify_cpu_selection_failure_does_not_count,
      verify_make_session_retries_on_openvino_then_refuses,
      verify_strict_placement_options,
      verify_cpu_builds_record_placement,
      verify_native_tensorrt_placement_and_refusal,
      verify_placement_handles_give_sessions_back,
      verify_identity_separates_entries,
      verify_model_run_counters,
      verify_pinned_cpu_session_is_declared,
      verify_make_session_retries_then_succeeds,
      verify_injected_failures_exhaust_and_throw_on_cpu,
      verify_make_rapidocr_session_retries_then_succeeds,
      verify_make_rapidocr_session_fails_loudly_on_openvino,
  });
}
