#pragma once

// The CUDA side of RunLeases (run_leases.h): what one lease holds on the
// device, and the one lease set per CUDA device that every engine of the
// process runs on.  Internal to the backend.

#include <cstddef>
#include <memory>
#include <vector>

#include "run_leases.h"
#include "trt_common.h"

namespace grparse::trt {

// One concurrent run's device state: its stream, the activation memory the
// engine's contexts are lent for the run, and the input and output buffers,
// indexed inputs first, then outputs.  Each only grows until trim().
struct LeaseState {
  Stream stream;
  DeviceBuffer scratch;
  std::vector<std::unique_ptr<DeviceBuffer>> io;

  // The buffer for I/O tensor `index`, created on first use.
  DeviceBuffer& io_buffer(size_t index);
  // Frees the scratch and the I/O buffers; the stream stays.
  void trim();
};

using DeviceLeases = RunLeases<LeaseState>;

// The lease set of CUDA device `device`, made on first use with the options
// of run_lease_options_from_env().  Call with `device` current.  Never
// destroyed, for the reason the engine registry is not (tensorrt_model.cpp).
DeviceLeases& device_leases(int device);

}  // namespace grparse::trt
