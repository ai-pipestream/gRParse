// The blank a label runs into through the whole fold (pdf_form_geometric.h,
// form_keying::AssignOptions::label_blanks). Cases state the body tree that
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

void verify_an_amount_box_is_named_by_its_line_and_not_by_the_page_number() {
  // Two numbered lines with their amount boxes at the end, and the page
  // number printed right over the first box.
  FormPage page;
  page.text("Page 2", {552.4, 25.1, 576, 33.7});
  page.text("11b Amount from line 11a (adjusted gross income) . . 11b", {91.9, 40, 500.1, 47});
  page.field(kTextField, "line11b", {505, 36.5, 576, 47.5});
  page.text("12e Standard deduction or itemized deductions . . 12e", {91.9, 52, 500.1, 59});
  page.field(kTextField, "line12e", {505, 48.5, 576, 59.5});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "text \"Page 2\"\n"
                "field_region\n"
                "  field name=line11b kind=text\n"
                "    field_key \"11b Amount from line 11a (adjusted gross income) . . 11b\"\n"
                "    field_value \"\"\n"
                "  field name=line12e kind=text\n"
                "    field_key \"12e Standard deduction or itemized deductions . . 12e\"\n"
                "    field_value \"\"\n",
                "each box by its line, and the page number stays a text");
}

void verify_a_date_in_three_boxes_is_named_by_the_label_before_it() {
  FormPage page;
  page.text("Part IV Information on Your Vehicle. Complete this part only if you are claiming "
            "car or truck expenses.",
            {38, 333, 480, 340});
  page.text("43 When did you place your vehicle in service? (month/day/year)",
            {41.5, 352, 365.6, 359});
  page.field(kTextField, "month", {374.4, 348, 403.2, 359.5});
  page.text("/", {405.1, 350.6, 408.5, 358.3});
  page.field(kTextField, "day", {410.4, 348, 439.2, 359.5});
  page.text("/", {441.1, 350.6, 444.5, 358.3});
  page.field(kTextField, "year", {446.4, 348, 482.4, 359.5});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  const std::string key =
      "    field_key \"43 When did you place your vehicle in service? (month/day/year)\"\n"
      "    field_value \"\"\n";
  require_equal(outline(page.document),
                "text \"Part IV Information on Your Vehicle. Complete this part only if you "
                "are claiming car or truck expenses.\"\n"
                "field_region\n"
                "  field name=month kind=text\n" + key +
                "  field name=day kind=text\n" + key +
                "  field name=year kind=text\n" + key +
                "text \"/\"\n"
                "text \"/\"\n",
                "each box a named field under the label, and the heading stays a text");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-label-blanks-test", "a blank right after a label is named by that label",
      {verify_an_amount_box_is_named_by_its_line_and_not_by_the_page_number,
       verify_a_date_in_three_boxes_is_named_by_the_label_before_it});
}
