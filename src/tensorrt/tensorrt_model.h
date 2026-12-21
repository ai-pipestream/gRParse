#pragma once

// The native TensorRT backend of grparse::InferenceModel
// (compat/grparse_inference_model.h): one engine per model file for the
// whole process, built at startup or loaded from the engine cache, run
// through execution contexts on the device memory of a lease shared by every
// engine on the device (run_leases.h).

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "grparse_inference_model.h"

namespace grparse::trt {

struct TensorRtModelSpec {
  std::filesystem::path model;
  // Names the model in logs, errors and metrics.
  std::string what;
  std::vector<ShapeProfile> profiles;
  int cuda_device = 0;
  bool tf32 = false;
};

// A handle on the process's engine for this model, building or loading the
// engine on first use.  Every handle of one (model, profiles, device, tf32)
// shares the engine and its weights on the GPU; calls from several handles
// run concurrently, up to GRPARSE_TENSORRT_RUNS at once per device, each on
// its own execution context.  A run short of device memory waits for it
// (run_leases.h) and fails with InferenceMemoryExhausted only after
// GRPARSE_TENSORRT_MEMORY_WAIT_SECONDS.
//
// Throws std::runtime_error with TensorRT's or CUDA's own message when the
// device is missing, the model does not import, or the engine does not
// build, and InferenceMemoryExhausted when the device cannot hold one run of
// the engine.  No other runtime is tried.
std::unique_ptr<InferenceModel> make_tensorrt_model(const TensorRtModelSpec& spec);

// Whether CUDA device `cuda_device` exists and initializes; `detail` gets
// CUDA's own message when it does not.
bool device_present(int cuda_device, std::string* detail);

// CUDA device `cuda_device` as the CUDA runtime names it: the card's name
// and its PCI address (#413), for the placement list.  Throws like
// make_tensorrt_model for a device that does not exist.
DeviceIdentity device_identity(int cuda_device);

// How the process's engines came to be, for the startup log and the suite
// that proves the cache works.
struct EngineCounts {
  uint64_t built = 0;
  uint64_t loaded_from_cache = 0;
};
EngineCounts engine_counts();

}  // namespace grparse::trt
