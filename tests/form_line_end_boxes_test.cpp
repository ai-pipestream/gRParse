// The lone check box that ends a numbered line is named by the line,
// through the whole fold (pdf_form_geometric.h,
// form_keying::AssignOptions::line_end_boxes). Cases state the body tree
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

constexpr auto kCheckBox = pdfv1::FORM_FIELD_KIND_CHECK_BOX;
constexpr auto kTextField = pdfv1::FORM_FIELD_KIND_TEXT;

void verify_a_box_that_ends_a_numbered_line_is_named_by_the_line() {
  // Two numbered lines: one with an amount, and one that ends in a check
  // box with "Check here" after it.
  FormPage page;
  page.text("3 Federal income tax withheld from wages, tips, and other compensation",
            {45.7, 343, 330, 350.5});
  page.field(kTextField, "line3", {446.4, 336, 576, 351});
  page.text("4 If no wages, tips, and other compensation are subject to social security tax",
            {45.7, 362.5, 420, 370});
  page.field(kCheckBox, "line4", {446.4, 358.5, 456.4, 368.5});
  page.text("Check here and go to line 6.", {460.8, 362.5, 574.1, 370});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=line3 kind=text\n"
                "    field_key \"3 Federal income tax withheld from wages, tips, and other "
                "compensation\"\n"
                "    field_value \"\"\n"
                "  field name=line4 kind=check_box\n"
                "    field_key \"4 If no wages, tips, and other compensation are subject to "
                "social security tax\"\n"
                "    checkbox_unselected \"\"\n"
                "text \"Check here and go to line 6.\"\n",
                "the box by its line, and the words after it stay a text");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-line-end-boxes-test", "a check box that ends a numbered line is named by the line",
      {verify_a_box_that_ends_a_numbered_line_is_named_by_the_line});
}
