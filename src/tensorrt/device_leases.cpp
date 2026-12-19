#include "device_leases.h"

#include <map>
#include <mutex>
#include <print>

namespace grparse::trt {

DeviceBuffer& LeaseState::io_buffer(size_t index) {
  while (io.size() <= index) io.push_back(std::make_unique<DeviceBuffer>());
  return *io[index];
}

void LeaseState::trim() {
  // The stream finished its last run before the lease went idle.
  scratch.release();
  io.clear();
}

DeviceLeases& device_leases(int device) {
  static std::mutex mutex;
  static auto* const sets = new std::map<int, std::unique_ptr<DeviceLeases>>();
  std::lock_guard<std::mutex> lock(mutex);
  std::unique_ptr<DeviceLeases>& leases = (*sets)[device];
  if (leases == nullptr) {
    leases = std::make_unique<DeviceLeases>(run_lease_options_from_env());
    std::println(
        "gRParse TensorRT: device {}: {} concurrent run{} share one activation arena "
        "(GRPARSE_TENSORRT_RUNS); a run short of device memory waits up to {} s for it "
        "(GRPARSE_TENSORRT_MEMORY_WAIT_SECONDS)",
        device, leases->size(), leases->size() == 1 ? "" : "s",
        std::chrono::duration_cast<std::chrono::seconds>(leases->options().memory_wait).count());
  }
  return *leases;
}

}  // namespace grparse::trt
