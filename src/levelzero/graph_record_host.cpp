// The operations that are known while a plan is recorded: integers on the host,
// such as shapes, and views of data under another shape.  Slice and Concat are
// here too, on the host or on the device by what they are given.
#include <algorithm>
#include <functional>

#include "levelzero/graph_runtime_internal.h"

namespace grparse::levelzero::graph {

void GraphModel::record_host(Recording& r, size_t index) {
  const IrNode& node = ir_.nodes[index];
  Value& out = r.values[size_t(node.output)];
  const auto host_ints = [&](size_t i) -> const std::vector<int64_t>& {
    if (i >= node.inputs.size() || node.inputs[i] < 0 || !r.operand(node, i).host)
      refuse(node, "an input is not a host integer");
    return r.operand(node, i).ints;
  };
  const std::string& op = node.onnx_op;
  Value& a = r.operand(node, 0);
  if (op == "Expand" || op == "Tile" || (op == "Gather" && !a.host)) {
    record_more(r, index);
  } else if (op == "Shape") {
    out.host = true;
    out.ints = a.shape;
    if (node.ints.size() == 2) {  // the dimensions from start to end
      const int64_t rank = int64_t(a.shape.size());
      const auto clamp = [rank](int64_t at) { return std::clamp(at < 0 ? at + rank : at, int64_t{0}, rank); };
      out.ints.assign(a.shape.begin() + clamp(node.ints[0]),
                      a.shape.begin() + std::max(clamp(node.ints[0]), clamp(node.ints[1])));
    }
    out.shape = {int64_t(out.ints.size())};
  } else if (op == "Cast") {
    r.view(out, a, a.shape);
  } else if (op == "Gather") {
    const auto& idx = host_ints(1);
    out.host = true;
    for (int64_t i : idx) out.ints.push_back(a.ints.at(size_t(i < 0 ? i + int64_t(a.ints.size()) : i)));
    out.shape = r.operand(node, 1).shape;
  } else if (op == "Squeeze" || op == "Unsqueeze") {
    std::vector<int64_t> axes = node.ints;
    if (node.inputs.size() > 1) axes = host_ints(1);
    const auto shape = op == "Squeeze" ? squeezed(a.shape, axes) : unsqueezed(a.shape, axes);
    if (!shape) refuse(node, "axes " + shown(axes) + " of " + shown(a.shape));
    r.view(out, a, *shape);
  } else if (op == "Reshape") {
    const auto& target = host_ints(1);
    Shape shape(target.begin(), target.end());
    int infer = -1;
    size_t known = 1;
    for (size_t d = 0; d < shape.size(); ++d) {
      if (shape[d] == 0) shape[d] = a.shape.at(d);
      if (shape[d] == -1) {
        infer = int(d);
      } else {
        known *= size_t(shape[d]);
      }
    }
    if (infer >= 0) shape[size_t(infer)] = int64_t(numel(a.shape) / std::max<size_t>(known, 1));
    if (numel(shape) != numel(a.shape)) refuse(node, "reshape of " + shown(a.shape) + " to " + shown(shape));
    r.view(out, a, shape);
  } else if (op == "Slice") {
    const auto& starts = host_ints(1);
    const auto& ends = host_ints(2);
    std::vector<int64_t> axes, steps;
    if (node.inputs.size() > 3 && node.inputs[3] >= 0) axes = host_ints(3);
    if (node.inputs.size() > 4 && node.inputs[4] >= 0) steps = host_ints(4);
    if (axes.empty()) {
      for (size_t i = 0; i < starts.size(); ++i) axes.push_back(int64_t(i));
    }
    if (steps.empty()) steps.assign(starts.size(), 1);
    if (ends.size() != starts.size() || axes.size() != starts.size() || steps.size() != starts.size()) {
      refuse(node, "a start, an end, an axis and a step for each cut");
    }
    const Shape& dims = a.host ? Shape{int64_t(a.ints.size())} : a.shape;
    Shape begin(dims.size(), 0), step(dims.size(), 1), shape = dims;
    for (size_t i = 0; i < axes.size(); ++i) {
      const auto at = axis_in(axes[i], dims.size());
      if (!at) refuse(node, std::format("axis {} of {}", axes[i], shown(dims)));
      const size_t axis = *at;
      const int64_t n = dims[axis];
      if (steps[i] != 1) refuse(node, "a slice step other than 1");
      const auto clamp = [n](int64_t at) { return std::clamp(at < 0 ? at + n : at, int64_t{0}, n); };
      begin[axis] = clamp(starts[i]);
      shape[axis] = std::max<int64_t>(clamp(ends[i]) - begin[axis], 0);
    }
    if (a.host) {
      out.host = true;
      out.ints.assign(a.ints.begin() + begin[0], a.ints.begin() + begin[0] + shape[0]);
      out.shape = shape;
      return;
    }
    if (shape.size() > 6) refuse(node, "more than six dimensions");
    out.shape = shape;
    r.place(out);
    NdArgs nd{.rank = int(shape.size())};
    int64_t stride = 1, start = 0;
    for (int d = int(shape.size()) - 1; d >= 0; --d) {
      nd.dims[d] = int(shape[size_t(d)]);
      nd.a[d] = int(stride);
      start += begin[size_t(d)] * stride;
      stride *= dims[size_t(d)];
    }
    nd.b[0] = int(start);
    const int count = int(numel(shape));
    r.launches.emplace_back(index, [=, this, &a_ref = a, &o_ref = out](char* arena) {
      const char* src = address(a_ref, arena);
      char* dst = address(o_ref, arena);
      set_arguments(kernels_->gather_nd, {argument(src), argument(dst), argument(nd), argument(count)});
      append_launch(kernels_->gather_nd, {groups_for(size_t(count), 256), 1, 1});
    });
  } else if (op == "Concat") {
    bool all_host = true;
    for (int id : node.inputs) all_host = all_host && r.values[size_t(id)].host;
    if (all_host) {
      out.host = true;
      for (int id : node.inputs) {
        const auto& v = r.values[size_t(id)].ints;
        out.ints.insert(out.ints.end(), v.begin(), v.end());
      }
      out.shape = {int64_t(out.ints.size())};
      return;
    }
    Shape shape = a.shape;
    const auto along = axis_in(node.axis, shape.size());
    if (!along) refuse(node, "a Concat along an axis of " + shown(shape));
    const size_t axis = *along;
    shape[axis] = 0;
    for (int id : node.inputs) {
      const Value& part = r.values[size_t(id)];
      if (part.host) refuse(node, "a Concat of device values got host integers");
      Shape beside = part.shape;
      if (beside.size() == shape.size()) beside[axis] = a.shape[axis];
      if (beside != a.shape) refuse(node, "a Concat of " + shown(a.shape) + " and " + shown(part.shape));
      shape[axis] += part.shape[axis];
    }
    out.shape = shape;
    r.place(out);
    const size_t outer = numel(Shape(shape.begin(), shape.begin() + int64_t(axis)));
    const size_t out_inner = numel(Shape(shape.begin() + int64_t(axis), shape.end()));
    size_t offset = 0;
    for (int id : node.inputs) {
      Value& part = r.values[size_t(id)];
      const size_t inner = numel(Shape(part.shape.begin() + int64_t(axis), part.shape.end()));
      const int o = int(outer), i = int(inner), s = int(out_inner);
      r.launches.emplace_back(index, [=, this, &p_ref = part, &o_ref = out](char* arena) {
        const char* src = address(p_ref, arena);
        char* dst = address(o_ref, arena) + offset * esize_;
        set_arguments(kernels_->copy_blocks, {argument(src), argument(dst), argument(o), argument(i), argument(s)});
        append_launch(kernels_->copy_blocks, {groups_for(size_t(o) * size_t(i), 256), 1, 1});
      });
      offset += inner;
    }
  } else {
    refuse(node, "an op the runtime does not run");
  }
}

}  // namespace grparse::levelzero::graph
