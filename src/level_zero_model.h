#pragma once

// The image models on the Level Zero graph runtime (src/levelzero/) behind
// the InferenceModel interface: the OCR nets, the figure classifier and the
// layout detectors.  Built only where the runtime is (GRPARSE_TABLE_LEVEL_ZERO).

#include <filesystem>
#include <memory>
#include <string>

#include "grparse_inference_model.h"

namespace grparse {

// The Level Zero GPU an OpenVINO device names: GPU is 0, GPU.<n> is n; -1 for any other device.
int level_zero_gpu(const std::string& device);

// Level Zero GPU `gpu` as its driver names it: the device's name and PCI
// address (#413), for the placement list.  Opens the device when nothing has
// yet, and throws like make_level_zero_model when it cannot.
DeviceIdentity level_zero_identity(int gpu);

struct LevelZeroModelOptions {
  bool fp16 = false;          // GraphOptions::fp16
  bool reduce_rows = false;   // GraphOptions::reduce_rows
  bool poison_arena = false;  // GraphOptions::poison_arena, for the check binaries
  bool split_sums = false;    // GraphOptions::split_sums
};

// The model at `path` on GPU `gpu`.  A model with the query detector's
// second input, orig_target_sizes, takes the two inputs the ONNX file
// declares (the page as bytes, [1, 3, H, W], and its [1, 2] size) and
// returns the file's outputs with its types: the size is bound to 1 x 1
// when the graph is lowered, and the boxes, which the graph then leaves in
// [0, 1], are multiplied by the page's size here, the multiplication the
// graph ends with.  Any other model takes one float input.  Throws naming
// the cause when the model does not lower or a kernel does not build;
// nothing else is tried.
std::unique_ptr<InferenceModel> make_level_zero_model(const std::filesystem::path& path, int gpu,
                                                      const LevelZeroModelOptions& options = {});

}  // namespace grparse
