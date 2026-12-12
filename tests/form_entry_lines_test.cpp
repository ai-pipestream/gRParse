// The lines of one entry through the whole fold (pdf_form_geometric.h,
// form_keying::AssignOptions::entry_lines). Cases state the body tree that
// is left (support/document_outline.h).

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

void verify_the_address_line_is_named_with_the_name() {
  // A label over a line for the name and a taller one for the address, and
  // a sentence printed under the address.
  FormPage page;
  page.text("Taxpayer name and address", {36, 136, 130, 143});
  page.field(kTextField, "name", {36, 144, 337.6, 156});
  page.field(kTextField, "address", {36, 156, 337.6, 180});
  page.text("hereby appoints the following representative(s):", {36, 184, 260, 191});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=name kind=text\n"
                "    field_key \"Taxpayer name and address\"\n"
                "    field_value \"\"\n"
                "  field name=address kind=text\n"
                "    field_key \"Taxpayer name and address\"\n"
                "    field_value \"\"\n"
                "text \"hereby appoints the following representative(s):\"\n",
                "both lines keep their names under the label, and the sentence stays a text");
}

}  // namespace

int main() {
  return grparse_test::run_test_main("form-entry-lines-test",
                                     "the lines of one entry are named alike",
                                     {verify_the_address_line_is_named_with_the_name});
}
