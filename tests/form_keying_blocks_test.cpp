// The layout block rules against their reference, page by page.
//
// Each fixture under tests/form_keying/block_fixtures holds page inputs (a
// layout detector's answers and the page's text lines) and the regions the
// reference implementation settles them into
// (tests/form_keying/reference/build_blocks_fixture.py). page_blocks() must
// give the same regions: the same ids in the same order, labels, holders,
// lines, and every box bit for bit.
//
//   form-keying-blocks-test [fixture.json | fixture.json.gz ...]
//
// With no arguments it reads every *.json.gz in
// GRPARSE_FORM_KEYING_BLOCK_FIXTURES.

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <print>
#include <string>
#include <vector>

#include "../src/form_keying/blocks.h"
#include "form_keying/fixture.h"
#include "support/check.h"

namespace {

namespace fk = grparse::form_keying;
using form_keying_fixture::at;
using form_keying_fixture::integer;
using form_keying_fixture::is_null;
using form_keying_fixture::Json;
using form_keying_fixture::number;

bool same_box(const fk::Box& box, const Json& want) {
  return box == form_keying_fixture::box(want);
}

// What differs between the regions made and the regions recorded; empty
// when nothing does.
std::string difference(const std::vector<fk::Region>& got, const Json& want) {
  const auto& expected = at(want, "regions").elements;
  if (got.size() != expected.size()) {
    return std::format("{} regions, the reference has {}", got.size(), expected.size());
  }
  for (size_t at_region = 0; at_region < got.size(); ++at_region) {
    const fk::Region& region = got[at_region];
    const Json& recorded = expected[at_region];
    const std::string what = std::format("region {} (id {})", at_region, region.id);
    if (region.id != integer(at(recorded, "id"))) {
      return std::format("{}: the reference has id {}", what, integer(at(recorded, "id")));
    }
    if (region.label != form_keying_fixture::label(at(recorded, "label").string)) {
      return std::format("{}: label is not {}", what, at(recorded, "label").string);
    }
    if (!same_box(region.box, at(recorded, "box"))) {
      return std::format("{}: box [{}, {}, {}, {}] differs", what, region.box.l, region.box.t,
                         region.box.r, region.box.b);
    }
    const Json& parent = at(recorded, "parent");
    if (region.parent != (is_null(parent) ? std::nullopt : std::optional<int>(integer(parent)))) {
      return std::format("{}: held by {}", what, region.parent.value_or(-1));
    }
    const auto& cells = at(recorded, "cells").elements;
    if (region.cells.size() != cells.size()) {
      return std::format("{}: {} lines, the reference has {}", what, region.cells.size(),
                         cells.size());
    }
    for (size_t at_cell = 0; at_cell < cells.size(); ++at_cell) {
      const fk::TextCell& cell = region.cells[at_cell];
      if (cell.index != integer(at(cells[at_cell], "index")) ||
          cell.text != at(cells[at_cell], "text").string ||
          !same_box(cell.box, at(cells[at_cell], "box"))) {
        return std::format("{}: line {} is not the reference's", what, at_cell);
      }
    }
  }
  return {};
}

struct Totals {
  size_t pages = 0;
  size_t regions = 0;
  size_t held = 0;
  size_t failed = 0;
};

void run_fixture(const std::string& path, Totals* totals) {
  const Json fixture = form_keying_fixture::load(path);
  for (const Json& one : at(fixture, "cases").elements) {
    const Json& input = at(one, "input");
    std::vector<fk::Detection> detections;
    for (const Json& d : at(input, "detections").elements) {
      detections.push_back({form_keying_fixture::label(at(d, "label").string),
                            number(at(d, "confidence")), form_keying_fixture::box(at(d, "box"))});
    }
    std::vector<fk::TextCell> cells;
    for (const Json& c : at(input, "cells").elements) {
      cells.push_back({integer(at(c, "index")), at(c, "text").string,
                       form_keying_fixture::box(at(c, "box"))});
    }
    const auto& page = at(input, "page").elements;
    const std::vector<fk::Region> got =
        fk::page_blocks(detections, cells, number(page.at(0)), number(page.at(1)));
    ++totals->pages;
    totals->regions += got.size();
    for (const fk::Region& region : got) totals->held += region.parent.has_value() ? 1 : 0;
    const std::string differs = difference(got, at(one, "expected"));
    if (differs.empty()) continue;
    ++totals->failed;
    if (totals->failed <= 8) {
      std::println(stderr, "{} ({}): {}", at(input, "name").string, path, differs);
    }
  }
}

// Pages the fixtures cannot hold: no detections, no lines, nothing at all.
void run_edges() {
  grparse_test::require(fk::page_blocks({}, {}, 612.0, 792.0).empty(), "an empty page");
  const std::vector<fk::TextCell> lines{{0, "Name", {10, 10, 50, 20}}, {1, " ", {10, 30, 50, 40}}};
  const std::vector<fk::Region> loose = fk::page_blocks({}, lines, 612.0, 792.0);
  grparse_test::require(loose.size() == 1 && loose[0].id == 1 &&
                            loose[0].label == fk::Label::kText && loose[0].cells.size() == 1 &&
                            loose[0].box == lines[0].box,
                        "a page without detections: each line with text is a block, from 1");
  const std::vector<fk::Detection> other{{fk::Label::kOther, 1.0, {0, 0, 100, 100}},
                                         {fk::Label::kFormula, 0.9, {200, 200, 300, 220}}};
  const std::vector<fk::Region> bare = fk::page_blocks(other, {}, 612.0, 792.0);
  grparse_test::require(bare.size() == 1 && bare[0].id == 1 && bare[0].label == fk::Label::kFormula,
                        "a page without lines keeps a formula and drops an unknown label");
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> paths(argv + 1, argv + argc);
  if (paths.empty()) {
    const char* directory = std::getenv("GRPARSE_FORM_KEYING_BLOCK_FIXTURES");
    if (directory == nullptr) {
      std::println(stderr, "form-keying-blocks-test: no fixture given and "
                           "GRPARSE_FORM_KEYING_BLOCK_FIXTURES is unset");
      return EXIT_FAILURE;
    }
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
      if (entry.path().string().ends_with(".json.gz")) paths.push_back(entry.path().string());
    }
    std::ranges::sort(paths);
  }
  Totals totals;
  return grparse_test::run_test_main("form-keying-blocks-test", {[&] {
    grparse_test::require(!paths.empty(), "no fixture files found");
    run_edges();
    for (const std::string& path : paths) run_fixture(path, &totals);
    std::println("form-keying-blocks-test: {} pages, {} regions ({} held by another), {} pages "
                 "differ from the reference",
                 totals.pages, totals.regions, totals.held, totals.failed);
    grparse_test::require(totals.failed == 0,
                          std::format("{} of {} pages differ from the reference",
                                      totals.failed, totals.pages));
  }});
}
