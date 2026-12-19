// A printed rule between two lines of a key through the whole fold
// (pdf_form_geometric.h, form_keying::AssignOptions::printed_breaks). Cases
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

// A note over a section and, right under it, the label of the section's
// first field with the field under the label.
FormPage a_note_over_a_section() {
  FormPage page;
  page.text("Complete this section only if you want to authorize the named individual.",
            {90.4, 651, 575.3, 658});
  page.text("Designee's name", {90.4, 662, 152, 669});
  page.field(kTextField, "designee", {87.4, 670, 431.2, 684});
  return page;
}

std::vector<grparse::Warning> fold(FormPage* page) {
  return grparse::fold_pdf_form_widgets_geometric({page->widgets}, "grpc-pdfium",
                                                  &page->document, 10.0);
}

void verify_a_ruled_section_keeps_the_note_over_it_out_of_its_label() {
  FormPage page = a_note_over_a_section();
  page.stroked_rectangle({86.2, 660, 576.2, 684});

  require(fold(&page).empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "text \"Complete this section only if you want to authorize the named "
                "individual.\"\n"
                "field_region\n"
                "  field name=designee kind=text\n"
                "    field_key \"Designee's name\"\n"
                "    field_value \"\"\n",
                "the field by its label, and the note stays a text");
}

void verify_lines_no_rule_parts_are_one_label() {
  FormPage page = a_note_over_a_section();

  require(fold(&page).empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=designee kind=text\n"
                "    field_key \"Complete this section only if you want to authorize the named "
                "individual. Designee's name\"\n"
                "    field_value \"\"\n",
                "two lines set under one another name the field together");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-printed-breaks-test", "a printed rule between two lines keeps them two labels",
      {verify_a_ruled_section_keeps_the_note_over_it_out_of_its_label,
       verify_lines_no_rule_parts_are_one_label});
}
