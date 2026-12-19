#include "form_keying/reading_slots.h"

#include <algorithm>
#include <cmath>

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

namespace {

// What placing `text` after k fields costs, for each k: the first k must
// not read after the text, the others must not read before it.
std::vector<int> slot_costs(const Box& text, std::span<const Box> fields) {
  const size_t count = fields.size();
  std::vector<int> order(count);
  int late = 0;
  for (size_t k = 0; k < count; ++k) {
    order[k] = reading_order(text, fields[k]);
    late += order[k] > 0 ? 1 : 0;
  }
  std::vector<int> cost(count + 1);
  int early = 0;
  for (size_t k = 0; k <= count; ++k) {
    cost[k] = early + late;
    if (k < count) {
      early += order[k] < 0 ? 1 : 0;
      late -= order[k] > 0 ? 1 : 0;
    }
  }
  return cost;
}

// The least cost of the texts so far with the last one, of `cost`, placed
// after k fields, from `previous`, the same for the texts before it. With
// `links`, the slot of the text before on that path, the latest among
// equals.
std::vector<int> advance(const std::vector<int>& previous, const std::vector<int>& cost,
                         std::vector<int>* links) {
  const size_t count = cost.size();
  int best = previous[0];
  int arg = 0;
  std::vector<int> total(count);
  if (links != nullptr) links->resize(count);
  for (size_t k = 0; k < count; ++k) {
    if (previous[k] <= best) {
      best = previous[k];
      arg = static_cast<int>(k);
    }
    total[k] = cost[k] + best;
    if (links != nullptr) (*links)[k] = arg;
  }
  return total;
}

}  // namespace

std::vector<int> text_slots(std::span<const Box> texts, std::span<const Box> fields) {
  if (texts.empty()) return {};
  const size_t count = fields.size();
  // The links of every text would take texts x fields of memory; the rows
  // are kept only at the start of every stretch of `stretch` texts, and a
  // stretch's links are worked out again on the way back.
  const auto stretch = static_cast<size_t>(std::ceil(std::sqrt(static_cast<double>(texts.size()))));
  // starts[s]: the row after text s * stretch - 1, for s >= 1.
  std::vector<std::vector<int>> starts(1);
  std::vector<int> row = slot_costs(texts[0], fields);
  for (size_t i = 1; i < texts.size(); ++i) {
    if (i % stretch == 0) starts.push_back(row);
    row = advance(row, slot_costs(texts[i], fields), nullptr);
  }
  // The cheapest end, the latest among equals.
  int slot = 0;
  for (size_t k = 0; k <= count; ++k) {
    if (row[k] <= row[static_cast<size_t>(slot)]) slot = static_cast<int>(k);
  }
  std::vector<int> slots(texts.size());
  slots.back() = slot;
  std::vector<std::vector<int>> links;
  for (size_t s = starts.size(); s-- > 0;) {
    const size_t first = s * stretch;
    const size_t end = std::min(first + stretch, texts.size());
    links.assign(end - first, {});
    std::vector<int> again = s == 0 ? slot_costs(texts[0], fields) : starts[s];
    for (size_t i = std::max<size_t>(first, 1); i < end; ++i) {
      again = advance(again, slot_costs(texts[i], fields), &links[i - first]);
    }
    for (size_t i = end; i-- > std::max<size_t>(first, 1);) {
      slots[i - 1] = links[i - first][static_cast<size_t>(slots[i])];
    }
  }
  return slots;
}

}  // namespace grparse::form_keying
