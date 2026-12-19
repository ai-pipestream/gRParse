// The lines of a grid of like fields through the whole fold
// (pdf_form_geometric.h, form_keying::AssignOptions::grid_lines). Cases
// state the body tree that is left (support/document_outline.h).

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

void verify_the_first_row_of_a_grid_is_named_by_its_row() {
  // Two persons side by side, a head over each, and a label before each of
  // four rows. The heads touch the first row.
  FormPage page;
  page.text("Dependent 1", {176.8, 309.6, 219.2, 315.6});
  page.text("Dependent 2", {284.8, 309.6, 327.2, 315.6});
  const std::string rows[] = {"first", "last", "ssn", "relationship"};
  const std::string labels[] = {"(1) First name", "(2) Last name", "(3) SSN", "(4) Relationship"};
  for (int row = 0; row < 4; ++row) {
    const double top = 318.5 + 12 * row;
    page.text(labels[row], {93.6, top + 2.6, 136.5, top + 8.7});
    page.field(kTextField, rows[row] + "1", {145, top, 251, top + 11});
    page.field(kTextField, rows[row] + "2", {253, top, 359, top + 11});
  }

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  // The heads stay texts of the body, each where the fields' reading order
  // meets it, so the second one parts the fields into two regions.
  std::string expected;
  for (int row = 0; row < 4; ++row) {
    for (const std::string column : {"1", "2"}) {
      if (row == 0) {
        expected += "text \"Dependent " + column + "\"\nfield_region\n";
      }
      expected += "  field name=" + rows[row] + column + " kind=text\n" +
                  "    field_key \"" + labels[row] + "\"\n" +
                  "    field_value \"\"\n" +
                  "    field_hint \"Dependent " + column + "\"\n";
    }
  }
  require_equal(outline(page.document), expected,
                "every field by its row with its column's head as hint, and the heads stay");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("form-grid-lines-test",
                                     "the first row of a grid is named like the rows under it",
                                     {verify_the_first_row_of_a_grid_is_named_by_its_row});
}
