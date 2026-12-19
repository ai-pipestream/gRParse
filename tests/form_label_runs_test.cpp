// Several blanks after one label on a line, through the whole fold
// (pdf_form_geometric.h, form_keying::AssignOptions::label_runs). The case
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

void verify_a_line_names_its_write_in_blank_and_its_amount() {
  // Two numbered lines. The second has a blank to write in, then leader
  // dots, its number again and the amount box at its end.
  FormPage page;
  page.text("15 Subtract line 14 from line 11b . . 15", {91.9, 160, 500, 167});
  page.field(kTextField, "line15", {505, 156.5, 576, 167.5});
  page.text("16 Tax (see instructions). Enter any other form:", {91.9, 172, 420, 179});
  page.field(kTextField, "other_form", {424.8, 168, 475.2, 179.5});
  page.text(". . 16", {480, 172, 500, 179});
  page.field(kTextField, "line16", {505, 168.5, 576, 179.5});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  const std::string key =
      "    field_key \"16 Tax (see instructions). Enter any other form:\"\n"
      "    field_value \"\"\n";
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=line15 kind=text\n"
                "    field_key \"15 Subtract line 14 from line 11b . . 15\"\n"
                "    field_value \"\"\n"
                "  field name=other_form kind=text\n" + key +
                "  field name=line16 kind=text\n" + key +
                "text \". . 16\"\n",
                "the blank in the line and the amount at its end are both named by the line");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-label-runs-test", "the blanks after one label on its line are named by it",
      {verify_a_line_names_its_write_in_blank_and_its_amount});
}
