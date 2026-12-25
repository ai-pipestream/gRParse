#pragma once

// An ONNX graph lowered to the operations the Level Zero graph runtime
// (graph_runtime.h) launches.  The lowering fuses what the vision models in
// models/ are built from: a convolution with its batch norm, its bias add and
// its activation (ReLU, HardSigmoid, Sigmoid, and the HardSwish and Swish
// patterns Paddle exports as Add/Clip/Mul/Div and Mul/Sigmoid/Mul); a
// MatMul with its bias add; the LayerNorm pattern (ReduceMean, Sub, Pow,
// ReduceMean, Add, Sqrt, Div, Mul, Add).  Everything else lowers one op to
// one operation.  Shapes stay symbolic: the runtime computes them per call
// from the input shape, so a new input size needs nothing compiled.  The
// shape-computing subgraphs (Shape, Slice, Concat, Cast, Gather, Unsqueeze
// on integers) are marked to run on the host.  An op or attribute the
// lowering does not know fails it, naming the node.
//
// The device holds floats only.  A graph that computes with integers on its
// data (a query detector picks its queries with TopK and gathers by the
// indices; its exporter's floor division is Sign, Equal, Not, Mod, And)
// keeps them as floats holding whole numbers, exact up to 2^24, and sets
// IrGraph::integers: such a graph runs in float, never in half.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "levelzero/onnx_initializers.h"

namespace grparse::levelzero::graph {

// kHardSwish is Paddle's exported pattern, x * clip(x + 3, 0, 6) / 6; kHardSwishOp the ONNX
// operator, x * clip(x / 6 + 0.5, 0, 1).  They round differently, so each keeps its own.
enum class Activation {
  kNone = 0, kHardSwish = 1, kRelu = 2, kHardSigmoid = 3, kSigmoid = 4, kSwish = 5, kHardSwishOp = 6
};

enum class IrOp {
  kConv,           // NCHW, any groups, BN and bias folded, fused activation
  kConvTranspose,  // NCHW, groups 1, stride = kernel, no padding
  kMatMulConst,    // [..., K] x const [K, N] + bias, fused activation
  kMatMul,         // batched, both operands computed, broadcast over leading dims
  kLayerNorm,      // over the last axis, gamma and beta
  kBinary,         // Add Sub Mul Div Pow with broadcasting
  kUnary,          // activation of x (Relu, Sigmoid, HardSigmoid, Clip, Sqrt)
  kGlobalAveragePool,
  kAveragePool,
  kMaxPool,
  kResize,         // nearest, asymmetric, floor
  kScaleMerge,     // x * (1 + s) + nearest(y): inputs x, s, y (s, y may be -1); ints = up factors of x and y
  kConcatScaled,   // channel concat of nearest(x_i) * (1 + s_i): inputs x0, s0, x1, s1, ...; ints = up factors
  kTranspose,
  kSlice,          // a part of a Split: ints = axis, begin, size, and the size of all parts together
  kConcat,
  kSoftmax,        // last axis
  kReduceMean,     // last axis, keepdims
  kReduce,         // sum, max or mean over the last axis; keepdims or not
  kGridSample,     // bilinear, zero padding, align_corners 0: inputs x [N,C,H,W], grid [N,Ho,Wo,2]
  kTopK,           // the k largest of the last axis, sorted; n = 0 their values, 1 their indices
  kGatherElements, // inputs data, indices (integers as floats), along `axis`
  kView,           // Reshape, Squeeze, Unsqueeze, Flatten, Identity, Cast: same data, new shape
  kHost,           // integer shape arithmetic, evaluated on the host
};

// kDivTrunc, kMod, kEqual and kAnd are for integers held as floats: ONNX's integer Div, Mod with
// the divisor's sign, and the two that give 0 or 1.
enum class BinaryOp { kAdd = 0, kSub = 1, kMul = 2, kDiv = 3, kPow = 4, kDivTrunc = 5, kMod = 6, kEqual = 7, kAnd = 8 };
// kSign, kNot and kNonZero (a Cast to bool) likewise; kTrunc is a Cast of floats to integers.
enum class UnaryOp {
  kRelu = 0, kSigmoid = 1, kHardSigmoid = 2, kClip = 3, kSqrt = 4, kHardSwish = 5, kErf = 6, kLog = 7, kSign = 8,
  kNot = 9, kNonZero = 10, kTrunc = 11
};
enum class ReduceOp { kMean = 0, kSum = 1, kMax = 2 };
// How a window is padded: by the numbers beside it, or as ONNX's SAME_UPPER and SAME_LOWER.
enum class Padding { kWritten, kSameUpper, kSameLower };

struct IrNode {
  IrOp op = IrOp::kView;
  std::string onnx_op = {};               // the ONNX op type it came from (kHost and kView keep it)
  std::vector<int> inputs = {};           // value ids
  int output = -1;
  // Convolutions and pools.
  int kernel_h = 1, kernel_w = 1, stride_h = 1, stride_w = 1, pad_h = 0, pad_w = 0, groups = 1;
  int pad_h_end = 0, pad_w_end = 0;  // after the last row and column; pad_h and pad_w are before the first
  Padding padding = Padding::kWritten;  // SAME is refused for an input that it would pad or cut
  int out_channels = 0;
  bool ceil_mode = false;
  bool count_include_pad = false;
  // Weights in the runtime's weight block, floats: [Co][Ci/g][kh][kw] for a
  // convolution, [Ci][Co][kh][kw] for a transposed one, [K][N] for MatMulConst.
  size_t weights = 0, bias = 0;
  bool has_bias = false;
  int k = 0, n = 0;                  // MatMulConst [K][N]; TopK's k and output; Reshape's allowzero (n); a
                                     // convolution's k is kh x kw times the input channels of a group, its terms per
                                     // output, or per input pixel and output channel for a transposed one
  Activation activation = Activation::kNone;
  float alpha = 0.0F, beta = 0.0F;   // HardSigmoid, Clip bounds, LayerNorm epsilon (alpha)
  BinaryOp binary = BinaryOp::kAdd;
  UnaryOp unary = UnaryOp::kRelu;
  ReduceOp reduce = ReduceOp::kMean;
  bool keepdims = true;              // Reduce
  std::vector<int64_t> ints = {};         // Transpose perm, Slice/Reduce/LayerNorm axes, Resize scales x1000,
                                          // ConvTranspose's output_shape when it has one
  int axis = 0;                      // Concat, Softmax
  std::string name = {};                  // the ONNX output, for errors
};

struct IrValue {
  std::string name = {};
  bool constant = false;      // a weight-block tensor (float) or a host integer tensor
  bool host = false;          // integers known on the host (constant or computed)
  size_t weights = 0;         // a float constant's start in the weight block
  std::vector<int64_t> shape = {};  // a constant's shape
  std::vector<int64_t> ints = {};   // a host constant's values
};

struct IrGraph {
  std::vector<IrValue> values = {};
  std::vector<IrNode> nodes = {};  // in execution order
  std::vector<float> weights = {};  // every float constant and folded weight, 16-float aligned
  int input = -1;
  std::vector<int> outputs = {};
  bool integers = false;  // some values are integers held as floats
};

struct LowerOptions {
  // Graph inputs the caller fixes, by name: each becomes a constant, and what
  // the graph computes from it alone is folded.  The graph must be left with
  // one input.
  std::map<std::string, OnnxTensor> bound = {};
};

IrGraph lower_onnx(const std::filesystem::path& model, const LowerOptions& options = {});

// The same from a graph already read; `what` names it in errors.
IrGraph lower_onnx_graph(OnnxGraph graph, const std::string& what, const LowerOptions& options = {});

// Binds `bound` and evaluates, in place, every node whose inputs are all
// constants (graph_fold.cpp): shape arithmetic, and the Split, Transpose,
// Expand, Tile and Cast an exporter leaves on its weights.
void fold_constants(OnnxGraph* graph, const std::map<std::string, OnnxTensor>& bound, const std::string& what);

// Rewrites, in place, the launches a feature pyramid with squeeze-excite
// blocks spends on whole-tensor arithmetic (graph_fuse.cpp): the excite
// Mul and its residual Add into one kScaleMerge; a constant integer nearest
// Resize and the Add that reads it into the same node; and a channel Concat
// of such results into one kConcatScaled that writes each part in place.
void fuse_merges(IrGraph* graph);

}  // namespace grparse::levelzero::graph
