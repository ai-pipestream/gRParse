#include "levelzero/graph_ir.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <stdexcept>
#include <utility>

#include "levelzero/graph_lowering.h"
#include "levelzero/onnx_initializers.h"

namespace grparse::levelzero::graph {
namespace {

constexpr int kFloat = 1;

}  // namespace

Lowering::Lowering(OnnxGraph graph, std::string what) : g_(std::move(graph)), what_(std::move(what)) {
  for (size_t index = 0; index < g_.nodes.size(); ++index) {
    for (const std::string& input : g_.nodes[index].inputs) {
      if (!input.empty()) consumers_[input].push_back(index);
    }
  }
  for (const std::string& output : g_.outputs) consumers_[output].push_back(SIZE_MAX);
}

IrGraph Lowering::run() {
  if (g_.inputs.size() != 1) fail("the graph", "one input");
  ir_.input = value_of(g_.inputs[0]);
  for (size_t index = 0; index < g_.nodes.size(); ++index) {
    if (!done_.contains(index)) lower(index);
  }
  for (const std::string& output : g_.outputs) ir_.outputs.push_back(value_of(output));
  prune();
  return std::move(ir_);
}

[[noreturn]] void Lowering::fail(const std::string& where, const std::string& expected) const {
  throw std::runtime_error(std::format("{}: {} is not {}", what_, where, expected));
}

int Lowering::value_of(const std::string& name) {
  const auto found = ids_.find(name);
  if (found != ids_.end()) return found->second;
  IrValue value{.name = name};
  if (const auto c = g_.constants.find(name); c != g_.constants.end()) {
    value.constant = true;
    value.shape = c->second.dims;
    if (c->second.data_type == kFloat) {
      value.weights = add_weights(c->second.values);
    } else {
      value.host = true;
      value.ints = c->second.ints;
    }
  }
  ir_.values.push_back(std::move(value));
  return ids_[name] = int(ir_.values.size() - 1);
}

int Lowering::device_value_of(const std::string& name) {
  const OnnxTensor* c = constant(name);
  if (c == nullptr || c->data_type == kFloat) return value_of(name);
  const std::string as_float = name + " (float)";
  if (const auto found = ids_.find(as_float); found != ids_.end()) return found->second;
  IrValue value{.name = as_float, .constant = true, .shape = c->dims};
  value.weights = add_weights(std::vector<float>(c->ints.begin(), c->ints.end()));
  ir_.values.push_back(std::move(value));
  return ids_[as_float] = int(ir_.values.size() - 1);
}

bool Lowering::integer(const std::string& name) const {
  if (const OnnxTensor* c = constant(name)) return c->data_type != kFloat;
  return integer_.contains(name);
}

std::optional<std::vector<int64_t>> Lowering::int_list(const OnnxNode& n, const char* attribute, size_t input) const {
  if (const OnnxAttribute* a = n.attribute(attribute)) return a->ints;
  if (input < n.inputs.size() && !n.inputs[input].empty()) {
    if (const OnnxTensor* c = constant(n.inputs[input]); c != nullptr && c->data_type != kFloat) return c->ints;
  }
  return std::nullopt;
}

size_t Lowering::add_weights(const std::vector<float>& values) {
  ir_.weights.resize((ir_.weights.size() + 15) / 16 * 16, 0.0F);
  const size_t at = ir_.weights.size();
  ir_.weights.insert(ir_.weights.end(), values.begin(), values.end());
  return at;
}

const OnnxTensor* Lowering::constant(const std::string& name) const {
  const auto found = g_.constants.find(name);
  return found == g_.constants.end() ? nullptr : &found->second;
}

std::optional<std::vector<float>> Lowering::float_constant(const std::string& name) const {
  if (const OnnxTensor* c = constant(name); c != nullptr && c->data_type == kFloat) return c->values;
  if (const auto producer = producer_of(name)) {
    const OnnxNode& node = g_.nodes[*producer];
    if (node.op_type == "Reshape" || node.op_type == "Identity" || node.op_type == "Cast") {
      return float_constant(node.inputs[0]);
    }
  }
  return std::nullopt;
}

bool Lowering::lies_along(const std::string& name, size_t count, size_t behind) const {
  if (count == 1) return true;
  if (const OnnxTensor* c = constant(name)) {
    return c->dims.size() > behind && size_t(c->dims[c->dims.size() - 1 - behind]) == count;
  }
  const OnnxNode& from = node(*producer_of(name));
  if (from.op_type != "Reshape") return lies_along(from.inputs[0], count, behind);
  // fold_constants has done the Reshapes to a known shape.  Paddle cuts the last axis out of the shape of the value
  // it scales: a target of one axis.
  const auto cut = producer_of(from.inputs.at(1));
  if (behind != 0 || !cut || node(*cut).op_type != "Slice") return false;
  const auto starts = int_list(node(*cut), "starts", 1), ends = int_list(node(*cut), "ends", 2);
  if (!starts || !ends || starts->size() != 1 || ends->size() != 1) return false;
  // The last axis is also written as -1 to the largest number, of 32 bits or of 64.
  const int64_t start = starts->front(), end = ends->front();
  if (start == -1) return end >= std::numeric_limits<int32_t>::max();
  return uint64_t(end) - uint64_t(start) == 1;
}

std::optional<float> Lowering::scalar(const std::string& name) const {
  const auto values = float_constant(name);
  if (!values || values->size() != 1) return std::nullopt;
  return (*values)[0];
}

std::optional<size_t> Lowering::producer_of(const std::string& name) const {
  for (size_t index = 0; index < g_.nodes.size(); ++index) {
    if (std::ranges::find(g_.nodes[index].outputs, name) != g_.nodes[index].outputs.end()) return index;
  }
  return std::nullopt;
}

const std::vector<size_t>& Lowering::consumers(const std::string& name) const {
  static const std::vector<size_t> none;
  const auto found = consumers_.find(name);
  return found == consumers_.end() ? none : found->second;
}

std::optional<size_t> Lowering::sole(const std::string& name, const char* op) const {
  const auto& users = consumers(name);
  if (users.size() != 1 || users[0] == SIZE_MAX || g_.nodes[users[0]].op_type != op) return std::nullopt;
  return users[0];
}

const OnnxNode& Lowering::node(size_t index) const { return g_.nodes[index]; }

int64_t Lowering::attr_int(const OnnxNode& n, const char* name, int64_t fallback) const {
  const OnnxAttribute* a = n.attribute(name);
  return a == nullptr ? fallback : a->i;
}
std::vector<int64_t> Lowering::attr_ints(const OnnxNode& n, const char* name, std::vector<int64_t> fallback) const {
  const OnnxAttribute* a = n.attribute(name);
  return a == nullptr ? fallback : a->ints;
}
float Lowering::attr_float(const OnnxNode& n, const char* name, float fallback) const {
  const OnnxAttribute* a = n.attribute(name);
  return a == nullptr ? fallback : a->f;
}

std::string Lowering::fuse_activation(const std::string& name, IrNode* out) {
  if (auto relu = sole(name, "Relu")) {
    out->activation = Activation::kRelu;
    done_.insert(*relu);
    return node(*relu).outputs[0];
  }
  if (auto hard_swish = sole(name, "HardSwish")) {
    out->activation = Activation::kHardSwishOp;
    done_.insert(*hard_swish);
    return node(*hard_swish).outputs[0];
  }
  if (auto sigmoid = sole(name, "Sigmoid")) {
    out->activation = Activation::kSigmoid;
    done_.insert(*sigmoid);
    return node(*sigmoid).outputs[0];
  }
  if (auto hs = sole(name, "HardSigmoid")) {
    out->activation = Activation::kHardSigmoid;
    out->alpha = attr_float(node(*hs), "alpha", 0.2F);
    out->beta = attr_float(node(*hs), "beta", 0.5F);
    done_.insert(*hs);
    return node(*hs).outputs[0];
  }
  const auto& users = consumers(name);
  if (users.size() != 2 || users[0] == SIZE_MAX || users[1] == SIZE_MAX) return name;
  // HardSwish: Div(Mul(x, Clip(Add(x, 3), 0, 6)), 6).  Swish: Mul(x, Sigmoid(Mul(x, 1))).
  for (int order = 0; order < 2; ++order) {
    const size_t first = users[order], second = users[1 - order];
    const OnnxNode& a = node(first);
    const OnnxNode& m = node(second);
    if (m.op_type != "Mul" || std::ranges::find(m.inputs, name) == m.inputs.end()) continue;
    const std::string other = m.inputs[0] == name ? m.inputs[1] : m.inputs[0];
    if (a.op_type == "Add" && a.inputs[0] == name && scalar(a.inputs[1]) == 3.0F) {
      const auto clip = sole(a.outputs[0], "Clip");
      if (!clip || node(*clip).outputs[0] != other || scalar(node(*clip).inputs[1]) != 0.0F ||
          scalar(node(*clip).inputs[2]) != 6.0F) {
        continue;
      }
      const auto div = sole(m.outputs[0], "Div");
      if (!div || scalar(node(*div).inputs[1]) != 6.0F) continue;
      out->activation = Activation::kHardSwish;
      done_.insert({first, *clip, second, *div});
      return node(*div).outputs[0];
    }
    if (a.op_type == "Sigmoid" && a.outputs[0] == other && consumers(other).size() == 1) {
      out->activation = Activation::kSwish;
      done_.insert({first, second});
      return m.outputs[0];
    }
    if (a.op_type == "Mul" && a.inputs[0] == name && scalar(a.inputs[1]) == 1.0F) {
      const auto sigmoid = sole(a.outputs[0], "Sigmoid");
      if (!sigmoid || node(*sigmoid).outputs[0] != other) continue;
      out->activation = Activation::kSwish;
      done_.insert({first, *sigmoid, second});
      return node(*sigmoid).outputs.empty() ? name : m.outputs[0];
    }
  }
  return name;
}

std::string Lowering::fuse_bias(const std::string& name, int channels, size_t behind, std::vector<double>* bias) {
  const auto add = sole(name, "Add");
  if (!add) return name;
  const OnnxNode& n = node(*add);
  const std::string& other = n.inputs[0] == name ? n.inputs[1] : n.inputs[0];
  const auto values = float_constant(other);
  if (!values || int(values->size()) != channels || !lies_along(other, values->size(), behind)) return name;
  for (int c = 0; c < channels; ++c) (*bias)[size_t(c)] += (*values)[size_t(c)];
  done_.insert(*add);
  return n.outputs[0];
}

std::string Lowering::fuse_batch_norm(const std::string& name, int channels, size_t per_output, bool input_major,
                            int in_channels, std::vector<double>* weights, std::vector<double>* bias) {
  const auto bn = sole(name, "BatchNormalization");
  if (!bn) return name;
  const OnnxNode& n = node(*bn);
  const auto gamma = float_constant(n.inputs[1]), beta = float_constant(n.inputs[2]);
  const auto mean = float_constant(n.inputs[3]), var = float_constant(n.inputs[4]);
  const auto one_each = [&](const auto& values) { return values && int(values->size()) == channels; };
  if (!one_each(gamma) || !one_each(beta) || !one_each(mean) || !one_each(var)) {
    fail(n.outputs[0], "a batch norm with constant statistics");
  }
  const double eps = attr_float(n, "epsilon", 1e-5F);
  for (int c = 0; c < channels; ++c) {
    const double scale = (*gamma)[size_t(c)] / std::sqrt(double((*var)[size_t(c)]) + eps);
    if (input_major) {
      for (int i = 0; i < in_channels; ++i) {
        for (size_t at = 0; at < per_output; ++at) (*weights)[(size_t(i) * channels + c) * per_output + at] *= scale;
      }
    } else {
      for (size_t at = 0; at < per_output; ++at) (*weights)[size_t(c) * per_output + at] *= scale;
    }
    (*bias)[size_t(c)] = ((*bias)[size_t(c)] - (*mean)[size_t(c)]) * scale + (*beta)[size_t(c)];
  }
  done_.insert(*bn);
  return n.outputs[0];
}

std::string Lowering::fuse_scale(const std::string& name, int channels, size_t per_output,
                                 std::vector<double>* weights, std::vector<double>* bias) {
  const auto mul = sole(name, "Mul");
  if (!mul) return name;
  const OnnxNode& n = node(*mul);
  const OnnxTensor* scale = constant(n.inputs[0] == name ? n.inputs[1] : n.inputs[0]);
  // [C, 1, 1] with any leading ones: one factor a channel of an NCHW map.
  const size_t rank = scale == nullptr ? 0 : scale->dims.size();
  if (rank < 3 || scale->data_type != kFloat || int(scale->values.size()) != channels ||
      scale->dims[rank - 3] != channels) {
    return name;
  }
  for (int c = 0; c < channels; ++c) {
    const double factor = scale->values[size_t(c)];
    for (size_t at = 0; at < per_output; ++at) (*weights)[size_t(c) * per_output + at] *= factor;
    (*bias)[size_t(c)] *= factor;
  }
  done_.insert(*mul);
  return n.outputs[0];
}

size_t Lowering::store(const std::vector<double>& values) {
  std::vector<float> narrow(values.begin(), values.end());
  return add_weights(narrow);
}

void Lowering::emit(IrNode n, const std::string& output) {
  n.output = value_of(output);
  n.name = output;
  ir_.nodes.push_back(std::move(n));
}

void Lowering::read_window(const OnnxNode& n, const std::vector<int64_t>& kernel, IrNode* out) const {
  const auto strides = attr_ints(n, "strides", {1, 1});
  const auto pads = attr_ints(n, "pads", {0, 0, 0, 0});
  const auto each = [](const std::vector<int64_t>& list, size_t count, int64_t least) {
    return list.size() == count && std::ranges::min(list) >= least;
  };
  const auto dilations = attr_ints(n, "dilations", {1, 1});
  if (!each(kernel, 2, 1) || !each(strides, 2, 1) || !each(pads, 4, 0) || !each(dilations, 2, 1)) {
    fail(n.outputs[0], "a 2-D window: a kernel, strides and a padding for each side");
  }
  // VALID asks for no padding.  SAME asks for none, whatever the input, where a window has one element and where a
  // transposed one is as wide as its stride, as lower_conv wants it.
  const OnnxAttribute* automatic = n.attribute("auto_pad");
  const std::string asked = automatic == nullptr ? "NOTSET" : automatic->s;
  const bool none = asked == "VALID" || ((asked == "SAME_UPPER" || asked == "SAME_LOWER") &&
                                         (std::ranges::max(kernel) == 1 || n.op_type == "ConvTranspose"));
  const bool written_out = asked == "NOTSET" || (none && std::ranges::max(pads) == 0);
  const bool dilated = (dilations[0] > 1 && kernel[0] > 1) || (dilations[1] > 1 && kernel[1] > 1);
  if (!written_out || dilated) {
    fail(n.outputs[0], "an undilated window with its padding written out");
  }
  out->kernel_h = int(kernel[0]);
  out->kernel_w = int(kernel[1]);
  out->stride_h = int(strides[0]);
  out->stride_w = int(strides[1]);
  out->pad_h = int(pads[0]);
  out->pad_w = int(pads[1]);
  out->pad_h_end = int(pads[2]);
  out->pad_w_end = int(pads[3]);
}

void Lowering::lower_conv(const OnnxNode& n, bool transposed) {
  const OnnxTensor* w = constant(n.inputs[1]);
  if (w == nullptr || w->dims.size() != 4) fail(n.outputs[0], "a 2-D convolution with constant weights");
  const std::vector<int64_t> size{w->dims[2], w->dims[3]};
  const auto kernel = attr_ints(n, "kernel_shape", size);
  IrNode out{.op = transposed ? IrOp::kConvTranspose : IrOp::kConv, .onnx_op = n.op_type};
  out.inputs = {value_of(n.inputs[0])};
  // The padding after the last row and column may differ from the padding
  // before the first (TensorFlow's SAME at a stride of 2): it only moves
  // where the output ends.
  read_window(n, kernel, &out);
  if (kernel != size) fail(n.outputs[0], "a convolution whose kernel_shape is its weights'");
  out.groups = int(attr_int(n, "group", 1));
  const bool padded = out.pad_h != 0 || out.pad_w != 0 || out.pad_h_end != 0 || out.pad_w_end != 0 ||
                      attr_ints(n, "output_padding", {0, 0}) != std::vector<int64_t>{0, 0};
  if (transposed && (out.groups != 1 || padded || out.stride_h != out.kernel_h || out.stride_w != out.kernel_w)) {
    fail(n.outputs[0], "a groups-1, unpadded transposed convolution, its stride as wide as its kernel");
  }
  if (transposed) out.ints = attr_ints(n, "output_shape", {});  // the runtime compares it, once it knows the input
  const int channels = int(w->dims[transposed ? 1 : 0]);
  if (out.groups < 1 || channels % out.groups != 0) fail(n.outputs[0], "a convolution of whole groups");
  out.out_channels = channels;
  out.k = int(w->dims[transposed ? 0 : 1]) * out.kernel_h * out.kernel_w;
  std::vector<double> weights(w->values.begin(), w->values.end());
  std::vector<double> bias(size_t(channels), 0.0);
  if (n.inputs.size() > 2 && !n.inputs[2].empty()) {
    const auto b = float_constant(n.inputs[2]);
    if (!b || b->size() != bias.size()) fail(n.outputs[0], "a convolution with a constant bias");
    std::copy(b->begin(), b->end(), bias.begin());
  }
  const size_t per_output = size_t(out.kernel_h) * out.kernel_w * (transposed ? 1 : size_t(w->dims[1]));
  std::string name = n.outputs[0];
  name = fuse_bias(name, channels, 2, &bias);
  name = fuse_batch_norm(name, channels, per_output, transposed, int(w->dims[0]), &weights, &bias);
  if (!transposed) name = fuse_scale(name, channels, per_output, &weights, &bias);
  name = fuse_bias(name, channels, 2, &bias);
  name = fuse_activation(name, &out);
  out.weights = store(weights);
  out.bias = store(bias);
  out.has_bias = true;
  emit(std::move(out), name);
}

void Lowering::lower_matmul(const OnnxNode& n) {
  const OnnxTensor* w = constant(n.inputs[1]);
  if (w == nullptr) {
    emit({.op = IrOp::kMatMul, .onnx_op = n.op_type, .inputs = {value_of(n.inputs[0]), value_of(n.inputs[1])}},
         n.outputs[0]);
    return;
  }
  if (w->dims.size() != 2) fail(n.outputs[0], "a MatMul by a 2-D constant");
  IrNode out{.op = IrOp::kMatMulConst, .onnx_op = n.op_type, .inputs = {value_of(n.inputs[0])}};
  out.k = int(w->dims[0]);
  out.n = int(w->dims[1]);
  std::vector<double> bias(size_t(out.n), 0.0);
  std::string name = fuse_bias(n.outputs[0], out.n, 0, &bias);
  out.has_bias = true;
  name = fuse_activation(name, &out);
  out.weights = add_weights(w->values);
  out.bias = store(bias);
  emit(std::move(out), name);
}

// Y = X W(^T) + C with a constant W: the MatMul by a constant the runtime has.
void Lowering::lower_gemm(const OnnxNode& n) {
  const OnnxTensor* w = constant(n.inputs[1]);
  if (w == nullptr || w->dims.size() != 2 || w->data_type != kFloat || attr_int(n, "transA", 0) != 0 ||
      attr_float(n, "alpha", 1.0F) != 1.0F || attr_float(n, "beta", 1.0F) != 1.0F) {
    fail(n.outputs[0], "a Gemm of an input by a constant matrix, unscaled");
  }
  const bool transposed = attr_int(n, "transB", 0) != 0;
  IrNode out{.op = IrOp::kMatMulConst, .onnx_op = n.op_type, .inputs = {value_of(n.inputs[0])}};
  out.k = int(w->dims[transposed ? 1 : 0]);
  out.n = int(w->dims[transposed ? 0 : 1]);
  std::vector<float> weights(w->values.size());
  for (int k = 0; k < out.k; ++k) {
    for (int c = 0; c < out.n; ++c) {
      weights[size_t(k) * out.n + c] = w->values[transposed ? size_t(c) * out.k + k : size_t(k) * out.n + c];
    }
  }
  std::vector<double> bias(size_t(out.n), 0.0);
  if (n.inputs.size() > 2 && !n.inputs[2].empty()) {
    const auto c = float_constant(n.inputs[2]);
    if (!c || c->size() != bias.size() || !lies_along(n.inputs[2], c->size(), 0)) {
      fail(n.outputs[0], "a Gemm with a constant bias per output");
    }
    std::copy(c->begin(), c->end(), bias.begin());
  }
  std::string name = fuse_bias(n.outputs[0], out.n, 0, &bias);
  out.has_bias = true;
  name = fuse_activation(name, &out);
  out.weights = add_weights(weights);
  out.bias = store(bias);
  emit(std::move(out), name);
}

bool Lowering::lower_layer_norm(size_t index) {
  const OnnxNode& mean = node(index);
  const std::string& x = mean.inputs[0];
  const auto& users = consumers(mean.outputs[0]);
  if (users.size() != 1 || users[0] == SIZE_MAX) return false;
  const OnnxNode& sub = node(users[0]);
  if (sub.op_type != "Sub" || sub.inputs[0] != x) return false;
  const auto& sub_users = consumers(sub.outputs[0]);
  if (sub_users.size() != 2) return false;
  std::optional<size_t> pow, div;
  for (size_t user : sub_users) {
    if (user == SIZE_MAX) return false;
    if (node(user).op_type == "Pow" && scalar(node(user).inputs[1]) == 2.0F) pow = user;
    if (node(user).op_type == "Div" && node(user).inputs[0] == sub.outputs[0]) div = user;
  }
  if (!pow || !div) return false;
  const auto variance = sole(node(*pow).outputs[0], "ReduceMean");
  if (!variance) return false;
  // Both means over one axis.  The runtime knows whether it is the last one.
  const auto axis = int_list(mean, "axes", 1);
  if (!axis || axis->size() != 1 || int_list(node(*variance), "axes", 1) != axis ||
      attr_int(mean, "keepdims", 1) == 0 || attr_int(node(*variance), "keepdims", 1) == 0) {
    return false;
  }
  const auto add_eps = sole(node(*variance).outputs[0], "Add");
  if (!add_eps) return false;
  const auto eps = scalar(node(*add_eps).inputs[1]);
  const auto sqrt = sole(node(*add_eps).outputs[0], "Sqrt");
  if (!eps || !sqrt || node(*div).inputs[1] != node(*sqrt).outputs[0]) return false;
  const auto mul = sole(node(*div).outputs[0], "Mul");
  if (!mul) return false;
  const auto gamma = float_constant(node(*mul).inputs[1]);
  const auto add = sole(node(*mul).outputs[0], "Add");
  if (!gamma || !add) return false;
  const auto beta = float_constant(node(*add).inputs[1]);
  // One value alone is the scale of every column, however many there are.
  if (!beta || beta->size() != gamma->size() || gamma->size() == 1 ||
      !lies_along(node(*mul).inputs[1], gamma->size(), 0) || !lies_along(node(*add).inputs[1], beta->size(), 0)) {
    return false;
  }
  IrNode out{.op = IrOp::kLayerNorm, .onnx_op = "LayerNorm", .inputs = {value_of(x)}, .ints = *axis};
  out.alpha = *eps;
  out.n = int(gamma->size());
  out.weights = add_weights(*gamma);
  out.bias = add_weights(*beta);
  done_.insert({index, users[0], *pow, *variance, *add_eps, *sqrt, *div, *mul, *add});
  emit(std::move(out), node(*add).outputs[0]);
  return true;
}

void Lowering::prune() {
  std::set<int> needed(ir_.outputs.begin(), ir_.outputs.end());
  std::vector<IrNode> kept;
  for (auto it = ir_.nodes.rbegin(); it != ir_.nodes.rend(); ++it) {
    if (!needed.contains(it->output)) continue;
    for (int input : it->inputs) {
      if (input >= 0) needed.insert(input);
    }
    kept.push_back(std::move(*it));
  }
  std::reverse(kept.begin(), kept.end());
  ir_.nodes = std::move(kept);
}

IrGraph lower_onnx(const std::filesystem::path& model, const LowerOptions& options) {
  return lower_onnx_graph(read_onnx_graph(model), model.string(), options);
}

IrGraph lower_onnx_graph(OnnxGraph graph, const std::string& what, const LowerOptions& options) {
  fold_constants(&graph, options.bound, what);
  IrGraph lowered = Lowering(std::move(graph), what).run();
  fuse_merges(&lowered);
  return lowered;
}

}  // namespace grparse::levelzero::graph
