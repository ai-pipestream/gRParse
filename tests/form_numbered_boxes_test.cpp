// A blank that carries a line's number is named by the block that begins
// with that number, through the whole fold (pdf_form_geometric.h,
// form_keying::AssignOptions::numbered_boxes). Cases state the body tree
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

void verify_a_box_under_its_numbered_line_is_named_by_that_line() {
  // A numbered line that ends in a list of two cases, tied to its box by
  // a brace, with the line's number before the box.
  FormPage page;
  page.text("29 Tentative profit or (loss). Subtract line 28 from line 7 .",
            {41.5, 597.5, 254.2, 604.5});
  page.text(". 29", {456, 597.6, 483.2, 605});
  page.field(kTextField, "line29", {490.6, 594, 576, 605.5});
  page.text("31 Net profit or (loss). Subtract line 30 from line 29.", {41.5, 664, 240.8, 671});
  page.text("• If a profit, enter on both Schedule 1 (Form 1040), line 3, and on Schedule SE.",
            {64.8, 678, 401.4, 685});
  page.text("• If a loss, you must go to line 32.", {64.8, 700, 186, 707});
  page.text("} 31", {450.2, 667.2, 483.2, 708.5});
  page.field(kTextField, "line31", {490.6, 696, 576, 707.5});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=line29 kind=text\n"
                "    field_key \"29 Tentative profit or (loss). Subtract line 28 from line 7 .\"\n"
                "    field_value \"\"\n"
                "text \". 29\"\n"
                "text \"• If a profit, enter on both Schedule 1 (Form 1040), line 3, and on "
                "Schedule SE.\"\n"
                "text \"• If a loss, you must go to line 32.\"\n"
                "field_region\n"
                "  field name=line31 kind=text\n"
                "    field_key \"31 Net profit or (loss). Subtract line 30 from line 29.\"\n"
                "    field_value \"\"\n"
                "text \"} 31\"\n",
                "the box behind the brace by its numbered line, and the cases stay texts");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-numbered-boxes-test", "a box under its numbered line is named by that line",
      {verify_a_box_under_its_numbered_line_is_named_by_that_line});
}
