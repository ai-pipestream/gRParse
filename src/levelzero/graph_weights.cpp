// The weights again, in the order the kernels of each precision read them
// fastest.  The layouts of GraphOptions::split_sums are in graph_runtime_more.cpp.
#include <algorithm>
#include <cstring>

#include "levelzero/graph_runtime_internal.h"

namespace grparse::levelzero::graph {
namespace {

uint16_t half_bits(float value) {
  const _Float16 narrow = static_cast<_Float16>(value);
  uint16_t bits = 0;
  std::memcpy(&bits, &narrow, sizeof(bits));
  return bits;
}

}  // namespace

// FP16 mode: the weight block narrowed index for index (constants read as
// activations), and every GEMM-shaped node's weights as gemm_xmx's A
// operand, each 64-byte aligned: [outputs padded to 64][terms padded to 32],
// a dense convolution's [co][ci*kh*kw] as stored, a MatMul's [K][N] transposed.
void GraphModel::build_fp16_weights() {
  std::vector<uint16_t> narrow(ir_.weights.size() + kArenaSlack, 0);
  for (size_t i = 0; i < ir_.weights.size(); ++i) narrow[i] = half_bits(ir_.weights[i]);
  weights_real_ = device_.allocate(narrow.size() * sizeof(uint16_t));
  device_.upload(weights_real_, narrow.data(), narrow.size() * sizeof(uint16_t));
  std::vector<uint16_t> packed;
  xmx_offsets_.assign(ir_.nodes.size(), SIZE_MAX);
  for (size_t index = 0; index < ir_.nodes.size(); ++index) {
    const IrNode& node = ir_.nodes[index];
    const bool conv = node.op == IrOp::kConv && node.groups == 1;
    if (!conv && node.op != IrOp::kMatMulConst) continue;
    const size_t terms = size_t(node.k);
    const size_t outputs = conv ? size_t(node.out_channels) : size_t(node.n);
    const size_t kp = (terms + 31) / 32 * 32, mp = (outputs + 63) / 64 * 64;
    xmx_offsets_[index] = packed.size();
    packed.resize(packed.size() + mp * kp, 0);
    uint16_t* a = packed.data() + xmx_offsets_[index];
    for (size_t o = 0; o < outputs; ++o) {
      for (size_t t = 0; t < terms; ++t) {
        a[o * kp + t] = half_bits(conv ? ir_.weights[node.weights + o * terms + t]
                                       : ir_.weights[node.weights + t * outputs + o]);
      }
    }
  }
  xmx_ = static_cast<uint16_t*>(device_.allocate(std::max<size_t>(packed.size(), 32) * sizeof(uint16_t)));
  device_.upload(xmx_, packed.data(), packed.size() * sizeof(uint16_t));
}

// Every dense stride-1 size-keeping convolution's weights as conv_planes_xmx
// reads them: [tap][co padded to 16][ci padded to 32], zero filled.
void GraphModel::build_plane_weights() {
  std::vector<uint16_t> packed;
  planes_offsets_.assign(ir_.nodes.size(), SIZE_MAX);
  for (size_t index = 0; index < ir_.nodes.size(); ++index) {
    const IrNode& node = ir_.nodes[index];
    if (node.op != IrOp::kConv || node.groups != 1 || node.stride_h != 1 || node.stride_w != 1 ||
        2 * node.pad_h != node.kernel_h - 1 || 2 * node.pad_w != node.kernel_w - 1) {
      continue;
    }
    const size_t taps = size_t(node.kernel_h) * size_t(node.kernel_w), ci = size_t(node.k) / taps;
    const size_t co = size_t(node.out_channels), cip = (ci + 31) / 32 * 32, cop = (co + 15) / 16 * 16;
    planes_offsets_[index] = packed.size();
    packed.resize(packed.size() + taps * cop * cip, 0);
    uint16_t* a = packed.data() + planes_offsets_[index];
    for (size_t o = 0; o < co; ++o) {
      for (size_t i = 0; i < ci; ++i) {
        for (size_t t = 0; t < taps; ++t) {
          a[(t * cop + o) * cip + i] = half_bits(ir_.weights[node.weights + (o * ci + i) * taps + t]);
        }
      }
    }
  }
  planes_ = static_cast<uint16_t*>(device_.allocate(std::max<size_t>(packed.size(), 32) * sizeof(uint16_t)));
  device_.upload(planes_, packed.data(), packed.size() * sizeof(uint16_t));
}

// Every pointwise convolution's weights as its conv_pointwise kernel reads
// them: [ci][co padded to the node's tile], zero filled, so the weights one
// input channel contributes to a tile of outputs are one run.
void GraphModel::build_pointwise_weights() {
  std::vector<float> packed;
  pointwise_offsets_.assign(ir_.nodes.size(), SIZE_MAX);
  for (size_t index = 0; index < ir_.nodes.size(); ++index) {
    const IrNode& node = ir_.nodes[index];
    if (node.op != IrOp::kConv || node.groups != 1 || node.kernel_h != 1 || node.kernel_w != 1 ||
        node.stride_h != 1 || node.stride_w != 1 || node.pad_h != 0 || node.pad_w != 0 || node.pad_h_end != 0 ||
        node.pad_w_end != 0) {
      continue;
    }
    const size_t ci = size_t(node.k), co = size_t(node.out_channels), tile = pointwise_tile(node.out_channels);
    const size_t cop = (co + tile - 1) / tile * tile;
    pointwise_offsets_[index] = packed.size();
    packed.resize(packed.size() + ci * cop, 0.0F);
    float* wt = packed.data() + pointwise_offsets_[index];
    for (size_t o = 0; o < co; ++o) {
      for (size_t i = 0; i < ci; ++i) wt[i * cop + o] = ir_.weights[node.weights + o * ci + i];
    }
  }
  pointwise_ = static_cast<float*>(device_.allocate(std::max<size_t>(packed.size(), 64) * sizeof(float)));
  device_.upload(pointwise_, packed.data(), packed.size() * sizeof(float));
}

}  // namespace grparse::levelzero::graph
