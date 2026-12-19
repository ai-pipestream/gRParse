// The label of a table row as the key of the fields in the row's blank
// cells, through the whole fold (pdf_form_geometric.h,
// form_keying::AssignOptions::row_labels). The case states the body tree
// that is left (support/document_outline.h).

#include <string>
#include <vector>

#include "grparse/pdf_form_geometric.h"
#include "support/check.h"
#include "support/document_outline.h"
#include "support/form_page.h"

namespace {

using grparse_test::FormPage;
using grparse_test::outline;
using grparse_test::require;
using grparse_test::require_equal;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr auto kTextField = pdfv1::FORM_FIELD_KIND_TEXT;

void verify_a_grid_of_blank_cells_is_named_by_its_rows_with_the_columns_as_hints() {
  // Two lists of documents side by side: a head over each list, a label at
  // the start of each row, and a blank cell to fill in for each pair.
  FormPage page;
  const int table = page.table({36, 420, 486, 510}, 3, 3);
  for (int row = 0; row < 3; ++row) {
    for (int column = 0; column < 3; ++column) {
      page.stroked_rectangle({36 + column * 150.0, 420 + row * 30.0, 186 + column * 150.0,
                              450 + row * 30.0});
    }
  }
  page.table_cell(table, "List A", 0, 1, {240, 428, 280, 440});
  page.table_cell(table, "List B", 0, 2, {390, 428, 430, 440});
  page.table_cell(table, "Document Title", 1, 0, {40, 458, 120, 470});
  page.table_cell(table, "Issuing Authority", 2, 0, {40, 488, 130, 500});
  const char* const lists[] = {"a", "b"};
  for (int row = 1; row < 3; ++row) {
    for (int column = 1; column < 3; ++column) {
      page.field(kTextField, std::string(row == 1 ? "title_" : "authority_") + lists[column - 1],
                 {38 + column * 150.0, 452 + row * 30.0 - 30, 184 + column * 150.0,
                  478 + row * 30.0 - 30});
    }
  }

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  const auto field = [](const std::string& name, const std::string& key,
                        const std::string& hint) {
    return "  field_region\n"
           "    field name=" + name + " kind=text\n"
           "      field_key \"" + key + "\"\n"
           "      field_value \"\"\n"
           "      field_hint \"" + hint + "\"\n";
  };
  require_equal(outline(page.document),
                "table (0,1)\"List A\" (0,2)\"List B\" (1,0)\"Document Title\" "
                "(2,0)\"Issuing Authority\" (1,1)->#/field_regions/0 (1,2)->#/field_regions/1 "
                "(2,1)->#/field_regions/2 (2,2)->#/field_regions/3\n" +
                    field("title_a", "Document Title", "List A") +
                    field("title_b", "Document Title", "List B") +
                    field("authority_a", "Issuing Authority", "List A") +
                    field("authority_b", "Issuing Authority", "List B"),
                "each field by the label of its row, with the head of its column as its "
                "hint; the labels and heads stay in their cells");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-row-labels-test", "a field in a blank table cell is named by its row's label",
      {verify_a_grid_of_blank_cells_is_named_by_its_rows_with_the_columns_as_hints});
}
