// What the graph lowering (src/levelzero/graph_ir.h) does for a query-based
// detector and an EfficientNet, on hand-encoded ONNX graphs: constants are
// folded before anything is lowered (a bound input and the shapes computed
// from it, weights an exporter Splits and Transposes), a frozen batch norm
// and a directly written swish fold into their convolution, a Gemm is a
// MatMul by a constant, and integers computed on the data are tracked, so
// their Div truncates.  No model file and no device: this runs in every flavor.
#include <cstdint>
#include <format>
#include <stdexcept>
#include <string>
#include <vector>

#include "levelzero/graph_ir.h"
#include "levelzero/onnx_initializers.h"
#include "support/check.h"
#include "support/onnx_bytes.h"

namespace {

using grparse::levelzero::OnnxTensor;
using grparse::levelzero::parse_onnx_graph;
using grparse::levelzero::graph::Activation;
using grparse::levelzero::graph::BinaryOp;
using grparse::levelzero::graph::IrGraph;
using grparse::levelzero::graph::IrNode;
using grparse::levelzero::graph::IrOp;
using grparse::levelzero::graph::LowerOptions;
using grparse::levelzero::graph::UnaryOp;
using grparse::levelzero::graph::lower_onnx_graph;
using grparse_test::require;
using grparse_test::require_equal;
using grparse_test::onnx::float_tensor;
using grparse_test::onnx::int64_tensor;
using grparse_test::onnx::int_attribute;
using grparse_test::onnx::ints_attribute;
using grparse_test::onnx::model;
using grparse_test::onnx::node;
using grparse_test::onnx::node_of;

using Names = std::vector<std::string>;

IrGraph lower(const Names& nodes, const Names& tensors, const Names& outputs = {"y"}, const Names& inputs = {"x"},
              const LowerOptions& options = {}) {
  return lower_onnx_graph(parse_onnx_graph(model(nodes, tensors, inputs, outputs), "test graph"), "test graph", options);
}

std::vector<float> floats(const IrGraph& graph, size_t at, size_t count) {
  return {graph.weights.begin() + std::ptrdiff_t(at), graph.weights.begin() + std::ptrdiff_t(at + count)};
}

const IrNode& producer(const IrGraph& graph, std::string_view name) {
  for (const IrNode& candidate : graph.nodes) {
    if (graph.values[size_t(candidate.output)].name == name) return candidate;
  }
  throw std::runtime_error("nothing produces " + std::string(name));
}

// PyTorch writes an attention's projections as one [2K, K] tensor it Splits
// and Transposes: each half becomes a MatMul by a constant with its bias.
void folds_split_and_transposed_weights() {
  const IrGraph graph = lower(
      {node_of("Split", {"w"}, {"w0", "w1"}, {int_attribute("axis", 0), int_attribute("num_outputs", 2)}),
       node("Transpose", {"w0"}, "w0t", {ints_attribute("perm", {1, 0})}), node("MatMul", {"x", "w0t"}, "m"),
       node("Add", {"m", "b"}, "y")},
      {float_tensor("w", {4, 2}, {1, 2, 3, 4, 5, 6, 7, 8}), float_tensor("b", {2}, {0.5F, -0.5F})});
  require_equal(graph.nodes.size(), size_t(1), "the Split and the Transpose are gone");
  const IrNode& matmul = graph.nodes[0];
  require(matmul.op == IrOp::kMatMulConst && matmul.k == 2 && matmul.n == 2, "a MatMul by a constant [2, 2]");
  // The first half [[1, 2], [3, 4]] transposed, as [K][N].
  require(floats(graph, matmul.weights, 4) == std::vector<float>({1, 3, 2, 4}), "the weights are the half, transposed");
  require(floats(graph, matmul.bias, 2) == std::vector<float>({0.5F, -0.5F}), "the Add is its bias");
}

// A graph input bound to a constant: the batch size read from its shape and
// multiplied into a Reshape target is a constant when the graph is lowered.
void folds_what_a_bound_input_determines() {
  LowerOptions options;
  OnnxTensor sizes;
  sizes.dims = {1, 2};
  sizes.data_type = 7;
  sizes.ints = {640, 480};
  options.bound["sizes"] = sizes;
  const IrGraph graph = lower(
      {node("Shape", {"sizes"}, "s", {int_attribute("start", 0), int_attribute("end", 1)}),
       node("Squeeze", {"s"}, "batch"), node("Mul", {"batch", "eight"}, "heads"),
       node("Reshape", {"heads", "minus_one"}, "h1"), node("Concat", {"h1", "tail"}, "target", {int_attribute("axis", 0)}),
       node("Reshape", {"x", "target"}, "y")},
      {int64_tensor("eight", {}, {8}), int64_tensor("minus_one", {1}, {-1}), int64_tensor("tail", {1}, {32})}, {"y"},
      {"x", "sizes"}, options);
  require_equal(graph.nodes.size(), size_t(1), "only the Reshape of the data is left");
  const auto& target = graph.values[size_t(graph.nodes[0].inputs.at(1))];
  require(target.host && target.ints == std::vector<int64_t>({8, 32}), "its target is the folded [8, 32]");
  bool refused = false;
  try {
    (void)lower({node("Relu", {"x"}, "y")}, {}, {"y"}, {"x"}, options);
  } catch (const std::runtime_error& error) {
    refused = std::string(error.what()).contains("no graph input named sizes");
  }
  require(refused, "binding an input the graph does not have is refused by name");
}

// Constants are repeated as ONNX broadcasts them, an axis of one element up to the other's, and an empty axis beside
// it stays empty.  Axes are added and dropped in whatever order they are named.
void folds_constants_of_any_shape() {
  struct Case {
    std::string what, op, a, b;
    std::vector<int64_t> shape;
    std::vector<float> values;
  };
  const auto a = [](std::vector<int64_t> dims, std::vector<int64_t> values) { return int64_tensor("a", dims, values); };
  const auto b = [](std::vector<int64_t> dims, std::vector<int64_t> values) { return int64_tensor("b", dims, values); };
  const auto lowered = [](const std::string& op, const std::string& first, const std::string& second) {
    return lower({node(op, {"a", "b"}, "c"), node("Mul", {"x", "c"}, "y")}, {first, second});
  };
  const std::vector<Case> cases = {
      {"an empty list and a list of one", "Add", a({0}, {}), b({1}, {5}), {0}, {}},
      {"a list of one and an empty list", "Sub", a({1}, {5}), b({0}, {}), {0}, {}},
      {"an empty list and a number", "Mul", a({0}, {}), b({}, {5}), {0}, {}},
      {"a number and a list", "Sub", a({}, {10}), b({3}, {1, 2, 3}), {3}, {9, 8, 7}},
      {"a number and a list of one", "Add", a({}, {1}), b({1}, {2}), {1}, {3}},
      {"two lists", "Div", a({2}, {7, 8}), b({2}, {2, 4}), {2}, {3, 2}},
      {"a column and a row", "Add", a({2, 1}, {10, 20}), b({1, 2}, {1, 2}), {2, 2}, {11, 12, 21, 22}},
      {"no elements expanded to one", "Expand", a({0}, {}), b({1}, {1}), {0}, {}},
      {"one element expanded to none", "Expand", a({1}, {5}), b({1}, {0}), {0}, {}},
      {"three elements expanded to one", "Expand", a({3}, {1, 2, 3}), b({1}, {1}), {3}, {1, 2, 3}},
      {"two axes added, the last one first", "Unsqueeze", a({2}, {1, 2}), b({2}, {2, 0}), {1, 2, 1}, {1, 2}},
      {"two axes dropped, the last one first", "Squeeze", a({1, 2, 1}, {1, 2}), b({2}, {-1, 0}), {2}, {1, 2}},
      {"every axis of one element dropped", "Squeeze", a({1, 2, 1}, {1, 2}), b({0}, {}), {2}, {1, 2}},
      {"a column expanded to a row's width", "Expand", a({2, 1}, {1, 2}), b({1}, {3}), {2, 3}, {1, 1, 1, 2, 2, 2}},
  };
  for (const Case& one : cases) {
    const IrGraph graph = lowered(one.op, one.a, one.b);
    const auto& folded = graph.values[size_t(producer(graph, "y").inputs.at(1))];
    require(folded.constant && folded.shape == one.shape, one.what + ": the shape");
    require(floats(graph, folded.weights, one.values.size()) == one.values, one.what + ": the values");
  }
  for (const std::string op : {"Add", "Expand"}) {
    std::string said = "nothing";
    try {
      (void)lowered(op, a({2}, {1, 2}), b({1}, {3}));
      if (op == "Add") (void)lowered(op, a({2}, {1, 2}), b({3}, {1, 2, 3}));
    } catch (const std::runtime_error& error) {
      said = error.what();
    }
    require_equal(said, "test graph: constant node c (" + op + "): shapes that broadcast to one", "two beside three");
  }
}

// A Reshape keeps an axis where its target says 0 and gives one axis what the others leave.  With allowzero a 0 is an
// axis without elements.
void reshapes_constants() {
  struct Case {
    std::vector<int64_t> from, target;
    bool allowzero;
    std::vector<int64_t> shape;  // of the result, when it is not refused
    bool refused = false;
  };
  const std::vector<Case> cases = {
      {{2, 2}, {4}, false, {4}},
      {{2, 2}, {-1}, false, {4}},
      {{2, 2}, {0, -1}, false, {2, 2}},
      {{2, 2}, {1, 0, -1}, false, {1, 2, 2}},
      {{4}, {1, -1, 2}, true, {1, 2, 2}},
      {{2, 0}, {0, -1}, false, {2, 0}},
      {{2, 0}, {0, 3}, true, {0, 3}},
      {{2, 0}, {0, 3}, false, {}, true},
      {{2, 0}, {2, 0, -1}, false, {}, true},
      {{2, 0}, {0, -1}, true, {}, true},
      {{2, 2}, {-2, -2}, false, {}, true},
      {{2, 2}, {-4, -1}, false, {}, true},
      {{2, 2}, {-1, -1}, false, {}, true},
      {{2, 2}, {-1, 3}, false, {}, true},
      {{2, 2}, {5}, false, {}, true},
      {{4}, {4, 0}, false, {}, true},
      {{4}, {0, 4}, true, {}, true},
  };
  for (const Case& one : cases) {
    std::vector<int64_t> values;
    for (int64_t i = 0; i < (one.from.back() == 0 ? 0 : 4); ++i) values.push_back(i + 1);
    const std::string what = std::format("{} to {}, allowzero {}", one.from, one.target, one.allowzero);
    try {
      const IrGraph graph = lower({node("Reshape", {"a", "to"}, "c", {int_attribute("allowzero", one.allowzero)}),
                                   node("Mul", {"x", "c"}, "y")},
                                  {int64_tensor("a", one.from, values),
                                   int64_tensor("to", {int64_t(one.target.size())}, one.target)});
      require(!one.refused, what + " is refused");
      const auto& folded = graph.values[size_t(producer(graph, "y").inputs.at(1))];
      require(folded.constant && folded.shape == one.shape, what + ": the shape");
    } catch (const std::runtime_error& error) {
      if (!one.refused) throw;
      require_equal(std::string(error.what()),
                    "test graph: constant node c (Reshape): a target that does not hold the tensor", what);
    }
  }
}

// A constant node that asks for something its tensor does not have is refused by name when the graph is lowered.
void refuses_what_a_constant_does_not_have() {
  struct Case {
    std::string what, node, tensor, refusal;
  };
  const std::string a = int64_tensor("a", {1, 2}, {3, 4});
  const std::vector<Case> cases = {
      {"a Squeeze of a third axis", node("Squeeze", {"a", "n"}, "c"), int64_tensor("n", {1}, {2}),
       "c (Squeeze): axes that fit the tensor"},
      {"a Squeeze of an axis before the first", node("Squeeze", {"a", "n"}, "c"), int64_tensor("n", {1}, {-3}),
       "c (Squeeze): axes that fit the tensor"},
      {"a Squeeze of two elements", node("Squeeze", {"a", "n"}, "c"), int64_tensor("n", {1}, {1}),
       "c (Squeeze): axes that fit the tensor"},
      {"an Unsqueeze behind the last axis", node("Unsqueeze", {"a", "n"}, "c"), int64_tensor("n", {1}, {3}),
       "c (Unsqueeze): axes that fit the tensor"},
      {"an Unsqueeze before the first axis", node("Unsqueeze", {"a", "n"}, "c"), int64_tensor("n", {1}, {-4}),
       "c (Unsqueeze): axes that fit the tensor"},
      {"an Unsqueeze at one place twice", node("Unsqueeze", {"a", "n"}, "c"), int64_tensor("n", {2}, {0, -4}),
       "c (Unsqueeze): axes that fit the tensor"},
      {"a Transpose with a third axis", node("Transpose", {"a"}, "c", {ints_attribute("perm", {0, 2})}), a,
       "c (Transpose): an order of the tensor's axes"},
      {"a Transpose with one axis twice", node("Transpose", {"a"}, "c", {ints_attribute("perm", {1, 1})}), a,
       "c (Transpose): an order of the tensor's axes"},
      {"a Transpose counting from the end", node("Transpose", {"a"}, "c", {ints_attribute("perm", {-1, 0})}), a,
       "c (Transpose): an order of the tensor's axes"},
      {"a Transpose of one axis of two", node("Transpose", {"a"}, "c", {ints_attribute("perm", {0})}), a,
       "c (Transpose): an order of the tensor's axes"},
      {"a Split of a third axis", node_of("Split", {"a", "n"}, {"c", "c2"}, {int_attribute("axis", 2)}),
       int64_tensor("n", {2}, {1, 1}), "c (Split): an axis the tensor has"},
      {"a Split into more than there is", node_of("Split", {"a", "n"}, {"c", "c2"}, {int_attribute("axis", 1)}),
       int64_tensor("n", {2}, {1, 2}), "c (Split): parts that make up the axis"},
      {"a Split into less than nothing", node_of("Split", {"a", "n"}, {"c", "c2"}, {int_attribute("axis", 1)}),
       int64_tensor("n", {2}, {3, -1}), "c (Split): parts that make up the axis"},
      {"a Concat along a third axis", node("Concat", {"a", "a"}, "c", {int_attribute("axis", 2)}), a,
       "c (Concat): an axis the tensor has"},
      {"a Concat beside one element more", node("Concat", {"a", "n"}, "c", {int_attribute("axis", 0)}),
       int64_tensor("n", {1, 3}, {5, 6, 7}), "c (Concat): parts of one size along the other axes"},
      {"a Concat of a row and a list", node("Concat", {"a", "n"}, "c", {int_attribute("axis", 1)}),
       int64_tensor("n", {2}, {5, 6}), "c (Concat): parts of one size along the other axes"},
      {"a Tile of one axis of two", node("Tile", {"a", "n"}, "c"), int64_tensor("n", {1}, {2}),
       "c (Tile): a repeat count for each axis"},
      {"a Tile of less than nothing", node("Tile", {"a", "n"}, "c"), int64_tensor("n", {2}, {-1, 1}),
       "c (Tile): a repeat count for each axis"},
      {"an Expand to less than nothing", node("Expand", {"a", "n"}, "c"), int64_tensor("n", {2}, {-1, 2}),
       "c (Expand): shapes that broadcast to one"},
  };
  for (const Case& one : cases) {
    std::string said = "nothing";
    try {
      const Names tensors = one.tensor == a ? Names{a} : Names{a, one.tensor};
      (void)lower({one.node, node("Mul", {"x", "c"}, "y")}, tensors);
    } catch (const std::runtime_error& error) {
      said = error.what();
    }
    require_equal(said, "test graph: constant node " + one.refusal, one.what);
  }
}

// Conv, Mul by a per-channel constant, Add of one, then x * sigmoid(x): one
// convolution, the scale in its weights and bias.
void folds_a_frozen_batch_norm_and_a_direct_swish() {
  const IrGraph graph = lower(
      {node("Conv", {"x", "w"}, "c", {ints_attribute("pads", {0, 0, 1, 1}), ints_attribute("strides", {2, 2})}),
       node("Mul", {"c", "scale"}, "m"), node("Add", {"m", "shift"}, "a"), node("Sigmoid", {"a"}, "s"),
       node("Mul", {"a", "s"}, "y")},
      {float_tensor("w", {2, 1, 1, 1}, {2, 3}), float_tensor("scale", {1, 2, 1, 1}, {10, 100}),
       float_tensor("shift", {1, 2, 1, 1}, {1, -1})});
  require_equal(graph.nodes.size(), size_t(1), "one operation is left");
  const IrNode& conv = graph.nodes[0];
  require(conv.op == IrOp::kConv && conv.activation == Activation::kSwish, "a convolution with a swish");
  require(floats(graph, conv.weights, 2) == std::vector<float>({20, 300}), "the scale is in the weights");
  require(floats(graph, conv.bias, 2) == std::vector<float>({1, -1}), "the shift is the bias");
  require(conv.pad_h == 0 && conv.pad_h_end == 1 && conv.pad_w == 0 && conv.pad_w_end == 1,
          "padding after the last row and column only is kept as it is");
}

// Gemm with transB: Y = X W^T + C.
void lowers_gemm_to_a_matmul_by_a_constant() {
  const IrGraph graph = lower({node("Gemm", {"x", "w", "c"}, "y", {int_attribute("transB", 1)})},
                              {float_tensor("w", {3, 2}, {1, 2, 3, 4, 5, 6}), float_tensor("c", {3}, {7, 8, 9})});
  const IrNode& gemm = graph.nodes.at(0);
  require(gemm.op == IrOp::kMatMulConst && gemm.k == 2 && gemm.n == 3, "a MatMul of [.., 2] to [.., 3]");
  require(floats(graph, gemm.weights, 6) == std::vector<float>({1, 3, 5, 2, 4, 6}), "the weights as [K][N]");
  require(floats(graph, gemm.bias, 3) == std::vector<float>({7, 8, 9}), "C is the bias");
}

// TopK's indices are integers: the exporter's floor division of them is a
// truncating Div and a Mod, their constants floats on the device, and the
// graph is marked as holding integers.  A Cast of them to bool compares.
void tracks_integers_computed_on_the_data() {
  const IrGraph graph = lower(
      {node_of("TopK", {"x", "k"}, {"values", "indices"}, {int_attribute("axis", -1)}),
       node("Div", {"indices", "seventeen"}, "query"), node("Mod", {"indices", "seventeen"}, "label"),
       node("Cast", {"label"}, "nonzero", {int_attribute("to", 9)}),
       node("Div", {"values", "two"}, "halved")},
      {int64_tensor("k", {1}, {3}), int64_tensor("seventeen", {}, {17}), float_tensor("two", {}, {2})},
      {"query", "nonzero", "halved"});
  require(graph.integers, "the graph holds integers as floats");
  require(producer(graph, "query").binary == BinaryOp::kDivTrunc, "a Div of integers truncates");
  require(producer(graph, "halved").binary == BinaryOp::kDiv, "a Div of floats does not");
  const IrNode& cast = producer(graph, "nonzero");
  require(cast.op == IrOp::kUnary && cast.unary == UnaryOp::kNonZero, "a Cast to bool is a comparison with zero");
  const auto& divisor = graph.values[size_t(producer(graph, "query").inputs.at(1))];
  require(!divisor.host && graph.weights.at(divisor.weights) == 17.0F, "the integer constant is a float on the device");
  const IrNode& indices = producer(graph, "indices");
  require(indices.op == IrOp::kTopK && indices.k == 3 && indices.n == 1, "the indices of the 3 largest");
}

// A Split of data with its sizes given is a Slice per part.
void lowers_a_split_of_data_to_slices() {
  const IrGraph graph = lower(
      {node_of("Split", {"x", "sizes"}, {"a", "b"}, {int_attribute("axis", 2)}), node("Add", {"a", "b"}, "y")},
      {int64_tensor("sizes", {2}, {6, 2})});
  const IrNode& second = producer(graph, "b");
  require(second.op == IrOp::kSlice && second.ints == std::vector<int64_t>({2, 6, 2, 8}),
          "the second part: axis 2, from 6, 2 long, of 8");
  std::string said = "nothing";
  try {
    (void)lower({node_of("Split", {"x", "sizes"}, {"a", "b", "c"}, {int_attribute("axis", 2)}),
                 node("Add", {"a", "c"}, "y")},
                {int64_tensor("sizes", {3}, {3, -1, 6})});
  } catch (const std::runtime_error& error) {
    said = error.what();
  }
  require_equal(said, "test graph: a is not a Split with the size of each part given", "a part of less than nothing");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "graph-fold-test", "constant folding and the detector's operators ok",
      {folds_split_and_transposed_weights, folds_what_a_bound_input_determines, folds_constants_of_any_shape,
       reshapes_constants,
       refuses_what_a_constant_does_not_have, folds_a_frozen_batch_norm_and_a_direct_swish,
       lowers_gemm_to_a_matmul_by_a_constant, tracks_integers_computed_on_the_data, lowers_a_split_of_data_to_slices});
}
