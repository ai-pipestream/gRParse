// The operators the graph lowering takes one to one (graph_lowering.h): each
// ONNX node here becomes one operation of graph_ir.h, or one per output it
// has.  The fusions are in graph_ir.cpp.
#include <cmath>
#include <format>
#include <limits>
#include <utility>

#include "levelzero/graph_lowering.h"

namespace grparse::levelzero::graph {
namespace {

constexpr int64_t kFloat = 1, kHalf = 10, kDouble = 11, kBool = 9;

template <typename Kind>
struct Named {
  const char* name;
  Kind kind;
};

constexpr Named<BinaryOp> kBinaryOps[] = {
    {"Add", BinaryOp::kAdd}, {"Sub", BinaryOp::kSub},     {"Mul", BinaryOp::kMul}, {"Div", BinaryOp::kDiv},
    {"Pow", BinaryOp::kPow}, {"Mod", BinaryOp::kMod},     {"Equal", BinaryOp::kEqual}, {"And", BinaryOp::kAnd}};
constexpr Named<UnaryOp> kUnaryOps[] = {
    {"Relu", UnaryOp::kRelu}, {"Sigmoid", UnaryOp::kSigmoid}, {"HardSigmoid", UnaryOp::kHardSigmoid},
    {"Clip", UnaryOp::kClip}, {"Sqrt", UnaryOp::kSqrt},       {"HardSwish", UnaryOp::kHardSwish},
    {"Erf", UnaryOp::kErf},   {"Log", UnaryOp::kLog},         {"Sign", UnaryOp::kSign},
    {"Not", UnaryOp::kNot}};
constexpr Named<ReduceOp> kReduceOps[] = {
    {"ReduceMean", ReduceOp::kMean}, {"ReduceSum", ReduceOp::kSum}, {"ReduceMax", ReduceOp::kMax}};

template <typename Kind, size_t N>
const Named<Kind>* named(const Named<Kind> (&table)[N], const std::string& op) {
  for (const Named<Kind>& entry : table) {
    if (op == entry.name) return &entry;
  }
  return nullptr;
}

}  // namespace

void Lowering::lower(size_t index) {
  const OnnxNode& n = node(index);
  const std::string& op = n.op_type;
  const std::string& out = n.outputs.empty() ? op : n.outputs[0];
  if (op == "Constant") return;
  // What holds integers: what an operator says does, else what its first input holds.
  bool whole = !n.inputs.empty() && integer(n.inputs[0]);
  if (op == "Cast") {
    const int64_t to = attr_int(n, "to", 0);
    whole = to != kFloat && to != kHalf && to != kDouble;
  }
  if (op == "Shape" || op == "Equal" || op == "Not" || op == "And") whole = true;
  for (size_t o = 0; o < n.outputs.size(); ++o) {
    if (whole || (op == "TopK" && o == 1)) integer_.insert(n.outputs[o]);
  }
  const auto inputs = [&] {
    std::vector<int> ids;
    for (const std::string& input : n.inputs) ids.push_back(input.empty() ? -1 : value_of(input));
    return ids;
  };
  if (op == "Conv") return lower_conv(n, false);
  if (op == "ConvTranspose") return lower_conv(n, true);
  if (op == "MatMul") return lower_matmul(n);
  if (op == "Gemm") return lower_gemm(n);
  if (op == "ReduceMean" && lower_layer_norm(index)) return;
  if (lower_indexing(n, out) || lower_elementwise(n, out)) return;
  if (op == "GlobalAveragePool") {
    emit({.op = IrOp::kGlobalAveragePool, .onnx_op = op, .inputs = inputs()}, out);
    return;
  }
  if (op == "AveragePool" || op == "MaxPool") {
    IrNode node_ir{.op = op == "MaxPool" ? IrOp::kMaxPool : IrOp::kAveragePool, .onnx_op = op, .inputs = inputs()};
    const auto kernel = attr_ints(n, "kernel_shape", {});
    const auto strides = attr_ints(n, "strides", {1, 1});
    const auto pads = attr_ints(n, "pads", {0, 0, 0, 0});
    if (kernel.size() != 2 || pads[2] != pads[0] || pads[3] != pads[1]) fail(out, "a symmetric 2-D pool");
    node_ir.kernel_h = int(kernel[0]);
    node_ir.kernel_w = int(kernel[1]);
    node_ir.stride_h = int(strides[0]);
    node_ir.stride_w = int(strides[1]);
    node_ir.pad_h = node_ir.pad_h_end = int(pads[0]);
    node_ir.pad_w = node_ir.pad_w_end = int(pads[1]);
    node_ir.ceil_mode = attr_int(n, "ceil_mode", 0) != 0;
    node_ir.count_include_pad = attr_int(n, "count_include_pad", 0) != 0;
    emit(std::move(node_ir), out);
    return;
  }
  if (op == "Resize") {
    const OnnxAttribute* mode = n.attribute("mode");
    const OnnxAttribute* transform = n.attribute("coordinate_transformation_mode");
    const OnnxAttribute* nearest = n.attribute("nearest_mode");
    if (!mode || mode->s != "nearest" || !transform || transform->s != "asymmetric" || !nearest ||
        nearest->s != "floor") {
      fail(out, "a nearest, asymmetric, floor resize");
    }
    emit({.op = IrOp::kResize, .onnx_op = op, .inputs = inputs()}, out);
    return;
  }
  if (op == "Softmax") {
    emit({.op = IrOp::kSoftmax, .onnx_op = op, .inputs = inputs(), .axis = int(attr_int(n, "axis", -1))}, out);
    return;
  }
  if (op == "LayerNormalization") {
    const auto gamma = float_constant(n.inputs.at(1));
    const auto beta = n.inputs.size() > 2 ? float_constant(n.inputs[2]) : std::nullopt;
    // One value alone fits rows of one column; the runtime knows the rows.
    const auto fits = [&](size_t input) { return lies_along(n.inputs[input], gamma->size(), 0); };
    if (attr_int(n, "axis", -1) != -1 || !gamma || !beta || beta->size() != gamma->size() || !fits(1) || !fits(2)) {
      fail(out, "a LayerNormalization over the last axis with a constant scale and bias");
    }
    IrNode node_ir{.op = IrOp::kLayerNorm, .onnx_op = "LayerNorm", .inputs = {value_of(n.inputs[0])}, .ints = {-1}};
    node_ir.alpha = attr_float(n, "epsilon", 1e-5F);
    node_ir.n = int(gamma->size());
    node_ir.weights = add_weights(*gamma);
    node_ir.bias = add_weights(*beta);
    emit(std::move(node_ir), out);
    return;
  }
  if (const auto* reduce = named(kReduceOps, op)) {
    // The axes are an attribute, or from opset 18 (13 for ReduceSum) an input.
    const std::vector<int64_t> axes = int_list(n, "axes", 1).value_or(std::vector<int64_t>{});
    const bool keep = attr_int(n, "keepdims", 1) != 0;
    const bool planes = axes == std::vector<int64_t>{-1, -2} || axes == std::vector<int64_t>{-2, -1} ||
                        axes == std::vector<int64_t>{2, 3} || axes == std::vector<int64_t>{3, 2};
    if (reduce->kind == ReduceOp::kMean && keep && planes) {
      emit({.op = IrOp::kGlobalAveragePool, .onnx_op = op, .inputs = {value_of(n.inputs[0])}}, out);
      return;
    }
    if (axes.size() != 1) fail(out, "a reduction over one axis, or a mean over the planes of a feature map");
    IrNode node_ir{.op = IrOp::kReduce, .onnx_op = op, .inputs = {value_of(n.inputs[0])}, .ints = axes};
    if (reduce->kind == ReduceOp::kMean && keep) node_ir.op = IrOp::kReduceMean;
    node_ir.reduce = reduce->kind;
    node_ir.keepdims = keep;
    emit(std::move(node_ir), out);
    return;
  }
  fail(std::format("node {} ({})", out, op), "an op the graph lowering knows");
}

// Views, copies and selections: the operators that move data and compute none.
bool Lowering::lower_indexing(const OnnxNode& n, const std::string& out) {
  const std::string& op = n.op_type;
  const auto inputs = [&] {
    std::vector<int> ids;
    for (const std::string& input : n.inputs) ids.push_back(input.empty() ? -1 : value_of(input));
    return ids;
  };
  if (op == "Cast" && !n.inputs.empty() && constant(n.inputs[0]) == nullptr) {
    // To bool is a comparison with zero and floats to integers a truncation;
    // every other Cast changes no value the device holds.
    const int64_t to = attr_int(n, "to", 0);
    const bool to_float = to == kFloat || to == kHalf || to == kDouble;
    if (to == kBool || (!to_float && !integer(n.inputs[0]))) {
      IrNode node_ir{.op = IrOp::kUnary, .onnx_op = op, .inputs = {value_of(n.inputs[0])}};
      node_ir.unary = to == kBool ? UnaryOp::kNonZero : UnaryOp::kTrunc;
      emit(std::move(node_ir), out);
      return true;
    }
  }
  if (op == "Shape" || op == "Gather" || op == "Unsqueeze" || op == "Squeeze" || op == "Slice" || op == "Concat" ||
      op == "Cast" || op == "Reshape" || op == "Expand" || op == "Tile") {
    // Integer arithmetic on shapes runs on the host; on data these are views
    // or copies the runtime decides per call from the input's host-ness.
    IrNode node_ir{.op = IrOp::kHost, .onnx_op = op, .inputs = inputs()};
    node_ir.ints = attr_ints(n, "axes", {});
    node_ir.axis = int(attr_int(n, "axis", 0));
    node_ir.alpha = float(attr_int(n, "to", 0));
    if (op == "Shape") {
      ir_.values[size_t(value_of(out))].host = true;
      if (n.attribute("start") != nullptr || n.attribute("end") != nullptr) {
        node_ir.ints = {attr_int(n, "start", 0), attr_int(n, "end", std::numeric_limits<int64_t>::max())};
      }
    }
    emit(std::move(node_ir), out);
    return true;
  }
  if (op == "Identity" || op == "Flatten") {
    IrNode node_ir{.op = IrOp::kView, .onnx_op = op, .inputs = inputs()};
    node_ir.axis = int(attr_int(n, "axis", 1));
    emit(std::move(node_ir), out);
    return true;
  }
  if (op == "Transpose") {
    emit({.op = IrOp::kTranspose, .onnx_op = op, .inputs = inputs(), .ints = attr_ints(n, "perm", {})}, out);
    return true;
  }
  if (op == "Split") {
    const auto sizes = int_list(n, "split", 1);
    if (!sizes || sizes->size() != n.outputs.size()) fail(out, "a Split with the size of each part given");
    int64_t begin = 0;
    for (size_t part = 0; part < n.outputs.size(); ++part) {
      IrNode node_ir{.op = IrOp::kSlice, .onnx_op = op, .inputs = {value_of(n.inputs[0])}};
      node_ir.ints = {attr_int(n, "axis", 0), begin, (*sizes)[part]};
      emit(std::move(node_ir), n.outputs[part]);
      begin += (*sizes)[part];
    }
    return true;
  }
  if (op == "TopK") {
    const OnnxTensor* k = constant(n.inputs.at(1));
    if (k == nullptr || k->ints.size() != 1 || attr_int(n, "largest", 1) != 1 || attr_int(n, "sorted", 1) != 1) {
      fail(out, "a TopK of a constant count, largest first");
    }
    for (size_t which = 0; which < n.outputs.size(); ++which) {
      if (n.outputs[which].empty() || consumers(n.outputs[which]).empty()) continue;
      IrNode node_ir{.op = IrOp::kTopK, .onnx_op = op, .inputs = {value_of(n.inputs[0])}};
      node_ir.k = int(k->ints[0]);
      node_ir.n = int(which);
      node_ir.axis = int(attr_int(n, "axis", -1));
      emit(std::move(node_ir), n.outputs[which]);
    }
    ir_.integers = true;
    return true;
  }
  if (op == "GatherElements") {
    emit({.op = IrOp::kGatherElements, .onnx_op = op, .inputs = inputs(), .axis = int(attr_int(n, "axis", 0))}, out);
    ir_.integers = true;
    return true;
  }
  if (op == "GridSample") {
    const OnnxAttribute* mode = n.attribute("mode");
    const OnnxAttribute* padding = n.attribute("padding_mode");
    if ((mode != nullptr && mode->s != "bilinear" && mode->s != "linear") ||
        (padding != nullptr && padding->s != "zeros") || attr_int(n, "align_corners", 0) != 0) {
      fail(out, "a bilinear GridSample with zero padding and align_corners 0");
    }
    emit({.op = IrOp::kGridSample, .onnx_op = op, .inputs = inputs()}, out);
    return true;
  }
  return false;
}

bool Lowering::lower_elementwise(const OnnxNode& n, const std::string& out) {
  const std::string& op = n.op_type;
  if (const auto* binary = named(kBinaryOps, op)) {
    IrNode node_ir{.op = IrOp::kBinary, .onnx_op = op};
    for (const std::string& input : n.inputs) node_ir.inputs.push_back(input.empty() ? -1 : device_value_of(input));
    node_ir.binary = binary->kind;
    // ONNX's Div on integers truncates, and its Mod, unless fmod is set, takes the divisor's sign.
    if (binary->kind == BinaryOp::kDiv && integer(n.inputs.at(0)) && integer(n.inputs.at(1))) {
      node_ir.binary = BinaryOp::kDivTrunc;
    }
    if (binary->kind == BinaryOp::kMod && (attr_int(n, "fmod", 0) != 0 || !integer(n.inputs.at(0)))) {
      fail(out, "a Mod of integers with fmod 0");
    }
    emit(std::move(node_ir), out);
    return true;
  }
  if (const auto* unary = named(kUnaryOps, op)) {
    IrNode node_ir{.op = IrOp::kUnary, .onnx_op = op, .inputs = {value_of(n.inputs[0])}};
    node_ir.unary = unary->kind;
    node_ir.alpha = op == "HardSigmoid" ? attr_float(n, "alpha", 0.2F) : 0.0F;
    node_ir.beta = op == "HardSigmoid" ? attr_float(n, "beta", 0.5F) : 0.0F;
    if (op == "Clip") {
      const auto low = n.inputs.size() > 1 && !n.inputs[1].empty() ? scalar(n.inputs[1]) : std::nullopt;
      const auto high = n.inputs.size() > 2 && !n.inputs[2].empty() ? scalar(n.inputs[2]) : std::nullopt;
      node_ir.alpha = low.value_or(-INFINITY);
      node_ir.beta = high.value_or(INFINITY);
    }
    emit(std::move(node_ir), out);
    return true;
  }
  return false;
}

}  // namespace grparse::levelzero::graph
