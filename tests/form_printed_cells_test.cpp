// A label and a field in one printed cell, through the whole fold
// (pdf_form_geometric.h, form_keying::AssignOptions::printed_cells): the
// rules come from the page's painted paths, and a page whose paths were not
// read says so. Cases state the body tree that is left
// (support/document_outline.h).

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

std::vector<grparse::Warning> fold(FormPage* page) {
  return grparse::fold_pdf_form_widgets_geometric({page->widgets}, "grpc-pdfium",
                                                  &page->document, 10.0);
}

// Two ruled lines of a form, each with its label under the upper rule and
// its field on the lower one, and the label of a third line under them.
FormPage two_ruled_lines() {
  FormPage page;
  page.stroked_rectangle({57.6, 96, 576, 132});
  page.stroked_rectangle({57.6, 132, 576, 156});
  page.text("1 Name of entity/individual. An entry is required.", {62, 99, 400, 106});
  page.field(kTextField, "name", {58.6, 118, 576, 132});
  page.text("2 Business name, if different from above.", {62, 134.5, 300, 141.5});
  page.field(kTextField, "business", {58.6, 142, 576, 156});
  page.text("3a Check the appropriate box for federal tax classification.", {62, 159, 420, 166});
  return page;
}

void verify_each_ruled_line_names_its_own_field() {
  FormPage page = two_ruled_lines();

  require(fold(&page).empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=name kind=text\n"
                "    field_key \"1 Name of entity/individual. An entry is required.\"\n"
                "    field_value \"\"\n"
                "  field name=business kind=text\n"
                "    field_key \"2 Business name, if different from above.\"\n"
                "    field_value \"\"\n"
                "text \"3a Check the appropriate box for federal tax classification.\"\n",
                "each field by the label of its line, and the third line stays a text");
}

void verify_the_head_of_a_cell_names_each_box_under_it() {
  // A cell with its head in a tier of its own and three boxes under it, a
  // word under the first box and a paragraph left of them.
  FormPage page;
  page.stroked_rectangle({417.6, 360, 576, 396});
  page.stroked_rectangle({417.6, 360, 576, 370});
  page.text("Enter your TIN in the appropriate box.", {40, 380, 400, 387});
  page.text("Social security number", {420, 362, 500, 368});
  for (const auto& [name, left, right] :
       {std::tuple{"area", 417.6, 460.8}, std::tuple{"group", 475.2, 504.0},
        std::tuple{"serial", 518.4, 576.0}}) {
    page.stroked_rectangle({left, 372, right, 396});
    page.field(kTextField, name, {left, 372, right, 396});
  }
  page.text("or", {420, 399, 428, 405});

  require(fold(&page).empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "text \"Enter your TIN in the appropriate box.\"\n"
                "field_region\n"
                "  field name=area kind=text\n"
                "    field_key \"Social security number\"\n"
                "    field_value \"\"\n"
                "  field name=group kind=text\n"
                "    field_key \"Social security number\"\n"
                "    field_value \"\"\n"
                "  field name=serial kind=text\n"
                "    field_key \"Social security number\"\n"
                "    field_value \"\"\n"
                "text \"or\"\n",
                "each of the three boxes is named by the head of their cell");
}

void verify_rules_that_were_not_read_are_reported() {
  FormPage page = two_ruled_lines();
  page.widgets.shapes.clear();
  page.widgets.shapes_read = false;
  page.widgets.content_gap = "the backend does not read painted paths";

  const std::vector<grparse::Warning> warnings = fold(&page);

  require_equal(warnings.size(), size_t{1}, "the gap is reported once");
  require_equal(warnings[0].message,
                "form field keying, page 1: the page's printed rules were not read (the "
                "backend does not read painted paths); no label was matched to its field by "
                "the cell printed around them",
                "the warning says what was missing and what the keying did without it");
  require_equal(outline(page.document),
                "text \"1 Name of entity/individual. An entry is required.\"\n"
                "field_region\n"
                "  field name=name kind=text\n"
                "    field_key \"2 Business name, if different from above.\"\n"
                "    field_value \"\"\n"
                "  field name=business kind=text\n"
                "    field_key \"3a Check the appropriate box for federal tax classification.\"\n"
                "    field_value \"\"\n",
                "without its rules the page is keyed by nearness alone");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-printed-cells-test", "printed rules put a label and its field in one cell",
      {verify_each_ruled_line_names_its_own_field,
       verify_the_head_of_a_cell_names_each_box_under_it,
       verify_rules_that_were_not_read_are_reported});
}
