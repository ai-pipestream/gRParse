#pragma once

// The placement ledger's internals (src/model_placement.cpp).  The public
// half (OrtPlacement, PlacementHandle, record_native_placement,
// record_level_zero_placement, ort_placements, model_run_counter) is in
// compat/grparse_session_ep.h, beside the session builders that record into
// it.

#include <string>
#include <string_view>

#include "grparse_session_ep.h"

namespace grparse {

// One more session of `what` built for `actual` under the current
// selection; the same (model, requested, actual, device, identity, pin)
// joins the same entry.  The handle takes the session back when destroyed.
[[nodiscard]] PlacementHandle record_placement(std::string_view what, OrtEp actual,
                                               std::string_view pin_reason,
                                               const DeviceIdentity& identity = {});

// The device a placement on `ep` names under `selection`: the CUDA index
// for CUDA and TensorRT, the OpenVINO device for OpenVINO and Level Zero,
// empty on CPU.  Refusal messages name it too.
std::string device_label(OrtEp ep, const OrtEpSelection& selection);

// The startup line's part after the model name: "LevelZero (GPU; Intel(R)
// Graphics [0xe223] at PCI 0000:03:00.0), 2 sessions" or "CPU, 1 session,
// pinned to CPU under OpenVINO: <reason>".
std::string describe_placement(const OrtPlacement& placement);

}  // namespace grparse
