// A field that only touches the edge of a table, through the whole fold
// (pdf_form_geometric.h, form_keying::AssignOptions::table_edges). The case
// states the body tree that is left (support/document_outline.h).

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

void verify_a_field_under_a_table_is_named_by_the_label_on_its_line() {
  // A table of a head row and one row to fill in, and right under it the
  // next line of the form: its label, and a field whose top lies a
  // fiftieth of a point above the table's bottom edge.
  FormPage page;
  const int table = page.table({36, 420, 336, 480}, 2, 2);
  for (int row = 0; row < 2; ++row) {
    for (int column = 0; column < 2; ++column) {
      page.stroked_rectangle({36 + column * 150.0, 420 + row * 30.0, 186 + column * 150.0,
                              450 + row * 30.0});
    }
  }
  page.table_cell(table, "List A", 0, 1, {240, 428, 280, 440});
  page.table_cell(table, "Expiration Date", 1, 0, {40, 458, 120, 470});
  page.field(kTextField, "expiration", {188, 452, 334, 478});
  page.text("Document Title 2 (if any)", {40, 486, 150, 494});
  page.field(kTextField, "title2", {188, 479.98, 334, 498});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "table (0,1)\"List A\" (1,0)\"Expiration Date\" (1,1)->#/field_regions/0\n"
                "  field_region\n"
                "    field name=expiration kind=text\n"
                "      field_key \"Expiration Date\"\n"
                "      field_value \"\"\n"
                "      field_hint \"List A\"\n"
                "field_region\n"
                "  field name=title2 kind=text\n"
                "    field_key \"Document Title 2 (if any)\"\n"
                "    field_value \"\"\n",
                "the field in the table by the table, the field under it by its own label");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-table-edges-test", "a field that touches a table's edge is named by the page",
      {verify_a_field_under_a_table_is_named_by_the_label_on_its_line});
}
