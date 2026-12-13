#include "form_keying_checkbox_blocks.h"

#include <algorithm>
#include <optional>
#include <set>
#include <tuple>

namespace grparse::pdf_form {
namespace {

namespace fk = form_keying;

bool checkbox_region(const fk::Region& region) {
  return region.label == fk::Label::kCheckboxSelected ||
         region.label == fk::Label::kCheckboxUnselected;
}

bool checkbox_widget(const fk::Widget& widget) {
  return widget.button && (widget.flags & fk::kPushButtonFlag) == 0;
}

// The distance from `widget` to `line` along the line when the widget
// stands on it; nullopt when it does not, or stands too far away.
std::optional<double> distance_on_line(const fk::Box& widget, const fk::Box& line) {
  const double shared = std::min(widget.b, line.b) - std::max(widget.t, line.t);
  if (shared < 0.5 * std::min(widget.height(), line.height())) return std::nullopt;
  const double gap = std::max({line.l - widget.r, widget.l - line.r, 0.0});
  if (gap > kCheckboxReach * line.height()) return std::nullopt;
  return gap;
}

}  // namespace

std::set<int> take_in_checkboxes(std::span<const fk::Widget> widgets,
                                 std::vector<fk::Region>* regions) {
  // (distance, region, widget)
  std::vector<std::tuple<double, size_t, size_t>> pairs;
  for (size_t r = 0; r < regions->size(); ++r) {
    const fk::Region& region = (*regions)[r];
    if (!checkbox_region(region)) continue;
    for (size_t w = 0; w < widgets.size(); ++w) {
      if (!checkbox_widget(widgets[w])) continue;
      std::optional<double> closest;
      for (const fk::TextCell& line : region.cells) {
        const std::optional<double> distance = distance_on_line(widgets[w].box, line.box);
        if (distance.has_value() && (!closest.has_value() || *distance < *closest)) {
          closest = distance;
        }
      }
      if (closest.has_value()) pairs.emplace_back(*closest, r, w);
    }
  }
  std::ranges::sort(pairs);
  std::set<size_t> taken_regions;
  std::set<size_t> taken_widgets;
  for (const auto& [distance, r, w] : pairs) {
    if (taken_regions.contains(r) || taken_widgets.contains(w)) continue;
    taken_regions.insert(r);
    taken_widgets.insert(w);
    fk::Box& box = (*regions)[r].box;
    const fk::Box& widget = widgets[w].box;
    box.l = std::min(box.l, widget.l);
    box.t = std::min(box.t, widget.t);
    box.r = std::max(box.r, widget.r);
    box.b = std::max(box.b, widget.b);
  }
  std::set<int> took;
  for (const size_t r : taken_regions) took.insert(static_cast<int>(r));
  return took;
}

}  // namespace grparse::pdf_form
