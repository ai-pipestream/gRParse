// Compares the four form-keying indexes introduced in #561 against plain
// scans written directly in this test, on seeded random pages and edge cases:
//   - PrintedCells::Lanes and PrintedCells::around
//   - RightmostReach inside rules_of
//   - PageWords::lettered_inside
//   - text_slots

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "form_keying/geometry.h"
#include "form_keying/printed_cells.h"
#include "form_keying/reading_slots.h"
#include "form_keying/rules.h"
#include "form_keying/text.h"
#include "form_keying/types.h"
#include "form_keying_lines.h"
#include "pdf_form_items.h"
#include "support/check.h"
#include "support/form_page.h"

namespace {

namespace fk = grparse::form_keying;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;
using grparse::pdf_form::PageSpace;
using grparse::pdf_form::PageWords;
using grparse_test::FormPage;
using grparse_test::require;
using grparse_test::require_equal;

constexpr double kMinLength = 5.0;
constexpr double kMerge = 1.0;
constexpr double kEdge = 2.0;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();

bool exact_double(double a, double b) {
  return (std::isnan(a) && std::isnan(b)) || a == b;
}

bool same_box(const fk::Box& a, const fk::Box& b) {
  return exact_double(a.l, b.l) && exact_double(a.t, b.t) && exact_double(a.r, b.r) &&
         exact_double(a.b, b.b);
}

bool same_printed_cell(const std::optional<fk::PrintedCell>& a,
                       const std::optional<fk::PrintedCell>& b) {
  if (a.has_value() != b.has_value()) return false;
  if (!a.has_value()) return true;
  return a->closed == b->closed && a->divided == b->divided && same_box(a->box, b->box);
}

std::string show_box(const fk::Box& box) {
  return std::format("[{}, {}, {}, {}]", box.l, box.t, box.r, box.b);
}

std::string show_cell(const std::optional<fk::PrintedCell>& cell) {
  if (!cell.has_value()) return "nullopt";
  return std::format("{{{}, closed={}, divided={}}}", show_box(cell->box), cell->closed,
                     cell->divided);
}

// Plain full-page scan for PrintedCells::around without Lanes.
std::optional<fk::PrintedCell> plain_printed_cell_around(std::span<const fk::Box> rule_boxes,
                                                         const fk::Box& key_text,
                                                         const fk::Box& value) {
  std::vector<fk::Rule> across;
  std::vector<fk::Rule> upright;
  for (const fk::Rule& rule : fk::separate_rules(rule_boxes)) {
    (rule.horizontal ? across : upright).push_back(rule);
  }
  std::ranges::stable_sort(across, {}, &fk::Rule::at);
  std::ranges::stable_sort(upright, {}, &fk::Rule::at);

  const bool key_first = key_text.t + key_text.b < value.t + value.b;
  const fk::Box& upper = key_first ? key_text : value;
  const fk::Box& lower = key_first ? value : key_text;
  const double upper_middle = (upper.t + upper.b) / 2;
  const double lower_middle = (lower.t + lower.b) / 2;

  const auto over = [&](const fk::Rule& rule) {
    return fk::span_overlap(rule.start, rule.end, value.l, value.r) >= 0.5 * value.width();
  };
  const auto first_under = std::ranges::upper_bound(across, upper_middle, {}, &fk::Rule::at);
  const fk::Rule* above = nullptr;
  for (auto it = first_under; it != across.begin() && above == nullptr;) {
    --it;
    if (over(*it)) above = &*it;
  }
  const fk::Rule* below = nullptr;
  std::vector<const fk::Rule*> between;
  for (auto it = first_under; it != across.end() && below == nullptr; ++it) {
    if (!over(*it)) continue;
    if (it->at >= lower_middle) {
      below = &*it;
    } else {
      between.push_back(&*it);
    }
  }
  if (above == nullptr || below == nullptr) return std::nullopt;

  const auto passes = [&](const fk::Rule& rule) {
    return rule.start <= upper_middle && rule.end >= lower_middle;
  };
  const fk::Rule* left = nullptr;
  for (auto it = std::ranges::upper_bound(upright, value.l + kEdge, {}, &fk::Rule::at);
       it != upright.begin() && left == nullptr;) {
    --it;
    if (passes(*it)) left = &*it;
  }
  const fk::Rule* right = nullptr;
  for (auto it = std::ranges::lower_bound(upright, value.r - kEdge, {}, &fk::Rule::at);
       it != upright.end() && right == nullptr; ++it) {
    if (it->at > value.l + kEdge && passes(*it)) right = &*it;
  }

  const fk::Box cell{left != nullptr ? left->at : std::max(above->start, below->start), above->at,
                     right != nullptr ? right->at : std::min(above->end, below->end), below->at};
  if (fk::x_overlap(key_text, cell) < 0.5 * key_text.width()) return std::nullopt;
  const bool closed = left != nullptr && right != nullptr;
  if (!between.empty()) {
    const double first = between.front()->at;
    const bool one = std::ranges::all_of(
        between, [&](const fk::Rule* rule) { return rule->at - first <= fk::kThin; });
    const bool inside = std::ranges::all_of(between, [&](const fk::Rule* rule) {
      return rule->start >= cell.l - kEdge && rule->end <= cell.r + kEdge;
    });
    const bool across_all = std::ranges::any_of(between, [&](const fk::Rule* rule) {
      return rule->start <= cell.l + kEdge && rule->end >= cell.r - kEdge;
    });
    if (!closed || !one || !inside || !across_all) return std::nullopt;
  }
  return fk::PrintedCell{cell, closed, !between.empty()};
}

// Plain reverse scan for rules_of without RightmostReach.
std::vector<fk::Rule> plain_rules_of(std::span<const fk::Box> boxes) {
  std::vector<std::tuple<bool, double, double, double>> pieces;
  for (const fk::Box& box : boxes) {
    if (box.height() <= fk::kThin && box.width() >= kMinLength) {
      const double at = (box.t + box.b) / 2;
      if (!std::isnan(at)) pieces.emplace_back(true, at, box.l, box.r);
    } else if (box.width() <= fk::kThin && box.height() >= kMinLength) {
      const double at = (box.l + box.r) / 2;
      if (!std::isnan(at)) pieces.emplace_back(false, at, box.t, box.b);
    }
  }
  std::sort(pieces.begin(), pieces.end());
  std::vector<fk::Rule> merged;
  for (const auto& [horizontal, at, start, end] : pieces) {
    fk::Rule* last = nullptr;
    for (auto rule = merged.rbegin(); rule != merged.rend(); ++rule) {
      if (rule->horizontal != horizontal || at - rule->at > kMerge) break;
      if (start <= rule->end + fk::kThin) {
        last = &*rule;
        break;
      }
    }
    if (last == nullptr) {
      merged.push_back({horizontal, at, start, end});
    } else {
      last->start = std::min(last->start, start);
      last->end = std::max(last->end, end);
    }
  }
  return merged;
}

// Plain page-order scan for PageWords::lettered_inside without BoxGrid.
std::vector<fk::Box> plain_lettered_inside(const std::vector<pdfv1::TextCell>& cells,
                                           const PageSpace& space, const fk::Box& query,
                                           std::string_view value) {
  const auto placed = [&space](const pdfv1::BoundingBox& box) {
    const auto [left, top, right, bottom] = space.frame.place(box);
    return fk::Box{left, top, right, bottom};
  };
  const auto usable = [](const fk::Box& box) {
    return std::isfinite(box.l + box.t + box.r + box.b) && box.area() > 0;
  };
  const auto measured = [](const pdfv1::TextCell& cell) {
    pdfv1::BoundingBox box = cell.bbox();
    if (!grparse::pdf_form::has_font_measures(cell)) return box;
    const double share = cell.cap_height() / cell.ascent();
    const bool up = box.y1() >= box.y0();
    const double top = cell.baseline() + cell.cap_height();
    const double bottom = cell.baseline() + share * cell.descent();
    box.set_y0(up ? bottom : top);
    box.set_y1(up ? top : bottom);
    return box;
  };
  std::vector<fk::Box> found;
  for (const pdfv1::TextCell& cell : cells) {
    const std::string_view text = fk::strip(cell.text());
    if (text.empty()) continue;
    const fk::Box own = placed(cell.bbox());
    if (!usable(own)) continue;
    fk::Box box = placed(measured(cell));
    if (!usable(box)) box = own;
    if (!fk::lettered(text) || value.find(text) != std::string_view::npos) continue;
    if (fk::intersection_area(box, query) >= 0.5 * box.area()) found.push_back(box);
  }
  return found;
}

// Plain full-table back-pointer DP for text_slots without sqrt checkpoints.
std::vector<int> plain_text_slots(std::span<const fk::Box> texts, std::span<const fk::Box> fields) {
  if (texts.empty()) return {};
  const size_t count = fields.size();
  std::vector<int> previous;
  std::vector<std::vector<int>> back;
  for (const fk::Box& text : texts) {
    std::vector<int> order(count);
    int late = 0;
    for (size_t k = 0; k < count; ++k) {
      order[k] = fk::reading_order(text, fields[k]);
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
    if (previous.empty()) {
      back.emplace_back(count + 1, 0);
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
  int slot = 0;
  for (size_t k = 0; k <= count; ++k) {
    if (previous[k] <= previous[static_cast<size_t>(slot)]) slot = static_cast<int>(k);
  }
  std::vector<int> slots(texts.size());
  slots.back() = slot;
  for (size_t i = texts.size(); i-- > 1;) {
    slots[i - 1] = back[i][static_cast<size_t>(slots[i])];
  }
  return slots;
}

void check_lanes_recall(std::span<const fk::Rule> rules, const fk::PrintedCells::Lanes& lanes,
                        double point, const std::string& what) {
  const std::span<const int> got = lanes.at(point);
  for (size_t i = 1; i < got.size(); ++i) {
    require(got[i - 1] < got[i], what + ": lane indices must stay strictly ascending");
  }
  for (size_t i = 0; i < rules.size(); ++i) {
    const fk::Rule& rule = rules[i];
    const bool matches =
        !std::isfinite(point) ||
        (!std::isnan(rule.start) && !std::isnan(rule.end) && rule.start <= point &&
         point <= rule.end);
    if (matches) {
      require(std::ranges::binary_search(got, static_cast<int>(i)),
              std::format("{}: point {} missed rule {} [{}, {}]", what, point, i, rule.start,
                          rule.end));
    }
  }
}

void verify_printed_cells_lanes_on_random_and_edge_rules() {
  std::mt19937 rng(41);
  std::uniform_real_distribution<double> coord(0.0, 600.0);
  std::uniform_real_distribution<double> length(0.0, 80.0);
  // 200 random rule sets including multi-lane long rules that test halving.
  for (int trial = 0; trial < 200; ++trial) {
    const size_t count = trial == 0 ? 0 : trial % 4 == 0 ? 500 : static_cast<size_t>(rng() % 180);
    std::vector<fk::Rule> rules;
    rules.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      const double a = coord(rng);
      const double len = i % 19 == 0 ? 550.0 : i % 13 == 0 ? 0.0 : length(rng);
      // Include a few inverted spans to make sure Lanes ignores them safely.
      rules.push_back(i % 29 == 0 ? fk::Rule{true, 0.0, a + 10.0, a}
                                  : fk::Rule{true, 0.0, a, a + len});
    }
    const fk::PrintedCells::Lanes lanes(rules);
    for (int q = 0; q < 25; ++q) {
      check_lanes_recall(rules, lanes, coord(rng) - 20.0, std::format("random {}", trial));
    }
    for (const fk::Rule& rule : rules) {
      check_lanes_recall(rules, lanes, rule.start, std::format("start {}", trial));
      check_lanes_recall(rules, lanes, rule.end, std::format("end {}", trial));
    }
    check_lanes_recall(rules, lanes, kNaN, std::format("nan {}", trial));
    check_lanes_recall(rules, lanes, -kInf, std::format("-inf {}", trial));
    check_lanes_recall(rules, lanes, kInf, std::format("+inf {}", trial));
  }

  // Uniform-grid lane borders (sqrt(100) = 10 lanes of width 50 on [0, 500])
  // plus NaN and infinite rule spans.
  std::vector<fk::Rule> lattice{{true, 0.0, 0.0, 50.0}, {true, 0.0, 450.0, 500.0}};
  for (int i = 0; i < 98; ++i) {
    const double s = static_cast<double>((i * 5) % 450);
    lattice.push_back({true, 0.0, s, s + 25.0});
  }
  const fk::PrintedCells::Lanes lattice_lanes(lattice);
  for (int border = -1; border <= 11; ++border) {
    const double at = static_cast<double>(border) * 50.0;
    check_lanes_recall(lattice, lattice_lanes, at, "lattice exact border");
    check_lanes_recall(lattice, lattice_lanes, std::nextafter(at, -kInf), "lattice below border");
    check_lanes_recall(lattice, lattice_lanes, std::nextafter(at, kInf), "lattice above border");
  }

  const std::vector<fk::Rule> extreme{
      {true, 0.0, -kInf, 20.0},    {true, 0.0, 80.0, kInf},
      {true, 0.0, -kInf, kInf},    {true, 0.0, kInf, kInf},
      {true, 0.0, -kInf, -kInf},   {true, 0.0, kNaN, 10.0},
      {true, 0.0, 10.0, kNaN},     {true, 0.0, 30.0, 60.0},
  };
  const fk::PrintedCells::Lanes extreme_lanes(extreme);
  for (double pt : {-100.0, 0.0, 20.0, 50.0, 80.0, 200.0, -kInf, kInf, kNaN}) {
    check_lanes_recall(extreme, extreme_lanes, pt, "extreme rule spans");
  }
}

void verify_printed_cells_around_matches_plain_scan() {
  std::mt19937 rng(73);
  std::uniform_real_distribution<double> coord(0.0, 600.0);
  std::uniform_real_distribution<double> span(8.0, 220.0);

  for (int page = 0; page < 150; ++page) {
    std::vector<fk::Box> rules;
    const int rule_count = page == 0 ? 0 : static_cast<int>(rng() % 140);
    for (int i = 0; i < rule_count; ++i) {
      const double x = coord(rng);
      const double y = coord(rng);
      const double len = i % 17 == 0 ? 520.0 : span(rng);
      if (i % 2 == 0) {
        rules.push_back({x, y, x + len, y + 1.0});
      } else {
        rules.push_back({x, y, x + 1.0, y + len});
      }
    }
    const fk::PrintedCells indexed(rules);
    for (int q = 0; q < 40; ++q) {
      const double vl = coord(rng);
      const double vt = coord(rng);
      const double vw = q % 13 == 0 ? 0.0 : 12.0 + static_cast<double>(q % 5) * 20.0;
      const double vh = q % 11 == 0 ? 0.0 : 12.0;
      const fk::Box value{vl, vt, vl + vw, vt + vh};
      const double kl = vl + static_cast<double>(static_cast<int>(rng() % 41) - 20);
      const double kt = vt + static_cast<double>(static_cast<int>(rng() % 81) - 40);
      const fk::Box key_text{kl, kt, kl + 30.0, kt + (q % 7 == 0 ? 0.0 : 10.0)};
      const auto got = indexed.around(key_text, value);
      const auto want = plain_printed_cell_around(rules, key_text, value);
      require(same_printed_cell(got, want),
              std::format("printed_cells around mismatch on page {} q {}: got {} want {}", page, q,
                          show_cell(got), show_cell(want)));
    }
  }

  // Edge cases: closed cell, divided cell, touching rules, inverted and non-finite boxes.
  const std::vector<fk::Box> edge_rules{
      {100, 100, 300, 101}, {100, 130, 300, 131}, {100, 160, 300, 161},
      {100, 100, 101, 161}, {300, 100, 301, 161}, {0, 0, kInf, 1},
      {-kInf, 200, 50, 201}, {kNaN, 10, 20, 11},  {10, 10, 10, 30},
  };
  const fk::PrintedCells edge_cells(edge_rules);
  const std::vector<std::pair<fk::Box, fk::Box>> queries{
      {{110, 108, 220, 122}, {110, 138, 250, 152}},
      {{110, 108, 220, 122}, {150, 138, 150, 152}},
      {{220, 108, 110, 122}, {250, 138, 110, 152}},
      {{kNaN, 108, 220, 122}, {110, 138, 250, 152}},
      {{110, 108, 220, 122}, {kNaN, 138, 250, 152}},
      {{110, -kInf, 220, 122}, {110, 138, 250, kInf}},
  };
  for (size_t i = 0; i < queries.size(); ++i) {
    const auto got = edge_cells.around(queries[i].first, queries[i].second);
    const auto want = plain_printed_cell_around(edge_rules, queries[i].first, queries[i].second);
    require(same_printed_cell(got, want),
            std::format("printed_cells edge query {}: got {} want {}", i, show_cell(got),
                        show_cell(want)));
  }
}

void verify_rules_of_matches_plain_reverse_scan() {
  std::mt19937 rng(109);
  std::uniform_real_distribution<double> band(0.0, 25.0);
  std::uniform_real_distribution<double> along(0.0, 500.0);
  std::uniform_real_distribution<double> len(3.0, 90.0);

  // Sweep piece counts across power-of-two segment tree boundaries.
  const std::vector<size_t> counts{0,  1,  2,  3,  4,  7,  8,  9,  15,
                                   16, 17, 31, 32, 33, 63, 64, 65, 250};
  for (int round = 0; round < 20; ++round) {
    for (const size_t count : counts) {
      std::vector<fk::Box> boxes;
      boxes.reserve(count);
      for (size_t i = 0; i < count; ++i) {
        const double at = static_cast<double>(static_cast<int>(band(rng)) / 2) * 0.5;
        const double start = along(rng);
        const double piece_len = i % 11 == 0 ? 300.0 : len(rng);
        const double thick = i % 9 == 0 ? fk::kThin : 1.0;
        if (i % 3 == 0) {
          boxes.push_back({at, start, at + thick, start + piece_len});
        } else {
          boxes.push_back({start, at, start + piece_len, at + thick});
        }
      }
      const std::vector<fk::Rule> got = fk::rules_of(boxes);
      const std::vector<fk::Rule> want = plain_rules_of(boxes);
      require_equal(got.size(), want.size(),
                    std::format("rules_of size mismatch round={} count={}", round, count));
      for (size_t i = 0; i < got.size(); ++i) {
        require(got[i].horizontal == want[i].horizontal && exact_double(got[i].at, want[i].at) &&
                    exact_double(got[i].start, want[i].start) &&
                    exact_double(got[i].end, want[i].end),
                std::format("rules_of mismatch round={} count={} rule={}", round, count, i));
      }
    }
  }

  // Edge cases: long earlier rule buried under shorter rules at exact kMerge
  // (1.0) and kThin (3.5) boundaries, zero-thickness, touching, inverted, NaN, Inf.
  const std::vector<fk::Box> tricky{
      {0, 10, 400, 10},       {50, 10.5, 80, 11.5},     {403.5, 11.0, 450, 12.0},
      {453.6, 11.0, 470, 12}, {10, 20, 10, 25},         {0, 30, 5, 33.5},
      {30, 40, 10, 41},       {kNaN, 50, 20, 51},       {-kInf, 60, 10, 61},
      {12, 60, kInf, 61},     {kInf, 70, -kInf, 80},    {20, 90, 25, 93.6},
  };
  const std::vector<fk::Rule> got = fk::rules_of(tricky);
  const std::vector<fk::Rule> want = plain_rules_of(tricky);
  require_equal(got.size(), want.size(), "rules_of tricky count");
  for (size_t i = 0; i < got.size(); ++i) {
    require(got[i].horizontal == want[i].horizontal && exact_double(got[i].at, want[i].at) &&
                exact_double(got[i].start, want[i].start) &&
                exact_double(got[i].end, want[i].end),
            std::format("rules_of tricky mismatch at {}", i));
  }
}

void verify_lettered_inside_matches_plain_scan() {
  std::mt19937 rng(211);
  std::uniform_real_distribution<double> coord(0.0, 500.0);
  std::uniform_real_distribution<double> size(4.0, 36.0);
  const std::vector<std::string> lexicon{
      "Name", "Date", "MM", "DD", "YYYY", "Amount", "1234", "---", "Yes", "No", "Tax",
  };

  for (int trial = 0; trial < 80; ++trial) {
    FormPage page;
    // Pin opposite corners on [0, 500] so lattice query coordinates align cleanly.
    page.cell("AnchorA", {0.0, 0.0, 10.0, 8.0});
    page.cell("AnchorB", {490.0, 492.0, 500.0, 500.0});
    const int word_count = 10 + static_cast<int>(rng() % 180);
    for (int i = 0; i < word_count; ++i) {
      const double l = coord(rng);
      const double t = coord(rng);
      const double w = i % 37 == 0 ? 480.0 : i % 23 == 0 ? 0.0 : size(rng);
      const double h = i % 31 == 0 ? 0.0 : 8.0 + static_cast<double>(i % 5);
      page.cell(lexicon[static_cast<size_t>(rng() % lexicon.size())], {l, t, l + w, t + h});
      if (i % 4 == 0) {
        pdfv1::TextCell& cell = page.widgets.text_cells.back();
        const double y_bot = FormPage::kHeight - (t + h);
        const double y_top = FormPage::kHeight - t;
        cell.set_baseline(y_bot + 1.5);
        cell.set_ascent(y_top - (y_bot + 1.5));
        cell.set_descent(-1.5);
        cell.set_cap_height((y_top - (y_bot + 1.5)) * 0.8);
      }
    }
    if (trial == 0) {
      // Exact cell border, empty whitespace, and non-finite boxes.
      page.cell("   ", {10, 10, 20, 20});
      page.cell("InfWord", {10, 10, kInf, 20});
      page.cell("NanWord", {kNaN, 10, 20, 20});
      page.cell("TouchLeft", {100.0, 100.0, 140.0, 110.0});
      page.cell("ExactHalf", {120.0, 120.0, 140.0, 130.0});
    }
    const PageSpace space =
        grparse::pdf_form::page_space(page.document, page.widgets.page_number,
                                      page.widgets.page_info);
    const PageWords words(page.widgets.text_cells, space);

    for (int q = 0; q < 30; ++q) {
      const double l = q < 5 ? static_cast<double>(q) * 100.0 : coord(rng) - 20.0;
      const double t = q < 5 ? static_cast<double>(q) * 100.0 : coord(rng) - 20.0;
      const double w = q == 5 ? 0.0 : 20.0 + size(rng) * 3.0;
      const double h = q == 6 ? 0.0 : 12.0 + size(rng);
      const fk::Box query =
          q == 7 ? fk::Box{kNaN, 0.0, 100.0, 100.0}
          : q == 8 ? fk::Box{-kInf, -kInf, kInf, kInf}
                   : fk::Box{l, t, l + w, t + h};
      const std::string_view value = q % 3 == 0 ? "Name MM" : q % 5 == 0 ? "" : "Yes";
      const std::vector<fk::Box> got = words.lettered_inside(query, value);
      const std::vector<fk::Box> want =
          plain_lettered_inside(page.widgets.text_cells, space, query, value);
      require_equal(got.size(), want.size(),
                    std::format("lettered_inside count mismatch trial={} q={}", trial, q));
      for (size_t i = 0; i < got.size(); ++i) {
        require(same_box(got[i], want[i]),
                std::format("lettered_inside box mismatch trial={} q={} i={}: got {} want {}",
                            trial, q, i, show_box(got[i]), show_box(want[i])));
      }
    }
  }
}

void verify_text_slots_matches_plain_dp() {
  std::mt19937 rng(317);
  std::uniform_real_distribution<double> coord(0.0, 500.0);
  std::uniform_real_distribution<double> width(8.0, 140.0);
  std::uniform_real_distribution<double> height(6.0, 20.0);
  const auto random_box = [&](bool edge) -> fk::Box {
    const double l = coord(rng);
    const double t = coord(rng);
    if (edge && rng() % 5 == 0) return {l, t, l, t};  // point
    return {l, t, l + (rng() % 4 == 0 ? 0.0 : width(rng)), t + height(rng)};
  };

  // Sweep every text count around sqrt(n) stretch boundaries (1..40, 64, 100).
  std::vector<size_t> text_counts;
  for (size_t n = 0; n <= 40; ++n) text_counts.push_back(n);
  text_counts.push_back(64);
  text_counts.push_back(100);

  for (const size_t n : text_counts) {
    for (int round = 0; round < 6; ++round) {
      const size_t m = round == 0 ? 0 : (1 + (rng() % 30));
      std::vector<fk::Box> texts;
      std::vector<fk::Box> fields;
      texts.reserve(n);
      fields.reserve(m);
      for (size_t i = 0; i < n; ++i) {
        // Alternate stacked ties and general random positions.
        if (round == 1 && i > 0 && i % 3 == 0) {
          texts.push_back(texts.back());
        } else {
          texts.push_back(random_box(round == 2));
        }
      }
      for (size_t k = 0; k < m; ++k) fields.push_back(random_box(round == 2));

      const std::vector<int> got = fk::text_slots(texts, fields);
      const std::vector<int> want = plain_text_slots(texts, fields);
      require(got == want, std::format("text_slots mismatch n={} m={} round={}", n, m, round));
    }
  }

  // Edge cases: touching boxes, ties across unaligned columns, NaN and Inf boxes.
  const std::vector<fk::Box> edge_texts{
      {10, 10, 50, 20}, {50, 10, 90, 20}, {300, 300, 340, 310}, {kNaN, 0, 10, 10},
      {-kInf, 40, 20, 50},
  };
  const std::vector<fk::Box> edge_fields{
      {10, 20, 50, 30}, {50, 20, 50, 20}, {200, 150, 250, 165}, {10, kInf, 50, kInf},
  };
  require(fk::text_slots(edge_texts, edge_fields) == plain_text_slots(edge_texts, edge_fields),
          "text_slots edge cases match plain DP");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-indexes-test", "all four form-keying indexes agree with plain scans",
      {verify_printed_cells_lanes_on_random_and_edge_rules,
       verify_printed_cells_around_matches_plain_scan, verify_rules_of_matches_plain_reverse_scan,
       verify_lettered_inside_matches_plain_scan, verify_text_slots_matches_plain_dp});
}
