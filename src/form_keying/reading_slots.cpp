#include "form_keying/reading_slots.h"

#include <algorithm>

#include "form_keying/geometry.h"

namespace grparse::form_keying {

int reading_order(const Box& a, const Box& b) {
  double first = 0.0;
  double second = 0.0;
  if (y_overlap(a, b) >= 0.5 * std::min(a.height(), b.height())) {
    first = a.l + a.r;
    second = b.l + b.r;
  } else if (x_overlap(a, b) > 0) {
    first = a.t + a.b;
    second = b.t + b.b;
  } else {
    return 0;
  }
  return first < second ? -1 : first > second ? 1 : 0;
}

std::vector<int> text_slots(std::span<const Box> texts, std::span<const Box> fields) {
  const size_t count = fields.size();
  // previous[k]: the least cost of the texts so far with the last one placed
  // after k fields. back[i][k]: the slot of text i - 1 on that path.
  std::vector<int> previous;
  std::vector<std::vector<int>> back;
  for (const Box& text : texts) {
    std::vector<int> order(count);
    int late = 0;
    for (size_t k = 0; k < count; ++k) {
      order[k] = reading_order(text, fields[k]);
      late += order[k] > 0 ? 1 : 0;
    }
    // Placed after k fields: the first k must not read after the text, the
    // others must not read before it.
    std::vector<int> cost(count + 1);
    int early = 0;
    for (size_t k = 0; k <= count; ++k) {
      cost[k] = early + late;
      if (k < count) {
        early += order[k] < 0 ? 1 : 0;
        late -= order[k] > 0 ? 1 : 0;
      }
    }
    if (previous.empty()) {
      std::vector<int> identity(count + 1);
      for (size_t k = 0; k <= count; ++k) identity[k] = static_cast<int>(k);
      back.push_back(std::move(identity));
      previous = std::move(cost);
      continue;
    }
    int best = previous[0];
    int arg = 0;
    std::vector<int> total(count + 1);
    std::vector<int> links(count + 1);
    for (size_t k = 0; k <= count; ++k) {
      if (previous[k] <= best) {
        best = previous[k];
        arg = static_cast<int>(k);
      }
      total[k] = cost[k] + best;
      links[k] = arg;
    }
    back.push_back(std::move(links));
    previous = std::move(total);
  }
  if (previous.empty()) return {};
  // The cheapest end, the latest among equals.
  int slot = 0;
  for (size_t k = 0; k <= count; ++k) {
    if (previous[k] <= previous[static_cast<size_t>(slot)]) slot = static_cast<int>(k);
  }
  std::vector<int> slots{slot};
  for (size_t i = back.size(); i-- > 1;) {
    slots.push_back(back[i][static_cast<size_t>(slots.back())]);
  }
  std::ranges::reverse(slots);
  return slots;
}

}  // namespace grparse::form_keying
