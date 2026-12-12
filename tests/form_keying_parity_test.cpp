// The geometric form field keying against its reference, page by page.
//
// Each fixture under tests/form_keying/fixtures holds page inputs and what
// the reference implementation made of them (tests/form_keying/reference): the
// values, every key text with its atoms in the reference's iteration order, every
// candidate with its cost terms, the integer program handed to the solver
// row by row, and the selection. The port must reproduce all of it, and
// exactly: every count, order, text, coordinate and cost bit for bit.
//
//   form-keying-parity-test [fixture.json | fixture.json.gz ...]
//
// With no arguments it reads every *.json.gz in GRPARSE_FORM_KEYING_FIXTURES.

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include "../src/form_keying/assign.h"
#include "form_keying/fixture.h"
#include "support/check.h"

namespace {

namespace fk = grparse::form_keying;
using form_keying_fixture::at;
using form_keying_fixture::integer;
using form_keying_fixture::is_null;
using form_keying_fixture::Json;
using form_keying_fixture::number;

// The differences of one page, each a line naming what differs.
class Diff {
 public:
  void note(std::string line) {
    if (lines_.size() < 12) lines_.push_back(std::move(line));
    ++count_;
  }
  void same(double actual, double expected, const std::string& what) {
    const bool equal = actual == expected;
    if (!equal) note(std::format("{}: {} != {}", what, actual, expected));
  }
  template <typename A, typename E>
  void same(const A& actual, const E& expected, const std::string& what) {
    if (!(actual == expected)) note(std::format("{}: {} != {}", what, actual, expected));
  }
  void box(const fk::Box& actual, const Json& expected, const std::string& what) {
    const fk::Box want = form_keying_fixture::box(expected);
    same(actual.l, want.l, what + ".l");
    same(actual.t, want.t, what + ".t");
    same(actual.r, want.r, what + ".r");
    same(actual.b, want.b, what + ".b");
  }
  void scope(const fk::Scope& actual, const Json& expected, const std::string& what) {
    const auto part = [](const Json& value) {
      return is_null(value) ? std::optional<int>() : std::optional<int>(integer(value));
    };
    if (actual.table != part(expected.elements.at(0)) ||
        actual.cell != part(expected.elements.at(1))) {
      note(what + ": scope differs");
    }
  }
  size_t count() const { return count_; }
  const std::vector<std::string>& lines() const { return lines_; }

 private:
  std::vector<std::string> lines_;
  size_t count_ = 0;
};

std::string_view label_name(const std::optional<fk::Label>& label) {
  if (!label.has_value()) return "";
  switch (*label) {
    case fk::Label::kForm:
      return "form";
    case fk::Label::kKeyValueRegion:
      return "key_value_region";
    case fk::Label::kTable:
      return "table";
    case fk::Label::kDocumentIndex:
      return "document_index";
    case fk::Label::kPicture:
      return "picture";
    case fk::Label::kCheckboxSelected:
      return "checkbox_selected";
    case fk::Label::kCheckboxUnselected:
      return "checkbox_unselected";
    case fk::Label::kSectionHeader:
      return "section_header";
    case fk::Label::kPageHeader:
      return "page_header";
    case fk::Label::kPageFooter:
      return "page_footer";
    case fk::Label::kTitle:
      return "title";
    case fk::Label::kFootnote:
      return "footnote";
    case fk::Label::kOther:
      return "other";
  }
  return "other";
}

std::vector<int> integers(const Json& list) {
  std::vector<int> values;
  for (const Json& value : list.elements) values.push_back(integer(value));
  return values;
}

std::string shown(const std::vector<int>& values) {
  std::string text = "[";
  for (const int value : values) text += std::format("{} ", value);
  return text + "]";
}

void same_list(const std::vector<int>& actual, const Json& expected, const std::string& what,
               Diff* diff) {
  const std::vector<int> want = integers(expected);
  if (actual != want) diff->note(std::format("{}: {} != {}", what, shown(actual), shown(want)));
}

void compare_key_texts(const fk::Assignment& got, const Json& want, Diff* diff) {
  const auto& expected = at(want, "key_texts").elements;
  diff->same(got.key_texts.size(), expected.size(), "key text count");
  for (size_t k = 0; k < std::min(got.key_texts.size(), expected.size()); ++k) {
    const fk::KeyText& key = got.key_texts[k];
    const std::string what = std::format("key_texts[{}]", k);
    diff->same(key.text, at(expected[k], "text").string, what + ".text");
    diff->box(key.box, at(expected[k], "box"), what + ".box");
    same_list(key.atoms.iteration(), at(expected[k], "atoms"), what + ".atoms", diff);
    diff->scope(key.scope, at(expected[k], "scope"), what);
    const Json& label = at(expected[k], "label");
    const std::string_view want_label =
        is_null(label) ? std::string_view() : label_name(form_keying_fixture::label(label.string));
    diff->same(label_name(key.label), want_label, what + ".label");
    diff->same(key.fragment, at(expected[k], "fragment").boolean, what + ".fragment");
    diff->same(key.stack, at(expected[k], "stack").boolean, what + ".stack");
  }
}

void compare_candidates(const fk::Assignment& got, const Json& want, Diff* diff) {
  const auto& expected = at(want, "candidates").elements;
  diff->same(got.candidates.size(), expected.size(), "candidate count");
  for (size_t c = 0; c < std::min(got.candidates.size(), expected.size()); ++c) {
    const fk::Candidate& candidate = got.candidates[c];
    const std::string what = std::format("candidates[{}]", c);
    same_list(candidate.members, at(expected[c], "members"), what + ".members", diff);
    diff->same(candidate.key, integer(at(expected[c], "key")), what + ".key");
    diff->same(fk::kind_name(candidate.kind), std::string_view(at(expected[c], "kind").string),
               what + ".kind");
    const Json& side = at(expected[c], "side");
    diff->same(candidate.side ? fk::side_name(*candidate.side) : std::string_view(),
               is_null(side) ? std::string_view() : std::string_view(side.string),
               what + ".side");
    const Json& hint = at(expected[c], "hint");
    diff->same(candidate.hint.value_or(-1), is_null(hint) ? -1 : integer(hint), what + ".hint");
    const auto& terms = at(expected[c], "features").elements;
    diff->same(candidate.features.terms().size(), terms.size(), what + " feature count");
    for (size_t f = 0; f < std::min(candidate.features.terms().size(), terms.size()); ++f) {
      const auto& [name, value] = candidate.features.terms()[f];
      diff->same(name, std::string_view(terms[f].elements.at(0).string), what + " feature name");
      diff->same(value, number(terms[f].elements.at(1)), std::format("{}.{}", what, name));
    }
    diff->same(candidate.cost(), number(at(expected[c], "cost")), what + ".cost");
  }
}

void compare_program(const fk::Assignment& got, const Json& want, Diff* diff) {
  const Json& model = at(want, "model");
  if (is_null(model)) {
    diff->same(got.program.costs.size(), size_t{0}, "program without a model in the reference");
    return;
  }
  const auto& costs = at(model, "costs").elements;
  const auto& rows = at(model, "rows").elements;
  diff->same(got.program.costs.size(), costs.size(), "program columns");
  diff->same(got.program.rows.size(), rows.size(), "program rows");
  for (size_t c = 0; c < std::min(got.program.costs.size(), costs.size()); ++c) {
    diff->same(got.program.costs[c], number(costs[c]), std::format("program cost[{}]", c));
  }
  const double infinity = std::numeric_limits<double>::infinity();
  for (size_t r = 0; r < std::min(got.program.rows.size(), rows.size()); ++r) {
    auto row = got.program.rows[r];
    std::ranges::sort(row);
    const std::string what = std::format("program row[{}]", r);
    diff->same(row.size(), rows[r].elements.size(), what + " entries");
    for (size_t e = 0; e < std::min(row.size(), rows[r].elements.size()); ++e) {
      diff->same(row[e].first, integer(rows[r].elements[e].elements.at(0)), what + " column");
      diff->same(row[e].second, number(rows[r].elements[e].elements.at(1)), what + " coefficient");
    }
    const Json& lower = at(model, "lower").elements.at(r);
    const Json& upper = at(model, "upper").elements.at(r);
    diff->same(got.program.lower[r], is_null(lower) ? -infinity : number(lower), what + " lower");
    diff->same(got.program.upper[r], is_null(upper) ? infinity : number(upper), what + " upper");
  }
}

void compare_rest(const fk::Assignment& got, const Json& want, Diff* diff) {
  diff->same(got.status, at(want, "status").string, "status");
  diff->same(got.h, number(at(want, "h")), "h");
  const auto& values = at(want, "values").elements;
  diff->same(got.values.size(), values.size(), "value count");
  for (size_t v = 0; v < std::min(got.values.size(), values.size()); ++v) {
    const std::string what = std::format("values[{}]", v);
    diff->same(got.values[v].widget, integer(at(values[v], "widget")), what + ".widget");
    diff->box(got.values[v].box, at(values[v], "box"), what + ".box");
    diff->scope(got.values[v].scope, at(values[v], "scope"), what);
  }
  same_list(got.selected, at(want, "selected"), "selected", diff);
  const auto& slots = at(want, "slots").elements;
  diff->same(got.slots.size(), slots.size(), "slot count");
  for (const Json& slot : slots) {
    const int value = integer(slot.elements.at(0));
    const auto found = got.slots.find(value);
    if (found == got.slots.end()) {
      diff->note(std::format("slot of value {} is missing", value));
      continue;
    }
    const Json& key = slot.elements.at(4);
    const fk::TableSlot& held = found->second;
    const std::vector<int> actual{held.table, held.rows.first, held.rows.second,
                                  held.columns.first, held.columns.second, held.key.value_or(-1)};
    const std::vector<int> expected{integer(slot.elements.at(1)),
                                    integer(slot.elements.at(2).elements.at(0)),
                                    integer(slot.elements.at(2).elements.at(1)),
                                    integer(slot.elements.at(3).elements.at(0)),
                                    integer(slot.elements.at(3).elements.at(1)),
                                    is_null(key) ? -1 : integer(key)};
    if (actual != expected) {
      diff->note(std::format("slot of value {}: {} != {}", value, shown(actual), shown(expected)));
    }
  }
  const auto& sources = at(want, "sources").elements;
  diff->same(got.sources.size(), sources.size(), "atom count");
  for (const Json& source : sources) {
    std::set<fk::CellRef> expected;
    for (const Json& ref : source.elements.at(1).elements) {
      expected.emplace(integer(ref.elements.at(0)), integer(ref.elements.at(1)));
    }
    const auto found = got.sources.find(integer(source.elements.at(0)));
    if (found == got.sources.end() || found->second != expected) {
      diff->note(std::format("sources of atom {} differ", integer(source.elements.at(0))));
    }
  }
  std::set<fk::CellRef> painted;
  for (const Json& ref : at(want, "painted").elements) {
    painted.emplace(integer(ref.elements.at(0)), integer(ref.elements.at(1)));
  }
  if (got.painted_cells != painted) diff->note("painted cells differ");
}

struct Totals {
  size_t pages = 0;
  size_t values = 0;
  size_t keyed = 0;
  size_t programs = 0;
  size_t failed = 0;
};

void run_fixture(const std::string& path, Totals* totals) {
  const Json fixture = form_keying_fixture::load(path);
  for (const Json& one : at(fixture, "cases").elements) {
    const form_keying_fixture::Page page = form_keying_fixture::page(at(one, "input"));
    const Json& want = at(one, "expected");
    // The fixture holds optima. The serving time limit would turn the largest
    // real pages into abstentions on a slow or busy machine, which is not
    // what this test is about.
    const fk::Assignment got = fk::assign(page.widgets, page.regions, page.tables, page.rules,
                                          {.time_limit_seconds = 3600.0});
    Diff diff;
    compare_rest(got, want, &diff);
    compare_key_texts(got, want, &diff);
    compare_candidates(got, want, &diff);
    compare_program(got, want, &diff);
    ++totals->pages;
    totals->values += got.values.size();
    totals->programs += got.program.costs.empty() ? 0 : 1;
    for (const int index : got.selected) {
      if (got.candidates[index].kind != fk::Kind::kChoiceGroup) {
        totals->keyed += got.candidates[index].members.size();
      }
    }
    if (diff.count() == 0) continue;
    ++totals->failed;
    if (totals->failed <= 5) {
      std::println(stderr, "{} ({}): {} differences", page.name, path, diff.count());
      for (const std::string& line : diff.lines()) std::println(stderr, "  {}", line);
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> paths(argv + 1, argv + argc);
  if (paths.empty()) {
    const char* directory = std::getenv("GRPARSE_FORM_KEYING_FIXTURES");
    if (directory == nullptr) {
      std::println(stderr, "form-keying-parity-test: no fixture given and "
                           "GRPARSE_FORM_KEYING_FIXTURES is unset");
      return EXIT_FAILURE;
    }
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
      if (entry.path().string().ends_with(".json.gz")) paths.push_back(entry.path().string());
    }
    std::ranges::sort(paths);
  }
  Totals totals;
  return grparse_test::run_test_main("form-keying-parity-test", {[&] {
    grparse_test::require(!paths.empty(), "no fixture files found");
    for (const std::string& path : paths) run_fixture(path, &totals);
    std::println("form-keying-parity-test: {} pages, {} values ({} keyed), {} integer "
                 "programs, {} pages differ from the reference",
                 totals.pages, totals.values, totals.keyed, totals.programs, totals.failed);
    grparse_test::require(totals.failed == 0,
                          std::format("{} of {} pages differ from the reference",
                                      totals.failed, totals.pages));
  }});
}
