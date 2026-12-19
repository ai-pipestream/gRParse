// The grid that finds a page's boxes near a box (form_box_grid.h): every
// box that shares area with the query or touches it is offered, whatever
// its size or place, so a lookup through it finds what a scan of every box
// would.

#include <algorithm>
#include <cmath>
#include <random>
#include <string>
#include <vector>

#include "form_box_grid.h"
#include "support/check.h"

namespace {

namespace fk = grparse::form_keying;
using grparse::pdf_form::BoxGrid;
using grparse_test::require;

bool meets(const fk::Box& a, const fk::Box& b) {
  return std::max(a.l, b.l) <= std::min(a.r, b.r) && std::max(a.t, b.t) <= std::min(a.b, b.b);
}

// Every box that meets the query is among those offered, and they come
// ascending, each once.
void require_found(const std::vector<fk::Box>& boxes, const BoxGrid& grid, const fk::Box& query,
                   const std::string& what) {
  const std::vector<int> near = grid.near(query);
  for (size_t i = 1; i < near.size(); ++i) require(near[i - 1] < near[i], what + ": ascending");
  for (size_t i = 0; i < boxes.size(); ++i) {
    if (meets(boxes[i], query)) {
      require(std::ranges::binary_search(near, static_cast<int>(i)),
              what + ": box " + std::to_string(i) + " offered");
    }
  }
}

void verify_every_box_that_meets_the_query_is_offered() {
  std::mt19937 random(11);
  std::uniform_real_distribution<double> at(0.0, 600.0);
  std::uniform_real_distribution<double> size(0.0, 30.0);
  for (int page = 0; page < 200; ++page) {
    std::vector<fk::Box> boxes;
    const int count = static_cast<int>(random() % 400);
    for (int i = 0; i < count; ++i) {
      const double l = at(random);
      const double t = at(random);
      // Some long and some page-wide, among many small.
      const double w = i % 37 == 0 ? 600.0 : i % 11 == 0 ? 200.0 : size(random);
      boxes.push_back({l, t, l + w, t + size(random) / 3});
    }
    const BoxGrid grid(boxes);
    for (int q = 0; q < 50; ++q) {
      const double l = at(random) - 50.0;
      const double t = at(random) - 50.0;
      require_found(boxes, grid, {l, t, l + size(random), t + size(random)},
                    "page " + std::to_string(page));
    }
    // A query that touches a box at one edge, and one past every box.
    if (!boxes.empty()) {
      const fk::Box& first = boxes.front();
      require_found(boxes, grid, {first.r, first.t, first.r + 5.0, first.b}, "touching");
    }
    require_found(boxes, grid, {-1000.0, -1000.0, 2000.0, 2000.0}, "the whole page and past it");
  }
}

void verify_unusual_boxes() {
  // A box drawn right to left, one with no area, and one with no number in
  // it: the first two are found, the last is in no cell and offered only
  // to a query without a number.
  const std::vector<fk::Box> boxes{{50, 50, 10, 10}, {100, 100, 100, 100}, {NAN, 0, 1, 1}};
  const BoxGrid grid(boxes);
  require(std::ranges::binary_search(grid.near({20, 20, 30, 30}), 0), "the box drawn backwards");
  require(std::ranges::binary_search(grid.near({99, 99, 101, 101}), 1), "the point");
  require(!std::ranges::binary_search(grid.near({0, 0, 1, 1}), 2), "no cell holds no number");
  require(grid.near({NAN, 0, 1, 1}) == std::vector<int>{0, 1}, "a query without a number");
  require(BoxGrid(std::vector<fk::Box>{}).near({0, 0, 1, 1}).empty(), "an empty grid");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-box-grid-test", "the grid finds every box near a box",
      {verify_every_box_that_meets_the_query_is_offered, verify_unusual_boxes});
}
