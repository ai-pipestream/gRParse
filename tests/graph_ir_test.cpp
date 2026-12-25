// The graph lowering (src/levelzero/graph_ir.h) against hand-encoded ONNX
// graphs: each fusion folds to the one operation the runtime launches, with
// the numbers a folded batch norm leaves in the weights; shape arithmetic
// stays on the host and what nothing reads is pruned; an op the lowering
// does not know fails naming the node; and the feature-pyramid rewrites of
// fuse_merges.  No model file and no device: this runs in every flavor.
#include <cmath>
#include <cstdint>
#include <format>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "levelzero/graph_ir.h"
#include "levelzero/onnx_initializers.h"
#include "support/check.h"
#include "support/onnx_bytes.h"

namespace {

using grparse::levelzero::parse_onnx_graph;
using grparse::levelzero::graph::Activation;
using grparse::levelzero::graph::IrGraph;
using grparse::levelzero::graph::IrNode;
using grparse::levelzero::graph::IrOp;
using grparse::levelzero::graph::lower_onnx_graph;
using grparse_test::require;
using grparse_test::require_equal;
using grparse_test::onnx::float_attribute;
using grparse_test::onnx::float_tensor;
using grparse_test::onnx::int64_tensor;
using grparse_test::onnx::int_attribute;
using grparse_test::onnx::ints_attribute;
using grparse_test::onnx::model;
using grparse_test::onnx::node;
using grparse_test::onnx::string_attribute;

using Names = std::vector<std::string>;

IrGraph lower(const Names& nodes, const Names& tensors, const std::string& output = "y") {
  return lower_onnx_graph(parse_onnx_graph(model(nodes, tensors, {"x"}, {output}), "test graph"), "test graph");
}

std::vector<float> floats(const IrGraph& graph, size_t at, size_t count) {
  return {graph.weights.begin() + std::ptrdiff_t(at), graph.weights.begin() + std::ptrdiff_t(at + count)};
}

void require_near(const std::vector<float>& actual, const std::vector<float>& expected, const std::string& what) {
  require_equal(actual.size(), expected.size(), what + ": count");
  for (size_t i = 0; i < actual.size(); ++i) {
    require(std::fabs(actual[i] - expected[i]) <= 1e-6F,
            std::format("{}: value {} is {}, expected {}", what, i, actual[i], expected[i]));
  }
}

const std::string& name_of(const IrGraph& graph, int value) { return graph.values[size_t(value)].name; }

// The graph's one node, which must produce the graph's output from its input.
const IrNode& only_node(const IrGraph& graph, const char* label) {
  const std::string what = label;
  require_equal(graph.nodes.size(), size_t(1), what + ": one operation is left");
  const IrNode& node = graph.nodes[0];
  require_equal(name_of(graph, node.inputs[0]), "x", what + ": it reads the graph input");
  require_equal(name_of(graph, node.output), "y", what + ": it writes the graph output");
  require_equal(graph.outputs.size(), size_t(1), what + ": one graph output");
  require_equal(graph.outputs[0], node.output, what + ": the graph output is its value");
  return node;
}

// A 1 x 1 convolution of one input channel to two outputs, weights 2 and 3.
std::string conv_weights() { return float_tensor("w", {2, 1, 1, 1}, {2, 3}); }

// Conv, BatchNormalization, then x * clip(x + 3, 0, 6) / 6: one convolution
// with the statistics in its weights and bias.
void folds_batch_norm_and_hard_swish_pattern() {
  const IrGraph graph = lower(
      {node("Conv", {"x", "w"}, "c"),
       node("BatchNormalization", {"c", "gamma", "beta", "mean", "var"}, "n", {float_attribute("epsilon", 1.0F)}),
       node("Add", {"n", "three"}, "a"), node("Clip", {"a", "zero", "six"}, "k"), node("Mul", {"n", "k"}, "m"),
       node("Div", {"m", "six"}, "y")},
      {conv_weights(), float_tensor("gamma", {2}, {1, 2}), float_tensor("beta", {2}, {0.5F, -1}),
       float_tensor("mean", {2}, {1, 0}), float_tensor("var", {2}, {3, 8}), float_tensor("three", {}, {3}),
       float_tensor("zero", {}, {0}), float_tensor("six", {}, {6})});
  const IrNode& conv = only_node(graph, "conv + batch norm + hard swish");
  require(conv.op == IrOp::kConv, "it is a convolution");
  require(conv.activation == Activation::kHardSwish, "the Add/Clip/Mul/Div pattern is its activation");
  require_equal(conv.out_channels, 2, "two output channels");
  require_equal(conv.k, 1, "one term an output");
  require_equal(conv.groups, 1, "groups default to 1");
  // scale = gamma / sqrt(var + eps): 1 / 2 and 2 / 3.  bias = (0 - mean) * scale + beta.
  require_near(floats(graph, conv.weights, 2), {1.0F, 2.0F}, "weights carry the batch norm's scale");
  require(conv.has_bias, "a folded batch norm leaves a bias");
  require_near(floats(graph, conv.bias, 2), {0.0F, -1.0F}, "bias carries the batch norm's shift");
}

// A bias that arrives as Add of a Reshape'd constant, Paddle's export.
void folds_reshaped_bias() {
  const IrGraph graph = lower(
      {node("Reshape", {"b", "shape"}, "b4"), node("Conv", {"x", "w"}, "c", {ints_attribute("strides", {2, 1})}),
       node("Add", {"c", "b4"}, "y")},
      {conv_weights(), float_tensor("b", {2}, {0.25F, -4}), int64_tensor("shape", {4}, {1, 2, 1, 1})});
  const IrNode& conv = only_node(graph, "conv + reshaped bias");
  require(conv.op == IrOp::kConv && conv.activation == Activation::kNone, "a convolution with no activation");
  require_equal(conv.stride_h, 2, "stride over rows");
  require_equal(conv.stride_w, 1, "stride over columns");
  require_near(floats(graph, conv.weights, 2), {2.0F, 3.0F}, "weights are untouched");
  require_near(floats(graph, conv.bias, 2), {0.25F, -4.0F}, "the constant behind the Reshape is the bias");
}

// x * sigmoid(x * 1), Paddle's Swish.
void folds_swish_pattern() {
  const IrGraph graph = lower({node("Conv", {"x", "w"}, "c"), node("Mul", {"c", "one"}, "s"),
                               node("Sigmoid", {"s"}, "g"), node("Mul", {"c", "g"}, "y")},
                              {conv_weights(), float_tensor("one", {}, {1})});
  require(only_node(graph, "conv + swish").activation == Activation::kSwish, "Mul/Sigmoid/Mul is Swish");
}

// The HardSwish operator rounds differently from the pattern and keeps its own activation.
void folds_hard_swish_operator() {
  const IrGraph graph = lower({node("Conv", {"x", "w"}, "c"), node("HardSwish", {"c"}, "y")}, {conv_weights()});
  require(only_node(graph, "conv + HardSwish").activation == Activation::kHardSwishOp,
          "the operator is not the pattern");
}

void folds_matmul_bias() {
  const IrGraph graph = lower({node("MatMul", {"x", "m"}, "p"), node("Add", {"p", "b"}, "y")},
                              {float_tensor("m", {2, 3}, {1, 2, 3, 4, 5, 6}), float_tensor("b", {3}, {7, 8, 9})});
  const IrNode& linear = only_node(graph, "MatMul + Add");
  require(linear.op == IrOp::kMatMulConst, "a MatMul by a constant");
  require_equal(linear.k, 2, "terms");
  require_equal(linear.n, 3, "outputs");
  require_near(floats(graph, linear.weights, 6), {1, 2, 3, 4, 5, 6}, "weights stay [K][N]");
  require(linear.has_bias, "the Add is its bias");
  require_near(floats(graph, linear.bias, 3), {7, 8, 9}, "bias");
}

// ReduceMean, Sub, Pow 2, ReduceMean, Add eps, Sqrt, Div, Mul gamma, Add beta.
IrGraph layer_norm_pattern(const std::string& gamma, const std::string& beta, const Names& first = {},
                           const std::string& scale = "gamma",
                           const Names& mean = {ints_attribute("axes", {-1})},
                           const Names& variance = {ints_attribute("axes", {-1})}) {
  Names nodes{node("ReduceMean", {"x"}, "mu", mean), node("Sub", {"x", "mu"}, "d"),
              node("Pow", {"d", "two"}, "sq"), node("ReduceMean", {"sq"}, "v", variance),
              node("Add", {"v", "eps"}, "ve"), node("Sqrt", {"ve"}, "sd"), node("Div", {"d", "sd"}, "q"),
              node("Mul", {"q", scale}, "g"), node("Add", {"g", "beta"}, "y")};
  nodes.insert(nodes.begin(), first.begin(), first.end());
  return lower(nodes, {float_tensor("two", {}, {2}), float_tensor("eps", {}, {0.5F}),
                       int64_tensor("rows", {2}, {3, 1}), int64_tensor("columns", {2}, {1, -1}),
                       int64_tensor("zero", {1}, {0}), int64_tensor("one", {1}, {1}),
                       int64_tensor("two axes", {1}, {2}), int64_tensor("three axes", {1}, {3}),
                       int64_tensor("last axis", {1}, {-1}), int64_tensor("no end", {1}, {INT64_MAX}),
                       int64_tensor("no end of 32 bits", {1}, {INT32_MAX}), gamma, beta});
}

void folds_layer_norm_pattern() {
  const IrGraph graph = layer_norm_pattern(float_tensor("gamma", {3}, {1, 2, 3}), float_tensor("beta", {3}, {4, 5, 6}));
  const IrNode& norm = only_node(graph, "layer norm");
  require(norm.op == IrOp::kLayerNorm, "nine nodes are one LayerNorm");
  require_equal(norm.alpha, 0.5F, "its epsilon");
  require_equal(norm.n, 3, "its width");
  require_near(floats(graph, norm.weights, 3), {1, 2, 3}, "gamma");
  require_near(floats(graph, norm.bias, 3), {4, 5, 6}, "beta");
}

// A LayerNorm has a scale and a shift for each column. One of another shape is repeated along the columns, which
// its kernel does not do: the nine nodes stay what they are.
void keeps_a_layer_norm_pattern_whose_scale_is_repeated() {
  const std::string three = float_tensor("gamma", {3}, {1, 2, 3}), shift = float_tensor("beta", {3}, {4, 5, 6});
  const auto left = [](const IrGraph& graph) { return graph.nodes.size(); };
  require_equal(left(layer_norm_pattern(float_tensor("gamma", {}, {2}), float_tensor("beta", {}, {1}))), size_t(9),
                "one scale for all columns");
  require_equal(left(layer_norm_pattern(float_tensor("gamma", {1}, {2}), float_tensor("beta", {1}, {1}))), size_t(9),
                "one scale of one dimension");
  require_equal(left(layer_norm_pattern(float_tensor("gamma", {3, 1}, {1, 2, 3}), shift)), size_t(9),
                "a scale for each row");
  require_equal(left(layer_norm_pattern(three, float_tensor("beta", {3, 1}, {4, 5, 6}))), size_t(9),
                "a shift for each row");
  require_equal(left(layer_norm_pattern(three, shift, {node("Reshape", {"gamma", "rows"}, "gamma2")}, "gamma2")),
                size_t(9), "a scale made one for each row");
  require_equal(left(layer_norm_pattern(three, shift, {node("Reshape", {"gamma", "columns"}, "gamma2")}, "gamma2")),
                size_t(1), "a scale that a Reshape keeps one for each column");
  // Paddle's export: the target is the last axis of the input's shape, known once there is an input.
  const auto reshaped_to = [&](const std::string& start, const std::string& end) {
    return left(layer_norm_pattern(three, shift,
                                   {node("Shape", {"x"}, "s"), node("Slice", {"s", start, end, "zero"}, "last"),
                                    node("Reshape", {"gamma", "last"}, "gamma2")},
                                   "gamma2"));
  };
  require_equal(reshaped_to("one", "two axes"), size_t(1), "a scale reshaped to one axis of the input's shape");
  require_equal(reshaped_to("last axis", "no end"), size_t(1), "a scale reshaped to the last axis");
  require_equal(reshaped_to("last axis", "no end of 32 bits"), size_t(1), "a scale reshaped to the last axis, 32 bits");
  require(reshaped_to("one", "three axes") > 1, "a scale reshaped to two axes nobody knows yet");
  require(reshaped_to("one", "no end") > 1, "a scale reshaped to every axis but the first");
}

// Both means of a LayerNorm are taken over one axis and keep it.  Which axis is the last is known once there is an
// input, so the runtime gets it.
void keeps_a_layer_norm_pattern_over_other_axes() {
  const auto over = [](const Names& mean, const Names& variance) {
    return layer_norm_pattern(float_tensor("gamma", {3}, {1, 2, 3}), float_tensor("beta", {3}, {4, 5, 6}), {}, "gamma",
                              mean, variance);
  };
  const std::string last = ints_attribute("axes", {-1}), second = ints_attribute("axes", {1});
  const IrGraph graph = over({second}, {second});
  require(only_node(graph, "layer norm").ints == std::vector<int64_t>{1}, "the axis both means are over");
  require_equal(over({second}, {last}).nodes.size(), size_t(9), "a mean over another axis than the variance");
  require_equal(over({ints_attribute("axes", {2, 3})}, {ints_attribute("axes", {2, 3})}).nodes.size(), size_t(9),
                "means over the planes");
  require_equal(over({last, int_attribute("keepdims", 0)}, {last}).nodes.size(), size_t(9), "a mean without its axis");
  require_equal(over({last}, {last, int_attribute("keepdims", 0)}).nodes.size(), size_t(9),
                "a variance without its axis");
}

// An Add of as many values as there are channels is the bias when it has one for each channel, and an Add of its
// own when they are repeated over the channels.
void keeps_an_add_that_is_no_bias() {
  const auto after_conv = [](const std::string& added) {
    return lower({node("Conv", {"x", "w"}, "c"), node("Add", {"c", "b"}, "y")}, {conv_weights(), added}).nodes.size();
  };
  require_equal(after_conv(float_tensor("b", {2, 1, 1}, {5, 6})), size_t(1), "one value a channel");
  require_equal(after_conv(float_tensor("b", {2}, {5, 6})), size_t(2), "one value a column");
  require_equal(after_conv(float_tensor("b", {2, 1}, {5, 6})), size_t(2), "one value a row");
  require_equal(after_conv(float_tensor("b", {2, 1, 1, 1}, {5, 6})), size_t(2), "one value a picture");
  require_equal(lower({node("Conv", {"x", "w"}, "c"), node("Add", {"c", "b"}, "y")},
                      {float_tensor("w", {1, 2, 1, 1}, {1, 2}), float_tensor("b", {}, {5})}).nodes.size(),
                size_t(1), "one number for the one channel");
  // To double: the constant stays behind its Cast.
  const auto behind_a_cast = [](const std::string& added) {
    return lower({node("Cast", {"b"}, "b2", {int_attribute("to", 11)}), node("Conv", {"x", "w"}, "c"),
                  node("Add", {"c", "b2"}, "y")}, {conv_weights(), added}).nodes.size();
  };
  require_equal(behind_a_cast(float_tensor("b", {2, 1, 1}, {5, 6})), size_t(1), "one value a channel behind a Cast");
  require(behind_a_cast(float_tensor("b", {2}, {5, 6})) > 1, "one value a column behind a Cast");
  require(lower({node("Shape", {"x"}, "s"), node("Slice", {"s", "one", "two"}, "last"),
                 node("Reshape", {"b", "last"}, "b2"), node("Conv", {"x", "w"}, "c"), node("Add", {"c", "b2"}, "y")},
                {conv_weights(), float_tensor("b", {2, 1, 1}, {5, 6}), int64_tensor("one", {1}, {1}),
                 int64_tensor("two", {1}, {2})}).nodes.size() > 1,
          "one value a channel reshaped to one a column");
  const auto after_matmul = [](const std::string& added) {
    return lower({node("MatMul", {"x", "w"}, "m"), node("Add", {"m", "b"}, "y")},
                 {float_tensor("w", {1, 2}, {2, 3}), added}).nodes.size();
  };
  require_equal(after_matmul(float_tensor("b", {1, 2}, {5, 6})), size_t(1), "one value an output");
  require_equal(after_matmul(float_tensor("b", {2, 1}, {5, 6})), size_t(2), "one value an input row");
  const auto after_gemm = [](const std::string& added) {
    return lower({node("Gemm", {"x", "w"}, "m"), node("Add", {"m", "b"}, "y")},
                 {float_tensor("w", {1, 2}, {2, 3}), added}).nodes.size();
  };
  require_equal(after_gemm(float_tensor("b", {1, 2}, {5, 6})), size_t(1), "one value a Gemm's output");
  require_equal(after_gemm(float_tensor("b", {2, 1}, {5, 6})), size_t(2), "one value a Gemm's input row");
}

// A constant with another number of values than there are channels.
void refuses_a_constant_that_does_not_fit_the_channels() {
  const auto refusal = [](const Names& nodes, const Names& tensors) {
    try {
      (void)lower(nodes, tensors);
    } catch (const std::runtime_error& error) {
      return std::string(error.what());
    }
    return std::string("nothing");
  };
  for (const std::string& bias : {float_tensor("b", {1}, {5}), float_tensor("b", {3}, {5, 6, 7})}) {
    require_equal(refusal({node("Conv", {"x", "w", "b"}, "y")}, {conv_weights(), bias}),
                  "test graph: y is not a convolution with a constant bias", "a bias for other channels");
  }
  const auto normalized = [&](const std::string& narrow) {
    Names tensors{conv_weights()};
    for (const std::string name : {"gamma", "beta", "mean", "var"}) {
      tensors.push_back(name == narrow ? float_tensor(name, {1}, {1}) : float_tensor(name, {2}, {1, 2}));
    }
    return refusal({node("Conv", {"x", "w"}, "c"),
                    node("BatchNormalization", {"c", "gamma", "beta", "mean", "var"}, "y")}, tensors);
  };
  require_equal(normalized("none"), "nothing", "statistics for each channel");
  for (const std::string narrow : {"gamma", "beta", "mean", "var"}) {
    require_equal(normalized(narrow), "test graph: y is not a batch norm with constant statistics",
                  narrow + " for one of two channels");
  }
  const auto gemm = [&](const std::string& bias) {
    return refusal({node("Gemm", {"x", "w", "b"}, "y")}, {float_tensor("w", {1, 2}, {2, 3}), bias});
  };
  require_equal(gemm(float_tensor("b", {1, 2}, {5, 6})), "nothing", "a Gemm's bias for each output");
  require_equal(gemm(float_tensor("b", {2, 1}, {5, 6})), "test graph: y is not a Gemm with a constant bias per output",
                "a Gemm's bias for each input row");
}

// What the runtime checks an input's channels by: the kernel times the input channels of a group.
void counts_the_terms_of_a_convolution() {
  const auto terms = [](const char* op, const std::string& weights, int64_t groups, const Names& more = {}) {
    Names attributes{int_attribute("group", groups)};
    attributes.insert(attributes.end(), more.begin(), more.end());
    return only_node(lower({node(op, {"x", "w"}, "y", attributes)}, {weights}), op).k;
  };
  require_equal(terms("Conv", float_tensor("w", {1, 3, 1, 2}, {1, 2, 3, 4, 5, 6}), 1), 6, "three channels");
  require_equal(terms("Conv", float_tensor("w", {2, 1, 1, 2}, {1, 2, 3, 4}), 2), 2, "two groups of one channel");
  require_equal(terms("ConvTranspose", float_tensor("w", {3, 1, 1, 2}, {1, 2, 3, 4, 5, 6}), 1,
                      {ints_attribute("strides", {1, 2})}),
                6, "three channels, transposed");
}

// The window of a convolution or a pool: one the kernels do not compute is refused when the graph is lowered, before
// there is an input to divide by its stride.
void refuses_a_window_the_kernels_do_not_compute() {
  struct Case {
    std::string op;
    Names attributes;
    std::string refusal;  // empty when it is computed
  };
  const auto list = [](const char* name, std::vector<int64_t> values) { return ints_attribute(name, values); };
  const std::string window = "a 2-D window: a kernel, strides and a padding for each side";
  const std::string whole = "an undilated window with either pads or an auto_pad of ONNX";
  const std::string transposed = "a groups-1, unpadded transposed convolution, its stride as wide as its kernel";
  const std::string two = list("kernel_shape", {2, 2}), by_two = list("strides", {2, 2});
  const std::vector<Case> cases = {
      {"Conv", {}, ""},
      {"Conv", {two, by_two, list("pads", {0, 0, 1, 1}), list("dilations", {1, 1})}, ""},
      {"Conv", {list("kernel_shape", {2, 1})}, "a convolution whose kernel_shape is its weights'"},
      {"Conv", {list("kernel_shape", {2})}, window},
      {"Conv", {list("strides", {0, 1})}, window},
      {"Conv", {list("strides", {1})}, window},
      {"Conv", {list("strides", {1, 1, 1})}, window},
      {"Conv", {list("pads", {1, 1})}, window},
      {"Conv", {list("pads", {0, 0, 0, -1})}, window},
      {"Conv", {list("dilations", {1, 2})}, whole},
      {"Conv", {list("dilations", {2, 1})}, whole},
      {"Conv", {string_attribute("auto_pad", "NOTSET"), list("pads", {1, 1, 1, 1})}, ""},
      {"Conv", {string_attribute("auto_pad", "VALID")}, ""},
      {"Conv", {string_attribute("auto_pad", "VALID"), list("pads", {1, 1, 1, 1})}, whole},
      {"Conv", {string_attribute("auto_pad", "SAME_UPPER")}, ""},
      {"Conv", {string_attribute("auto_pad", "SAME_UPPER"), list("pads", {1, 1, 1, 1})}, whole},
      {"Conv", {string_attribute("auto_pad", "unheard of")}, whole},
      {"Conv", {int_attribute("group", 0)}, "a convolution of whole groups"},
      {"Conv", {int_attribute("group", 2)}, "a convolution of whole groups"},
      {"ConvTranspose", {by_two}, ""},
      {"ConvTranspose", {by_two, list("output_padding", {0, 0})}, ""},
      {"ConvTranspose", {}, transposed},
      {"ConvTranspose", {list("strides", {2, 1})}, transposed},
      {"ConvTranspose", {list("strides", {1, 2})}, transposed},
      {"ConvTranspose", {by_two, list("pads", {0, 0, 0, 1})}, transposed},
      {"ConvTranspose", {by_two, list("output_padding", {0, 1})}, transposed},
      {"ConvTranspose", {by_two, list("output_shape", {4, 6})}, ""},
      {"ConvTranspose", {by_two, string_attribute("auto_pad", "SAME_LOWER")}, ""},
      {"ConvTranspose", {string_attribute("auto_pad", "SAME_LOWER")}, transposed},
      {"MaxPool", {two, by_two, list("pads", {1, 1, 1, 1})}, ""},
      {"MaxPool", {}, window},
      {"MaxPool", {list("kernel_shape", {0, 2})}, window},
      {"MaxPool", {two, list("strides", {2, 0})}, window},
      {"MaxPool", {two, list("pads", {-1, 0, -1, 0})}, window},
      {"MaxPool", {two, list("dilations", {2, 2})}, whole},
      {"MaxPool", {list("kernel_shape", {1, 2}), list("dilations", {2, 1})}, ""},
      {"MaxPool", {list("kernel_shape", {1, 2}), list("dilations", {1, 2})}, whole},
      {"MaxPool", {two, list("dilations", {1})}, window},
      {"MaxPool", {two, list("pads", {0, 0, 1, 1})}, "a symmetric 2-D pool"},
      {"AveragePool", {two, by_two}, ""},
      {"AveragePool", {two, string_attribute("auto_pad", "SAME_LOWER")}, ""},
      {"AveragePool", {two, string_attribute("auto_pad", "SAME_LOWER"), list("pads", {1, 1, 1, 1})}, whole},
      {"AveragePool", {list("kernel_shape", {2, 2, 2})}, window},
  };
  for (const Case& one : cases) {
    std::string said;
    const bool pool = one.op.ends_with("Pool");
    try {
      (void)lower({node(one.op, pool ? Names{"x"} : Names{"x", "w"}, "y", one.attributes)},
                  {float_tensor("w", {1, 1, 2, 2}, {1, 2, 3, 4})});
    } catch (const std::runtime_error& error) {
      said = error.what();
    }
    const auto at = size_t(&one - cases.data());
    require_equal(said, one.refusal.empty() ? "" : "test graph: y is not " + one.refusal,
                  std::format("{}, case {}", one.op, at));
  }
}

// Whether SAME asks for padding depends on the input, so the runtime is told of it.
void passes_on_that_padding_is_to_be_the_same() {
  const auto lowered = [](const char* padding) {
    const IrGraph graph = lower({node("MaxPool", {"x"}, "y", {ints_attribute("kernel_shape", {2, 2}),
                                                              string_attribute("auto_pad", padding)})}, {});
    return only_node(graph, padding).padding;
  };
  using grparse::levelzero::graph::Padding;
  require(lowered("SAME_UPPER") == Padding::kSameUpper && lowered("SAME_LOWER") == Padding::kSameLower, "SAME");
  require(lowered("VALID") == Padding::kWritten && lowered("NOTSET") == Padding::kWritten, "no other");
}

// Whether a transposed convolution gives the shape asked for is known once there is an input: the runtime gets it.
void keeps_the_output_shape_a_transposed_convolution_names() {
  const auto named = [](const Names& attributes) {
    const IrGraph graph = lower({node("ConvTranspose", {"x", "w"}, "y", attributes)},
                                {float_tensor("w", {1, 1, 1, 1}, {2})});
    return only_node(graph, "ConvTranspose").ints;
  };
  require(named({ints_attribute("output_shape", {4, 6})}) == std::vector<int64_t>({4, 6}), "the shape asked for");
  require(named({}).empty(), "no shape asked for");
}

// The operator: whether a scale of one element fits is known once the rows are, and the runtime refuses it then. A
// scale for each row never fits.
void takes_a_layer_normalization_with_a_scale_for_each_column() {
  const auto lowered = [](const std::string& gamma, const std::string& beta) {
    return lower({node("LayerNormalization", {"x", "gamma", "beta"}, "y")}, {gamma, beta});
  };
  const IrGraph graph = lowered(float_tensor("gamma", {1, 3}, {1, 2, 3}), float_tensor("beta", {3}, {4, 5, 6}));
  const IrNode& norm = only_node(graph, "LayerNormalization");
  require(norm.op == IrOp::kLayerNorm, "a LayerNorm");
  require_equal(norm.n, 3, "its width");
  require(norm.ints == std::vector<int64_t>{-1}, "over the last axis");
  const IrGraph narrow = lowered(float_tensor("gamma", {1}, {2}), float_tensor("beta", {1}, {1}));
  require_equal(only_node(narrow, "LayerNormalization of one scale").n, 1, "the one width it fits");
  const std::string three = float_tensor("gamma", {3}, {1, 2, 3}), rows = float_tensor("gamma", {3, 1}, {1, 2, 3});
  for (const auto& [gamma, beta] : {std::pair(rows, float_tensor("beta", {3}, {4, 5, 6})),
                                    std::pair(three, float_tensor("beta", {3, 1}, {4, 5, 6}))}) {
    std::string message = "nothing";
    try {
      (void)lowered(gamma, beta);
    } catch (const std::runtime_error& error) {
      message = error.what();
    }
    require_equal(message,
                  "test graph: y is not a LayerNormalization over the last axis with a constant scale and bias",
                  "a scale or a shift for each row is refused");
  }
}

// A lone ReduceMean that is not a LayerNorm's first node stays itself.
void keeps_a_plain_reduce_mean() {
  const IrGraph graph = lower({node("ReduceMean", {"x"}, "y", {ints_attribute("axes", {-1})})}, {});
  require(only_node(graph, "ReduceMean").op == IrOp::kReduceMean, "a ReduceMean");
}

// Reshape(x, Concat(Slice(Shape(x)), constant)): integer arithmetic for the
// host, in order.  A second Shape branch nothing reads is gone.
void keeps_shape_arithmetic_on_the_host_and_prunes_the_unread() {
  const IrGraph graph = lower(
      {node("Shape", {"x"}, "s"), node("Shape", {"x"}, "unread"), node("Gather", {"unread", "zero"}, "unread0"),
       node("Slice", {"s", "starts", "ends"}, "batch"),
       node("Concat", {"batch", "tail"}, "shape", {int_attribute("axis", 0)}), node("Reshape", {"x", "shape"}, "y")},
      {int64_tensor("zero", {}, {0}), int64_tensor("starts", {1}, {0}), int64_tensor("ends", {1}, {1}),
       int64_tensor("tail", {1}, {-1})});
  const std::vector<std::string> expected{"Shape", "Slice", "Concat", "Reshape"};
  require_equal(graph.nodes.size(), expected.size(), "the unread Shape and Gather are pruned");
  for (size_t i = 0; i < expected.size(); ++i) {
    require(graph.nodes[i].op == IrOp::kHost, expected[i] + " runs on the host");
    require_equal(graph.nodes[i].onnx_op, expected[i], "host nodes keep their order and op");
  }
  require(graph.values[size_t(graph.nodes[0].output)].host, "a Shape's output is host integers");
  const auto& tail = graph.values[size_t(graph.nodes[2].inputs[1])];
  require(tail.constant && tail.host && tail.ints == std::vector<int64_t>{-1}, "an int64 constant is a host value");
  require_equal(graph.nodes[3].n, 0, "a 0 in the Reshape's target keeps the axis");
  const IrGraph zero = lower({node("Reshape", {"x", "to"}, "y", {int_attribute("allowzero", 1)})},
                             {int64_tensor("to", {2}, {0, 3})});
  require_equal(only_node(zero, "Reshape").n, 1, "a 0 in the target is an empty axis with allowzero");
}

void refuses_an_unknown_op_by_name() {
  std::string message;
  try {
    (void)lower({node("Einsum", {"x"}, "y")}, {});
  } catch (const std::runtime_error& error) {
    message = error.what();
  }
  require_equal(message, "test graph: node y (Einsum) is not an op the graph lowering knows",
                "an unknown op fails naming the graph, the node and the op");
}

void refuses_a_dilated_convolution() {
  bool threw = false;
  try {
    (void)lower({node("Conv", {"x", "w"}, "y", {ints_attribute("dilations", {2, 2})})},
                {float_tensor("w", {1, 1, 2, 2}, {1, 2, 3, 4})});
  } catch (const std::runtime_error& error) {
    threw = std::string(error.what()).find("y is not an undilated window") !=
            std::string::npos;
  }
  require(threw, "a dilated convolution is refused by name");
}

// The squeeze-excite block of the detector's neck: f + f * gate, the gate
// two convolutions over f's global average pool.  One ScaleMerge replaces
// the Mul and the Add.
void fuses_an_excite_into_one_merge() {
  const IrGraph graph = lower(
      {node("Conv", {"x", "w"}, "f"), node("GlobalAveragePool", {"f"}, "p"), node("Conv", {"p", "w1"}, "r0"),
       node("Relu", {"r0"}, "r"), node("Conv", {"r", "w2"}, "g0"),
       node("HardSigmoid", {"g0"}, "g", {float_attribute("alpha", 0.2F), float_attribute("beta", 0.5F)}),
       node("Mul", {"f", "g"}, "m"), node("Add", {"f", "m"}, "y")},
      {conv_weights(), float_tensor("w1", {1, 2, 1, 1}, {1, 1}), float_tensor("w2", {2, 1, 1, 1}, {1, 1})});
  require_equal(graph.nodes.size(), size_t(5), "conv, pool, two gate convs and the merge");
  require(graph.nodes[2].activation == Activation::kRelu && graph.nodes[3].activation == Activation::kHardSigmoid,
          "the gate's activations are fused into its convolutions");
  require_equal(graph.nodes[3].alpha, 0.2F, "HardSigmoid alpha");
  const IrNode& merge = graph.nodes[4];
  require(merge.op == IrOp::kScaleMerge, "the Add became a ScaleMerge");
  require_equal(merge.inputs.size(), size_t(3), "x, gate and no upsampled term");
  require_equal(name_of(graph, merge.inputs[0]), "f", "x is the feature map");
  require_equal(name_of(graph, merge.inputs[1]), "g", "the gate");
  require_equal(merge.inputs[2], -1, "nothing is added");
  require(merge.ints == std::vector<int64_t>{1, 1}, "no upsampling");
}

// A gate made from another feature map stays a Mul and an Add: only a map's own mean is known to have its channels.
void keeps_an_excite_by_another_map() {
  const IrGraph graph = lower(
      {node("Conv", {"x", "w"}, "f"), node("GlobalAveragePool", {"x"}, "p"), node("Conv", {"p", "w1"}, "g"),
       node("Mul", {"f", "g"}, "m"), node("Add", {"f", "m"}, "y")},
      {conv_weights(), float_tensor("w1", {1, 1, 1, 1}, {1})});
  require_equal(graph.nodes.size(), size_t(5), "nothing is absorbed");
  require(graph.nodes[4].op == IrOp::kBinary, "the Add stays");
}

Names nearest_resize_attributes() {
  return {string_attribute("mode", "nearest"), string_attribute("coordinate_transformation_mode", "asymmetric"),
          string_attribute("nearest_mode", "floor")};
}

// The pyramid's top-down path: a + nearest(b, x2), and a channel Concat of
// an upsampled part with a plain one.
void fuses_upsampled_adds_and_concats() {
  const Names tensors{float_tensor("wa", {2, 1, 1, 1}, {1, 1}), float_tensor("wb", {2, 1, 1, 1}, {1, 1}),
                      float_tensor("scales", {4}, {1, 1, 2, 2})};
  const IrGraph added = lower({node("Conv", {"x", "wa"}, "a"), node("Conv", {"x", "wb"}, "b"),
                               node("Resize", {"b", "", "scales"}, "up", nearest_resize_attributes()),
                               node("Add", {"a", "up"}, "y")},
                              tensors);
  require_equal(added.nodes.size(), size_t(3), "the Resize is absorbed");
  const IrNode& merge = added.nodes[2];
  require(merge.op == IrOp::kScaleMerge, "Add of a Resize is a ScaleMerge");
  require_equal(name_of(added, merge.inputs[0]), "a", "the full-size term");
  require_equal(merge.inputs[1], -1, "no gate");
  require_equal(name_of(added, merge.inputs[2]), "b", "the term to upsample");
  require(merge.ints == std::vector<int64_t>{1, 2}, "upsampled by 2");

  const IrGraph joined = lower({node("Conv", {"x", "wa"}, "a"), node("Conv", {"x", "wb"}, "b"),
                                node("Resize", {"b", "", "scales"}, "up", nearest_resize_attributes()),
                                node("Concat", {"up", "a"}, "y", {int_attribute("axis", 1)})},
                               tensors);
  require_equal(joined.nodes.size(), size_t(3), "the Resize is absorbed into the Concat");
  const IrNode& concat = joined.nodes[2];
  require(concat.op == IrOp::kConcatScaled, "a channel Concat of a Resize is a ConcatScaled");
  require_equal(concat.inputs.size(), size_t(4), "a part and a gate slot for each input");
  require_equal(name_of(joined, concat.inputs[0]), "b", "first part, before its upsampling");
  require_equal(name_of(joined, concat.inputs[2]), "a", "second part");
  require(concat.inputs[1] == -1 && concat.inputs[3] == -1, "neither part is gated");
  require(concat.ints == std::vector<int64_t>{2, 1}, "the first part is upsampled by 2");
}

// A constant beside an upsampled term may be one number, or one for each channel, and a ScaleMerge takes only 4-D ones.
void leaves_an_add_of_a_constant_to_a_resize_alone() {
  for (const std::string& constant : {float_tensor("a", {}, {5}), float_tensor("a", {2, 1, 1}, {5, 6})}) {
    for (const Names& order : {Names{"up", "a"}, Names{"a", "up"}}) {
      const IrGraph graph = lower({node("Conv", {"x", "wb"}, "b"),
                                   node("Resize", {"b", "", "scales"}, "up", nearest_resize_attributes()),
                                   node("Add", order, "y")},
                                  {constant, float_tensor("wb", {2, 1, 1, 1}, {1, 1}),
                                   float_tensor("scales", {4}, {1, 1, 2, 2})});
      require_equal(graph.nodes.size(), size_t(3), "nothing is absorbed");
      require(graph.nodes[1].op == IrOp::kResize && graph.nodes[2].op == IrOp::kBinary, "Resize and Add stay");
    }
  }
}

// The mean of each plane beside an upsampled term is repeated over it by the merge, with the gate it may have.
void fuses_an_add_of_plane_means_to_a_resize() {
  const Names means{node("GlobalAveragePool", {"x"}, "p"), node("GlobalAveragePool", {"p"}, "q"),
                    node("Conv", {"q", "w"}, "g"), node("Mul", {"p", "g"}, "m"), node("Add", {"p", "m"}, "e"),
                    node("Resize", {"x", "", "scales"}, "up", nearest_resize_attributes())};
  for (const std::string mean : {"p", "e"}) {
    Names nodes = means;
    nodes.push_back(node("Add", {mean, "up"}, "y"));
    const IrGraph graph = lower(nodes, {float_tensor("w", {1, 1, 1, 1}, {1}), float_tensor("scales", {4}, {1, 1, 2, 2})});
    const IrNode& merge = graph.nodes.back();
    require(merge.op == IrOp::kScaleMerge, "the Add became a ScaleMerge");
    require_equal(graph.values[size_t(merge.inputs[0])].name, "p", "of the means");
    require_equal(merge.inputs[1] >= 0, mean == "e", "with the gate they have");
    require_equal(merge.inputs[2], graph.input, "and the map that is made larger");
  }
}

// A Resize by a fractional factor is no whole-pixel copy and stays a Resize.
void leaves_a_fractional_resize_alone() {
  const IrGraph graph = lower({node("Conv", {"x", "wa"}, "a"), node("Conv", {"x", "wb"}, "b"),
                               node("Resize", {"b", "", "scales"}, "up", nearest_resize_attributes()),
                               node("Add", {"a", "up"}, "y")},
                              {float_tensor("wa", {2, 1, 1, 1}, {1, 1}), float_tensor("wb", {2, 1, 1, 1}, {1, 1}),
                               float_tensor("scales", {4}, {1, 1, 1.5F, 1.5F})});
  require_equal(graph.nodes.size(), size_t(4), "nothing is absorbed");
  require(graph.nodes[2].op == IrOp::kResize && graph.nodes[3].op == IrOp::kBinary, "Resize and Add stay");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "graph-ir-test", "graph lowering ok",
      {folds_batch_norm_and_hard_swish_pattern, folds_reshaped_bias, folds_swish_pattern, folds_hard_swish_operator,
       folds_matmul_bias, counts_the_terms_of_a_convolution,
       keeps_the_output_shape_a_transposed_convolution_names, passes_on_that_padding_is_to_be_the_same, folds_layer_norm_pattern,
       keeps_a_layer_norm_pattern_whose_scale_is_repeated, keeps_a_layer_norm_pattern_over_other_axes,
       takes_a_layer_normalization_with_a_scale_for_each_column, keeps_an_add_that_is_no_bias,
       refuses_a_constant_that_does_not_fit_the_channels, keeps_a_plain_reduce_mean,
       keeps_shape_arithmetic_on_the_host_and_prunes_the_unread, refuses_an_unknown_op_by_name,
       refuses_a_dilated_convolution, fuses_an_excite_into_one_merge, keeps_an_excite_by_another_map,
       fuses_upsampled_adds_and_concats,
       leaves_a_fractional_resize_alone, leaves_an_add_of_a_constant_to_a_resize_alone,
       fuses_an_add_of_plane_means_to_a_resize,
       refuses_a_window_the_kernels_do_not_compute});
}
