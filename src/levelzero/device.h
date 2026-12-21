#pragma once

// One Intel GPU opened through Level Zero, shared by the table structure
// encoder and decoder: the driver, device and context, the module builder,
// and device memory that lives as long as the process.

#include <level_zero/ze_api.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

#include "levelzero/memory_wait.h"

namespace grparse::levelzero {

// A descriptor with its structure type set and every other field zero.
template <typename Desc>
Desc ze_desc(ze_structure_type_t type) {
  Desc desc{};
  desc.stype = type;
  return desc;
}

std::string ze_name(ze_result_t result);

// Throws std::runtime_error naming `step` when `result` is a failure: for
// setup, where the caller turns it into a refusal.
void ze_check(ze_result_t result, std::string_view step);

class Device {
 public:
  // The process's handle on GPU `gpu_index` (the n-th Level Zero GPU).
  static Device& shared(int gpu_index);

  explicit Device(int gpu_index);
  ~Device();
  Device(const Device&) = delete;
  Device& operator=(const Device&) = delete;

  ze_device_handle_t device() const { return device_; }
  ze_context_handle_t context() const { return context_; }
  // "Level Zero GPU <n> (<device name>)".
  const std::string& description() const { return description_; }
  // The device's name as the driver reports it.
  const std::string& name() const { return name_; }
  // The device's PCI address as the driver reports it ("0000:03:00.0",
  // the sysfs form), empty when the driver does not answer the PCI query.
  const std::string& pci_address() const { return pci_address_; }

  // A module from SPIR-V, built for this device; throws with the build log.
  // Built once for each SPIR-V blob and kept with the device: every model
  // that asks for the same blob shares the module and creates kernels of
  // its own from it.  The build runs under a lock of this device alone,
  // which nothing else takes, so it cannot deadlock with the OpenVINO
  // compile gate or a session's own lock.
  ze_module_handle_t module(const unsigned char* spirv, size_t size, std::string_view what);
  // A kernel of `module` with its group size set.
  ze_kernel_handle_t kernel(ze_module_handle_t module, const char* name, uint32_t x, uint32_t y, uint32_t z);
  struct Block {
    void* memory = nullptr;
    size_t bytes = 0;
  };
  // Device memory, freed with the device or sooner by its owner (zeMemFree).
  // A device without room for it is waited for (memory_wait.h), and
  // InferenceMemoryExhausted thrown when the wait is over.
  void* allocate(size_t bytes) { return allocate(bytes, bytes, nullptr).memory; }
  // The same for `most` bytes, or `least` when there is no room for that.
  // `asking` is the model this is for, whose own memory is in use.
  Block allocate(size_t least, size_t most, const void* asking);
  // Submits `list` and returns the driver's answer; a submission the device
  // has no memory for is waited for likewise.
  ze_result_t submit(ze_command_queue_handle_t queue, ze_command_list_handle_t list, ze_fence_handle_t fence,
                     const void* asking);
  MemoryReclaimers& reclaimers() { return reclaimers_; }
  // Copies `bytes` from host memory to device memory and waits for it.
  void upload(void* device_memory, const void* host, size_t bytes);
  // Host memory the device reads and writes directly, freed with the device
  // or sooner by its owner; waited for like device memory.
  void* allocate_host(size_t bytes);

 private:
  ze_driver_handle_t driver_ = nullptr;
  ze_device_handle_t device_ = nullptr;
  ze_context_handle_t context_ = nullptr;
  std::string description_;
  std::string name_;
  std::string pci_address_;
  const MemoryWaitOptions memory_wait_ = memory_wait_options_from_env();
  MemoryReclaimers reclaimers_;
  std::mutex modules_mutex_;
  std::map<const unsigned char*, ze_module_handle_t> modules_;  // by SPIR-V blob
};

}  // namespace grparse::levelzero
