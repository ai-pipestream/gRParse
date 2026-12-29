#pragma once

// The lowering of graph_ir.h, shared by its two files: graph_ir.cpp holds the
// fusions (a convolution or a MatMul with what follows it, LayerNorm) and
// graph_ir_ops.cpp the operators that lower one to one.

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "levelzero/graph_ir.h"

namespace grparse::levelzero::graph {

class Lowering {
 public:
  Lowering(OnnxGraph graph, std::string what);
  IrGraph run();

 private:
  [[noreturn]] void fail(const std::string& where, const std::string& expected) const;

  int value_of(const std::string& name);
  // An operand of device arithmetic: an integer constant becomes a float one.
  int device_value_of(const std::string& name);
  size_t add_weights(const std::vector<float>& values);
  size_t store(const std::vector<double>& values);
  void emit(IrNode n, const std::string& output);

  const OnnxTensor* constant(const std::string& name) const;
  // A float constant's values, folding a Reshape of a constant (Paddle's
  // bias and LayerNorm parameters arrive that way).
  std::optional<std::vector<float>> float_constant(const std::string& name) const;
  // Whether the `count` values float_constant gives for `name` lie along the axis with `behind` axes after it, and
  // so are not repeated there.  One value alone is taken to: it is the same everywhere.
  bool lies_along(const std::string& name, size_t count, size_t behind) const;
  std::optional<float> scalar(const std::string& name) const;
  // An integer list an operator takes as an attribute or, in later opsets, as a constant input.
  std::optional<std::vector<int64_t>> int_list(const OnnxNode& n, const char* attribute, size_t input) const;
  std::optional<size_t> producer_of(const std::string& name) const;
  const std::vector<size_t>& consumers(const std::string& name) const;
  // The one node that reads `name`, when exactly one does and it is `op`.
  std::optional<size_t> sole(const std::string& name, const char* op) const;
  const OnnxNode& node(size_t index) const;
  int64_t attr_int(const OnnxNode& n, const char* name, int64_t fallback) const;
  std::vector<int64_t> attr_ints(const OnnxNode& n, const char* name, std::vector<int64_t> fallback) const;
  float attr_float(const OnnxNode& n, const char* name, float fallback) const;
  // Whether `name` holds integers or booleans: a constant of such a type, or
  // what an operator computed from one.
  bool integer(const std::string& name) const;

  // After `name`, the activation the graph applies to it alone, consumed.
  // Returns the activation's output name.
  std::string fuse_activation(const std::string& name, IrNode* out);
  // A bias Add of a constant after `name`, folded into `bias`.  The channels have `behind` axes after them.
  std::string fuse_bias(const std::string& name, int channels, size_t behind, std::vector<double>* bias);
  // BatchNormalization after `name`, folded into the per-output-channel
  // scale of `weights` (blocks of `per_output` floats, output-major unless
  // `input_major`) and into `bias`.
  std::string fuse_batch_norm(const std::string& name, int channels, size_t per_output, bool input_major,
                              int in_channels, std::vector<double>* weights, std::vector<double>* bias);
  // A Mul by a per-channel constant after `name` (a batch norm an exporter
  // froze into a scale and a shift), folded the same way.
  std::string fuse_scale(const std::string& name, int channels, size_t per_output, std::vector<double>* weights,
                         std::vector<double>* bias);

  // The kernel, strides and padding of a convolution or a pool, whose kernel_shape is `kernel`.
  void read_window(const OnnxNode& n, const std::vector<int64_t>& kernel, IrNode* out) const;

  void lower(size_t index);
  void lower_conv(const OnnxNode& n, bool transposed);
  void lower_matmul(const OnnxNode& n);
  void lower_gemm(const OnnxNode& n);
  // ReduceMean, Sub, Pow 2, ReduceMean, Add eps, Sqrt, Div, Mul gamma, Add beta.
  bool lower_layer_norm(size_t index);
  // The operators of graph_ir_ops.cpp; false when `n` is none of them.
  bool lower_indexing(const OnnxNode& n, const std::string& out);
  bool lower_elementwise(const OnnxNode& n, const std::string& out);
  // Drops nodes no output depends on (the shape subgraphs the fusions left behind).
  void prune();

  OnnxGraph g_;
  std::string what_;
  std::map<std::string, std::vector<size_t>> consumers_;
  std::map<std::string, int> ids_;
  std::set<size_t> done_;
  std::set<std::string> integer_;
  IrGraph ir_;
};

}  // namespace grparse::levelzero::graph
