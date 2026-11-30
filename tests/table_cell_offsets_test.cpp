// docling-core 7ae50c5 (#887) TableCell offset rules (#514): every offset
// >= 0 and no inverted range, checked when a collector's Document is
// accepted. Cells are built as protobuf, round-tripped on the wire, and the
// coordinator is driven with a collector that returns them.

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "grparse/collector_coordinator.h"
#include "grparse/table_cell_offsets.h"
#include "support/check.h"

namespace docv1 = ai::pipestream::document::v1;
namespace parsev1 = ai::pipestream::parse::v1;

namespace {

using grparse_test::require;
using grparse_test::require_equal;

docv1::Document round_trip(const docv1::Document& document) {
  std::string bytes;
  require(document.SerializeToString(&bytes), "serializes");
  docv1::Document parsed;
  require(parsed.ParseFromString(bytes), "parses back");
  return parsed;
}

docv1::TableCell cell(int start_row, int end_row, int start_col, int end_col) {
  docv1::TableCell out;
  out.set_start_row_offset_idx(start_row);
  out.set_end_row_offset_idx(end_row);
  out.set_start_col_offset_idx(start_col);
  out.set_end_col_offset_idx(end_col);
  out.set_row_span(end_row - start_row);
  out.set_col_span(end_col - start_col);
  out.set_text("x");
  return out;
}

docv1::Document table_document(const docv1::TableCell& one) {
  docv1::Document document;
  document.mutable_body()->set_self_ref("#/body");
  auto* table = document.add_tables();
  table->set_self_ref("#/tables/0");
  table->mutable_parent()->set_ref("#/body");
  table->set_label(docv1::DOC_ITEM_LABEL_TABLE);
  auto* data = table->mutable_data();
  data->set_num_rows(4);
  data->set_num_cols(4);
  *data->add_table_cells() = cell(0, 1, 0, 1);
  *data->add_table_cells() = one;
  document.mutable_body()->add_children()->set_ref("#/tables/0");
  return document;
}

void verify_valid_cells_pass_and_round_trip() {
  // 0-based, a span, and an empty range (end == start) are all valid.
  for (const auto& one : {cell(0, 1, 0, 1), cell(1, 3, 2, 4), cell(2, 2, 3, 3)}) {
    auto document = table_document(one);
    auto* typed = document.mutable_tables(0)->mutable_data()->mutable_table_cells(1);
    typed->mutable_value()->set_integer(42);
    auto* span = typed->add_spans();
    span->mutable_range()->set_start(0);
    span->mutable_range()->set_end(1);
    typed->set_source_name("B2");
    const auto parsed = round_trip(document);
    require(!grparse::table_cell_offset_error(parsed).has_value(),
            "a valid cell is accepted after the wire");
    const auto& back = parsed.tables(0).data().table_cells(1);
    require(back.start_row_offset_idx() == one.start_row_offset_idx() &&
                back.end_col_offset_idx() == one.end_col_offset_idx() &&
                back.has_value() && back.value().integer() == 42 && back.spans_size() == 1 &&
                back.source_name() == "B2",
            "offsets and the extension fields (CellValue 14, InlineSpan 15, source_name 18) "
            "round-trip");
  }
}

void verify_each_rule_is_rejected_by_path() {
  const struct {
    docv1::TableCell cell;
    std::string expected;
  } cases[] = {
      {cell(-1, 1, 0, 1), "tables[0].data.table_cells[1].start_row_offset_idx (-1) must be >= 0"},
      {cell(0, -1, 0, 1), "tables[0].data.table_cells[1].end_row_offset_idx (-1) must be >= 0"},
      {cell(0, 1, -2, 1), "tables[0].data.table_cells[1].start_col_offset_idx (-2) must be >= 0"},
      {cell(0, 1, 0, -5), "tables[0].data.table_cells[1].end_col_offset_idx (-5) must be >= 0"},
      {cell(3, 1, 0, 1),
       "tables[0].data.table_cells[1].end_row_offset_idx (1) must be >= start_row_offset_idx (3)"},
      {cell(0, 1, 4, 2),
       "tables[0].data.table_cells[1].end_col_offset_idx (2) must be >= start_col_offset_idx (4)"},
  };
  for (const auto& entry : cases) {
    const auto error = grparse::table_cell_offset_error(round_trip(table_document(entry.cell)));
    require(error.has_value(), "rejected: " + entry.expected);
    require_equal(*error, entry.expected, "the rule and its path");
  }
}

void verify_cells_outside_table_cells_are_checked() {
  {
    docv1::Document document = table_document(cell(0, 1, 0, 1));
    *document.mutable_tables(0)->mutable_data()->add_grid()->add_cells() = cell(2, 1, 0, 1);
    const auto error = grparse::table_cell_offset_error(round_trip(document));
    require(error.has_value() && error->starts_with("tables[0].data.grid[0].cells[0]."),
            "a grid cell is checked: " + error.value_or("none"));
  }
  {
    docv1::Document document = table_document(cell(0, 1, 0, 1));
    *document.mutable_tables(0)->mutable_data()->add_unplaced_cells() = cell(0, 0, -1, 0);
    const auto error = grparse::table_cell_offset_error(round_trip(document));
    require(error.has_value() && error->starts_with("tables[0].data.unplaced_cells[0]."),
            "an unplaced cell is checked: " + error.value_or("none"));
  }
  {
    // A default unplaced cell (all offsets 0) is valid, which is how the
    // office fold writes one (arena.cpp).
    docv1::Document document = table_document(cell(0, 1, 0, 1));
    document.mutable_tables(0)->mutable_data()->add_unplaced_cells()->set_text("orphan");
    require(!grparse::table_cell_offset_error(round_trip(document)).has_value(),
            "an unplaced cell with zero offsets is accepted");
  }
}

grparse::CollectorOutcome outcome_of(docv1::Document document) {
  grparse::CollectorOutcome outcome;
  outcome.success = true;
  outcome.document = std::move(document);
  return outcome;
}

void verify_the_coordinator_refuses_a_collector_document() {
  docv1::Document base;
  base.mutable_body()->set_self_ref("#/body");
  std::vector<grparse::PlannedCollector> plan;
  plan.push_back({.id = parsev1::COLLECTOR_LIBREOFFICE,
                  .run = [] { return outcome_of(table_document(cell(0, 2, 3, 1))); }});
  plan.push_back({.id = parsev1::COLLECTOR_MARKUP,
                  .run = [] { return outcome_of(table_document(cell(1, 2, 1, 2))); }});
  const auto result = grparse::run_collectors(std::move(plan), base);
  require_equal(result.succeeded, 1, "the valid collector still merges");
  require(result.failures.size() == 1 &&
              result.failures[0].id == parsev1::COLLECTOR_LIBREOFFICE &&
              result.failures[0].code == grpc::StatusCode::INVALID_ARGUMENT &&
              result.failures[0].error.contains("invalid TableCell") &&
              result.failures[0].error.contains(
                  "end_col_offset_idx (1) must be >= start_col_offset_idx (3)"),
          "the invalid collector document is a typed INVALID_ARGUMENT failure");
  require(result.document.tables_size() == 1 &&
              result.document.tables(0).data().table_cells(1).start_row_offset_idx() == 1,
          "only the valid document's table is in the merge");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("table-cell-offsets-test", "all checks passed", {
      verify_valid_cells_pass_and_round_trip,
      verify_each_rule_is_rejected_by_path,
      verify_cells_outside_table_cells_are_checked,
      verify_the_coordinator_refuses_a_collector_document,
  });
}
