// The text right after a check box is that box's label, through the whole
// fold (pdf_form_geometric.h, form_keying::AssignOptions::option_labels).
// Cases state the body tree that is left (support/document_outline.h).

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

void verify_a_box_keeps_the_label_printed_after_it() {
  // A numbered line with one box and its label, and under it a lead-in
  // with two boxes: the label of the upper box is the nearest text over
  // the lower two.
  FormPage page;
  page.text("12b", {91.9, 64.1, 105.7, 71});
  page.field(kCheckBox, "itemizes", {115.2, 62, 123.2, 70});
  page.text("Spouse itemizes on a separate return", {127.6, 64, 260.8, 71});
  page.text("12d You:", {91.9, 76.1, 132.4, 83});
  page.field(kCheckBox, "born", {153.2, 74, 161.2, 82});
  page.text("Were born before January 2, 1962", {165.6, 76, 290, 83});
  page.field(kCheckBox, "blind", {304.4, 74, 312.4, 82});
  page.text("Are blind", {316.8, 76, 350, 83});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  const std::string expected =
      "text \"12b\"\n"
      "field_region\n"
      "  field name=itemizes kind=check_box\n"
      "    field_key \"Spouse itemizes on a separate return\"\n"
      "    checkbox_unselected \"\"\n"
      "text \"12d You:\"\n"
      "field_region\n"
      "  field name=born kind=check_box\n"
      "    field_key \"Were born before January 2, 1962\"\n"
      "    checkbox_unselected \"\"\n"
      "  field name=blind kind=check_box\n"
      "    field_key \"Are blind\"\n"
      "    checkbox_unselected \"\"\n";
  require_equal(outline(page.document), expected, "each box by the label printed after it");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("form-option-labels-test",
                                     "a check box keeps the label printed right after it",
                                     {verify_a_box_keeps_the_label_printed_after_it});
}
