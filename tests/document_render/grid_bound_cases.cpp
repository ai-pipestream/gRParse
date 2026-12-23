// What bounds a table grid the document declares, in every renderer.

#include "cases.h"
#include "common.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <utility>

#include "ai/pipestream/parse/v1/parse_types.pb.h"
#include "grparse/document_render.h"
#include "support/check.h"

namespace document_render_test {

namespace parsev1 = ai::pipestream::parse::v1;

// Declared dimensions are untrusted: one value at XFD1048576 makes a sheet
// fold declare 1,048,576 x 16,384. The grid exports render a bounded leading
// block of such a table instead of allocating the whole rectangle.
void verify_oversized_table_dimensions_are_bounded() {
  docv1::Document document = base_document("huge.xlsx");
  auto* table = add_table(&document, "#/body");
  auto* data = table->mutable_data();
  data->set_num_rows(1048576);
  data->set_num_cols(16384);
  auto* first = data->add_table_cells();
  first->set_text("first");
  first->set_end_row_offset_idx(1);
  first->set_end_col_offset_idx(1);
  auto* last = data->add_table_cells();
  last->set_text("last");
  last->set_start_row_offset_idx(1048575);
  last->set_end_row_offset_idx(1048576);
  last->set_start_col_offset_idx(16383);
  last->set_end_col_offset_idx(16384);
  auto* wrapped = data->add_table_cells();
  wrapped->set_text("wrapped");
  wrapped->set_start_row_offset_idx(-1);
  wrapped->set_end_row_offset_idx(0);
  wrapped->set_end_col_offset_idx(1);
  for (const auto& [format, rendered] :
       {std::pair{"markdown", grparse::render_markdown(document)},
        std::pair{"html", grparse::render_html(document)},
        std::pair{"doclang", grparse::render_doclang(document)}}) {
    require(rendered.contains("first") && !rendered.contains("last") &&
                !rendered.contains("wrapped"),
            std::string(format) + " renders the leading block of an oversized table");
    require(rendered.size() < (std::size_t{256} << 20),
            std::string(format) + " output stays bounded: " + std::to_string(rendered.size()));
  }
}

// The per-table cap alone would let a document of many capped tables
// render gigabytes: every grid a render builds spends from one budget per
// document (two capped tables' worth), so the later tables keep nothing.
void verify_document_grid_budget_is_shared() {
  docv1::Document document = base_document("many.xlsx");
  for (int index = 0; index < 4; ++index) {
    auto* data = add_table(&document, "#/body")->mutable_data();
    data->set_num_rows(1048576);
    data->set_num_cols(16384);
    auto* first = data->add_table_cells();
    first->set_text("table" + std::to_string(index));
    first->set_end_row_offset_idx(1);
    first->set_end_col_offset_idx(1);
  }
  parsev1::RenderOmissions markdown_omissions;
  parsev1::RenderOmissions html_omissions;
  for (const auto& [format, rendered, omissions] :
       {std::tuple{"markdown", grparse::render_markdown(document, {}, &markdown_omissions),
                   &markdown_omissions},
        std::tuple{"html", grparse::render_html(document, &html_omissions),
                   &html_omissions}}) {
    require(rendered.contains("table0") && rendered.contains("table1") &&
                !rendered.contains("table2") && !rendered.contains("table3"),
            std::string(format) + " spends one grid budget across the document");
    // The caller is told the export is not the whole document: every table
    // was cut, the first two to their 256 leading rows and the last two to
    // nothing, each named by its self_ref.
    const std::string what = std::string(format) + " reports what it left out: ";
    require_equal(omissions->tables_cut(), 4, what + "every table was cut");
    require_equal(omissions->rows_dropped(),
                  2 * (std::int64_t{1048576} - 256) + 2 * std::int64_t{1048576},
                  what + "the rows no table rendered");
    require_equal(omissions->columns_dropped(), 2 * std::int64_t{16384},
                  what + "the columns no table rendered");
    require_equal(omissions->tables_size(), 4, what + "the tables are listed");
    for (int index = 0; index < 4; ++index) {
      const auto& table = omissions->tables(index);
      require_equal(table.item_ref(), "#/tables/" + std::to_string(index),
                    what + "each table is named by its self_ref");
      require(table.declared_rows() == 1048576 && table.declared_cols() == 16384,
              what + "with the grid it declares");
      require(table.kept_rows() == (index < 2 ? 256 : 0) &&
                  table.kept_cols() == (index < 2 ? 16384 : 0),
              what + "and the grid it kept: " + table.ShortDebugString());
    }
  }
}

// Every renderer that lays a table out as a grid reports what its grids
// left out, each through its own entry point. A 16 KiB cell spanning
// 128 x 128 positions is over the document's budget for repeated text in
// all of them, so each places it once and says so; a document whose tables
// fit leaves the report untouched.
void verify_every_grid_renderer_reports_what_it_left_out() {
  docv1::Document document = base_document("span.xlsx");
  auto* data = add_table(&document, "#/body")->mutable_data();
  data->set_num_rows(128);
  data->set_num_cols(128);
  auto* wide = data->add_table_cells();
  wide->set_text("span" + std::string(16384, 'x'));
  wide->set_end_row_offset_idx(128);
  wide->set_end_col_offset_idx(128);

  docv1::Document whole = base_document("whole.xlsx");
  auto* fits = add_table(&whole, "#/body")->mutable_data();
  fits->set_num_rows(2);
  fits->set_num_cols(2);
  auto* header = fits->add_table_cells();
  header->set_text("AB");
  header->set_end_row_offset_idx(1);
  header->set_end_col_offset_idx(2);

  using Render = std::string (*)(const docv1::Document&, parsev1::RenderOmissions*);
  const std::pair<const char*, Render> renderers[] = {
      {"markdown",
       [](const docv1::Document& doc, parsev1::RenderOmissions* out) {
         return grparse::render_markdown(doc, {}, out);
       }},
      {"html", grparse::render_html},
      {"html split page", grparse::render_html_split_page},
      {"canonical json", grparse::render_canonical_json},
      {"gdocs json", grparse::render_gdocs_json},
      {"doctags", grparse::render_doctags},
      {"doclang",
       [](const docv1::Document& doc, parsev1::RenderOmissions* out) {
         return grparse::render_doclang(doc, {}, out);
       }},
      {"dclx",
       [](const docv1::Document& doc, parsev1::RenderOmissions* out) {
         return grparse::render_dclx(doc, {}, out);
       }},
      {"latex", grparse::render_latex},
  };
  for (const auto& [format, render] : renderers) {
    const std::string what = std::string(format) + ": ";
    parsev1::RenderOmissions omissions;
    render(document, &omissions);
    require_equal(omissions.spans_not_repeated(), std::int64_t{1},
                  what + "the span placed once is counted");
    require_equal(omissions.tables_cut(), 0, what + "no table was cut");
    require_equal(omissions.tables_size(), 1, what + "the table is listed");
    require_equal(omissions.tables(0).item_ref(), "#/tables/0",
                  what + "the table is named by its self_ref");
    require(omissions.tables(0).spans_not_repeated() == 1 &&
                omissions.tables(0).declared_rows() == 128 &&
                omissions.tables(0).kept_rows() == 128 &&
                omissions.tables(0).declared_cols() == 128 &&
                omissions.tables(0).kept_cols() == 128,
            what + "the entry keeps the whole grid: " + omissions.tables(0).ShortDebugString());

    parsev1::RenderOmissions none;
    render(whole, &none);
    require_equal(none.ByteSizeLong(), std::size_t{0},
                  what + "a complete rendering reports nothing");
  }
}

// The exports that repeat a spanned cell at every position it covers
// (Markdown, canonical JSON) are bounded by what the cell's text costs, not
// only by the grid: a 16 KiB cell spanning 128 x 128 positions would print
// 256 MiB, and prints once instead.
void verify_spanned_cell_output_is_bounded() {
  docv1::Document document = base_document("span.xlsx");
  auto* data = add_table(&document, "#/body")->mutable_data();
  data->set_num_rows(128);
  data->set_num_cols(128);
  auto* wide = data->add_table_cells();
  wide->set_text("span" + std::string(16384, 'x'));
  wide->set_end_row_offset_idx(128);
  wide->set_end_col_offset_idx(128);
  for (const auto& [format, rendered] :
       {std::pair{"markdown", grparse::render_markdown(document)},
        std::pair{"canonical json", grparse::render_canonical_json(document)}}) {
    std::size_t copies = 0;
    for (auto at = rendered.find("spanxxxx"); at != std::string::npos;
         at = rendered.find("spanxxxx", at + 1)) {
      ++copies;
    }
    require(rendered.size() < (std::size_t{64} << 20),
            std::string(format) + " output stays bounded: " + std::to_string(rendered.size()));
    require(copies >= 1 && copies <= 2,
            std::string(format) + " prints the spanned text once, not per position: " +
                std::to_string(copies));
  }
}

// A collector's wire grid may be jagged; the grid renderers pad each row to
// the widest, so a few thousand wire cells could stand for millions of
// positions. The rows times the widest row is held to the same cap.
void verify_jagged_wire_grid_is_bounded() {
  docv1::Document document = base_document("jagged.docx");
  auto* data = add_table(&document, "#/body")->mutable_data();
  constexpr int kWide = 3000;
  constexpr int kRows = 2000;
  data->set_num_rows(kRows);
  data->set_num_cols(kWide);
  auto* wide = data->add_grid();
  for (int col = 0; col < kWide; ++col) {
    wide->add_cells()->set_text(col == 0 ? "head" : "");
  }
  for (int row = 1; row < kRows; ++row) {
    data->add_grid()->add_cells()->set_text(row == kRows - 1 ? "tail" : "");
  }
  for (const auto& [format, rendered] :
       {std::pair{"html", grparse::render_html(document)},
        std::pair{"doclang", grparse::render_doclang(document)}}) {
    require(rendered.contains("head") && !rendered.contains("tail"),
            std::string(format) + " keeps only the leading rows of an over-budget jagged grid");
  }
}

}  // namespace document_render_test

