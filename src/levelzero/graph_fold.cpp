// Constant folding ahead of the graph lowering (graph_ir.h fold_constants):
// a node whose inputs are all constants is evaluated here and its outputs
// become constants.  Exporters leave such nodes around weights (PyTorch
// writes an attention's three projections as one tensor it Splits and
// Transposes) and around shapes (a batch size read from an input the caller
// has bound, multiplied into Reshape targets).
#include <algorithm>
#include <format>
#include <functional>
#include <numeric>
#include <stdexcept>
#include <utility>

#include "levelzero/graph_ir.h"
#include "levelzero/graph_shapes.h"

namespace grparse::levelzero::graph {
namespace {

constexpr int kFloat = 1, kInt32 = 6, kInt64 = 7, kBool = 9;

using Dims = Shape;

size_t count_of(const Dims& dims) {
  return std::accumulate(dims.begin(), dims.end(), size_t{1}, [](size_t a, int64_t d) { return a * size_t(d); });
}

size_t held(const OnnxTensor& t) { return t.data_type == kFloat ? t.values.size() : t.ints.size(); }

Dims strides_of(const Dims& dims) {
  Dims strides(dims.size(), 1);
  for (size_t d = dims.size(); d-- > 1;) strides[d - 1] = strides[d] * dims[d];
  return strides;
}

OnnxTensor typed(Dims dims, int data_type) {
  OnnxTensor out;
  out.dims = std::move(dims);
  out.data_type = data_type;
  return out;
}

// A tensor of `dims` whose element at a multi-index is `source`'s element at
// the flat index `from` gives for it.
OnnxTensor remap(const OnnxTensor& source, Dims dims, const std::function<size_t(const Dims&)>& from) {
  OnnxTensor out;
  out.data_type = source.data_type;
  const size_t count = count_of(dims);
  Dims at(dims.size(), 0);
  for (size_t i = 0; i < count; ++i) {
    const size_t s = from(at);
    if (source.data_type == kFloat) {
      out.values.push_back(source.values.at(s));
    } else {
      out.ints.push_back(source.ints.at(s));
    }
    for (size_t d = dims.size(); d-- > 0;) {
      if (++at[d] < dims[d]) break;
      at[d] = 0;
    }
  }
  out.dims = std::move(dims);
  return out;
}

// `x` with its axes of one element repeated up to `dims`, which it broadcasts to.
OnnxTensor repeated_to(const OnnxTensor& x, const Dims& dims) {
  const size_t lead = dims.size() - x.dims.size();
  const Dims strides = strides_of(x.dims);
  return remap(x, dims, [&](const Dims& at) {
    size_t s = 0;
    for (size_t d = lead; d < dims.size(); ++d) s += x.dims[d - lead] == 1 ? 0 : size_t(at[d] * strides[d - lead]);
    return s;
  });
}

class Folder {
 public:
  Folder(OnnxGraph* graph, const std::string& what) : g_(*graph), what_(what) {}

  void run() {
    std::vector<OnnxNode> kept;
    for (OnnxNode& node : g_.nodes) {
      if (node.op_type != "Constant" && !fold(node)) kept.push_back(std::move(node));
    }
    g_.nodes = std::move(kept);
  }

 private:
  [[noreturn]] void fail(const OnnxNode& node, const std::string& why) const {
    throw std::runtime_error(std::format("{}: constant node {} ({}): {}", what_,
                                         node.outputs.empty() ? "?" : node.outputs[0], node.op_type, why));
  }

  const OnnxTensor* constant(const std::string& name) const {
    const auto found = g_.constants.find(name);
    return found == g_.constants.end() ? nullptr : &found->second;
  }

  // The shape both broadcast to.
  Dims broadcast(const OnnxNode& node, const Dims& a, const Dims& b) const {
    const auto shape = broadcast_shape(a, b);
    if (!shape) fail(node, "shapes that broadcast to one");
    return *shape;
  }

  // The axis `node` names, one of `rank`.
  size_t axis_of(const OnnxNode& node, size_t rank) const {
    const OnnxAttribute* a = node.attribute("axis");
    const auto axis = axis_in(a == nullptr ? 0 : a->i, rank);
    if (!axis) fail(node, "an axis the tensor has");
    return *axis;
  }

  // An axes or sizes list: the attribute, or the constant input at `input`.
  std::optional<Dims> list(const OnnxNode& node, const char* attribute, size_t input) const {
    if (const OnnxAttribute* a = node.attribute(attribute)) return a->ints;
    if (input < node.inputs.size() && !node.inputs[input].empty()) {
      if (const OnnxTensor* t = constant(node.inputs[input])) return t->ints;
    }
    return std::nullopt;
  }

  bool fold(const OnnxNode& node) {
    static const char* const kOps[] = {"Shape", "Squeeze", "Unsqueeze", "Reshape", "Concat", "Cast", "Mul", "Add", "Sub",
                                       "Div", "Split", "Transpose", "Expand", "Tile", "Identity"};
    if (std::ranges::find(kOps, node.op_type) == std::end(kOps)) return false;
    std::vector<const OnnxTensor*> in;
    for (const std::string& name : node.inputs) {
      const OnnxTensor* t = name.empty() ? nullptr : constant(name);
      if (t == nullptr && !name.empty()) return false;
      // A tensor of a type the reader does not hold has no values to fold.
      if (t != nullptr && held(*t) != count_of(t->dims)) return false;
      in.push_back(t);
    }
    if (in.empty() || in[0] == nullptr) return false;
    // Float arithmetic stays an operation: the device computes it as it computes the rest.
    const bool arithmetic = node.op_type == "Mul" || node.op_type == "Add" || node.op_type == "Sub" || node.op_type == "Div";
    if (arithmetic && (in.size() != 2 || in[1] == nullptr || in[0]->data_type == kFloat || in[1]->data_type == kFloat)) {
      return false;
    }
    if (node.op_type == "Cast") {
      const OnnxAttribute* to = node.attribute("to");
      if (to == nullptr || (to->i != kFloat && to->i != kBool && to->i != kInt64 && to->i != kInt32)) return false;
    }
    std::vector<OnnxTensor> out = evaluate(node, in);
    if (out.size() != node.outputs.size()) fail(node, "an output count the folding does not produce");
    for (size_t i = 0; i < out.size(); ++i) g_.constants[node.outputs[i]] = std::move(out[i]);
    return true;
  }

  std::vector<OnnxTensor> evaluate(const OnnxNode& node, const std::vector<const OnnxTensor*>& in) {
    const std::string& op = node.op_type;
    const OnnxTensor& x = *in[0];
    const size_t rank = x.dims.size();
    const auto attr = [&](const char* name, int64_t fallback) {
      const OnnxAttribute* a = node.attribute(name);
      return a == nullptr ? fallback : a->i;
    };
    if (op == "Identity") return {x};
    if (op == "Shape") {
      const int64_t n = int64_t(rank);
      const auto clamp = [n](int64_t at) { return std::clamp(at < 0 ? at + n : at, int64_t{0}, n); };
      const int64_t start = clamp(attr("start", 0)), end = clamp(attr("end", n));
      OnnxTensor out = typed({std::max<int64_t>(end - start, 0)}, kInt64);
      for (int64_t d = start; d < end; ++d) out.ints.push_back(x.dims[size_t(d)]);
      return {out};
    }
    if (op == "Cast") {
      const int64_t to = attr("to", 0);
      OnnxTensor out = typed(x.dims, int(to));
      const bool from_float = x.data_type == kFloat;
      for (size_t i = 0; i < held(x); ++i) {
        if (to == kFloat) {
          out.values.push_back(from_float ? x.values[i] : float(x.ints[i]));
        } else if (to == kBool) {
          out.ints.push_back(from_float ? x.values[i] != 0.0F : x.ints[i] != 0);
        } else {
          out.ints.push_back(from_float ? int64_t(x.values[i]) : x.ints[i]);
        }
      }
      return {out};
    }
    if (op == "Squeeze" || op == "Unsqueeze") {
      const Dims axes = list(node, "axes", 1).value_or(Dims{});
      const auto dims = op == "Squeeze" ? squeezed(x.dims, axes) : unsqueezed(x.dims, axes);
      if (!dims) fail(node, "axes that fit the tensor");
      OnnxTensor out = x;
      out.dims = *dims;
      return {out};
    }
    if (op == "Reshape") {
      OnnxTensor out = x;
      out.dims = in.at(1)->ints;
      size_t known = 1;
      for (size_t d = 0; d < out.dims.size(); ++d) {
        if (out.dims[d] == 0 && attr("allowzero", 0) == 0) out.dims[d] = x.dims.at(d);
        if (out.dims[d] != -1) known *= size_t(out.dims[d]);
      }
      for (int64_t& dim : out.dims) {
        if (dim == -1) dim = int64_t(held(x) / std::max<size_t>(known, 1));
      }
      if (count_of(out.dims) != held(x)) fail(node, "a target that does not hold the tensor");
      return {out};
    }
    if (op == "Transpose") {
      Dims perm = list(node, "perm", SIZE_MAX).value_or(Dims{});
      if (perm.empty()) {
        for (size_t d = rank; d-- > 0;) perm.push_back(int64_t(d));
      }
      if (!orders_axes(perm, rank)) fail(node, "an order of the tensor's axes");
      const Dims strides = strides_of(x.dims);
      Dims dims(rank);
      for (size_t d = 0; d < rank; ++d) dims[d] = x.dims[size_t(perm[d])];
      return {remap(x, dims, [&](const Dims& at) {
        size_t s = 0;
        for (size_t d = 0; d < rank; ++d) s += size_t(at[d] * strides[size_t(perm[d])]);
        return s;
      })};
    }
    if (op == "Expand") return {repeated_to(x, broadcast(node, x.dims, in.at(1)->ints))};
    if (op == "Tile") {
      const Dims strides = strides_of(x.dims);
      const Dims& repeats = in.at(1)->ints;
      if (repeats.size() != rank || std::ranges::any_of(repeats, [](int64_t count) { return count < 0; })) {
        fail(node, "a repeat count for each axis");
      }
      Dims dims(rank);
      for (size_t d = 0; d < rank; ++d) dims[d] = repeats[d] * x.dims[d];
      return {remap(x, dims, [&](const Dims& at) {
        size_t s = 0;
        for (size_t d = 0; d < rank; ++d) s += size_t((at[d] % x.dims[d]) * strides[d]);
        return s;
      })};
    }
    if (op == "Split") {
      const size_t axis = axis_of(node, rank);
      Dims sizes = list(node, "split", 1).value_or(Dims{});
      if (sizes.empty()) {
        const int64_t parts = int64_t(node.outputs.size());
        const int64_t each = (x.dims[axis] + parts - 1) / parts;
        for (int64_t p = 0; p < parts; ++p) sizes.push_back(std::min(each, x.dims[axis] - p * each));
      }
      if (std::ranges::any_of(sizes, [](int64_t size) { return size < 0; }) ||
          std::accumulate(sizes.begin(), sizes.end(), int64_t{0}) != x.dims[axis]) {
        fail(node, "parts that make up the axis");
      }
      const Dims strides = strides_of(x.dims);
      std::vector<OnnxTensor> out;
      int64_t begin = 0;
      for (const int64_t size : sizes) {
        Dims dims = x.dims;
        dims[axis] = size;
        out.push_back(remap(x, dims, [&](const Dims& at) {
          size_t s = size_t(begin * strides[axis]);
          for (size_t d = 0; d < rank; ++d) s += size_t(at[d] * strides[d]);
          return s;
        }));
        begin += size;
      }
      return out;
    }
    if (op == "Concat") {
      const size_t axis = axis_of(node, rank);
      OnnxTensor out = typed(x.dims, x.data_type);
      out.dims[axis] = 0;
      for (const OnnxTensor* part : in) {
        Dims beside = part->dims;
        if (beside.size() == rank) beside[axis] = x.dims[axis];
        if (beside != x.dims) fail(node, "parts of one size along the other axes");
        out.dims[axis] += part->dims[axis];
      }
      size_t outer = 1;
      for (size_t d = 0; d < axis; ++d) outer *= size_t(x.dims[d]);
      for (size_t o = 0; o < outer; ++o) {
        for (const OnnxTensor* part : in) {
          if (part->data_type != x.data_type && (part->data_type == kFloat || x.data_type == kFloat)) {
            fail(node, "parts of one type");
          }
          const size_t inner = held(*part) / outer;
          if (x.data_type == kFloat) {
            out.values.insert(out.values.end(), part->values.begin() + std::ptrdiff_t(o * inner),
                              part->values.begin() + std::ptrdiff_t((o + 1) * inner));
          } else {
            out.ints.insert(out.ints.end(), part->ints.begin() + std::ptrdiff_t(o * inner),
                            part->ints.begin() + std::ptrdiff_t((o + 1) * inner));
          }
        }
      }
      return {out};
    }
    // Add Sub Mul Div, on shapes: integers.
    OnnxTensor out = typed(broadcast(node, x.dims, in.at(1)->dims), x.data_type);
    const OnnxTensor left = repeated_to(x, out.dims), right = repeated_to(*in.at(1), out.dims);
    for (size_t i = 0; i < left.ints.size(); ++i) {
      const int64_t a = left.ints[i], b = right.ints[i];
      if (op == "Div" && b == 0) fail(node, "a division by a nonzero value");
      out.ints.push_back(op == "Add" ? a + b : op == "Sub" ? a - b : op == "Mul" ? a * b : a / b);
    }
    return {out};
  }

  OnnxGraph& g_;
  const std::string& what_;
};

}  // namespace

void fold_constants(OnnxGraph* graph, const std::map<std::string, OnnxTensor>& bound, const std::string& what) {
  for (const auto& [name, tensor] : bound) {
    const auto found = std::ranges::find(graph->inputs, name);
    if (found == graph->inputs.end()) {
      throw std::runtime_error(std::format("{}: no graph input named {} to bind", what, name));
    }
    graph->inputs.erase(found);
    graph->constants[name] = tensor;
  }
  Folder(graph, what).run();
}

}  // namespace grparse::levelzero::graph
