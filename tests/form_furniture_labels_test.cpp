// A label the layout took for page furniture through the whole fold
// (pdf_form_geometric.h, form_keying::AssignOptions::furniture_labels).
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
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr auto kTextField = pdfv1::FORM_FIELD_KIND_TEXT;

void verify_the_name_line_at_the_head_of_a_page_names_its_field() {
  // The name line a form repeats at the head of each page, which the
  // layout takes for a page header, and the heading of the part under it.
  FormPage page;
  page.text("Name (not your trade name)", {36, 50, 124, 56.1}, docv1::DOC_ITEM_LABEL_PAGE_HEADER,
            true, "#/furniture");
  page.field(kTextField, "name", {36, 58, 287, 72});
  page.text("Part 2: Tell us about your deposit schedule.", {39, 75, 368, 82.9},
            docv1::DOC_ITEM_LABEL_SECTION_HEADER);

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=name kind=text\n"
                "    field_key \"Name (not your trade name)\"\n"
                "    field_value \"\"\n"
                "section_header \"Part 2: Tell us about your deposit schedule.\"\n",
                "the field by the label over it, and the heading stays a heading");
  require_equal(page.document.furniture().children_size(), 0,
                "the label is no longer page furniture");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-furniture-labels-test", "a label at the head of a page names the field under it",
      {verify_the_name_line_at_the_head_of_a_page_names_its_field});
}
