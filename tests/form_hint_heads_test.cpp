// A hint is the head of its field's row or column, through the whole fold
// (pdf_form_geometric.h, form_keying::AssignOptions::hint_heads). Cases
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

void verify_a_line_over_a_grid_is_no_fields_hint() {
  // Three rows of two like blanks, a label before each row, and over them
  // a line of the form that runs across the page: the nearest text over
  // each column, and the head of neither.
  FormPage page;
  page.text("Part II Expenses. Enter expenses for business use of your home only on line 30.",
            {40, 298, 416, 305});
  const std::string rows[] = {"first", "last", "ssn"};
  const std::string labels[] = {"(1) First name", "(2) Last name", "(3) SSN"};
  for (int row = 0; row < 3; ++row) {
    const double top = 318.5 + 12 * row;
    page.text(labels[row], {93.6, top + 2.6, 136.5, top + 8.7});
    page.field(kTextField, rows[row] + "1", {145, top, 251, top + 11});
    page.field(kTextField, rows[row] + "2", {253, top, 359, top + 11});
  }

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  std::string expected =
      "text \"Part II Expenses. Enter expenses for business use of your home only on line "
      "30.\"\n"
      "field_region\n";
  for (int row = 0; row < 3; ++row) {
    for (const std::string column : {"1", "2"}) {
      expected += "  field name=" + rows[row] + column + " kind=text\n" +
                  "    field_key \"" + labels[row] + "\"\n" +
                  "    field_value \"\"\n";
    }
  }
  require_equal(outline(page.document), expected,
                "every field by its row and without a hint, and the line stays a text");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("form-hint-heads-test",
                                     "a line that is no head of a column is no field's hint",
                                     {verify_a_line_over_a_grid_is_no_fields_hint});
}
