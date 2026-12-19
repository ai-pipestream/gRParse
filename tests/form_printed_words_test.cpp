// Words printed inside a field's own box: that the page reader lists them
// on the widget (form_keying_page.h), and that the fold names every box of
// a row by the text printed across them (pdf_form_geometric.h,
// form_keying::AssignOptions::printed_across). Cases state the body tree
// that is left (support/document_outline.h).

#include <string>
#include <vector>

#include "form_keying_page.h"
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
constexpr auto kCheckBox = pdfv1::FORM_FIELD_KIND_CHECK_BOX;

// A date of death in three boxes with its pattern printed in them, after a
// check box, and a note on the line above that touches the boxes.
FormPage a_date_in_three_boxes() {
  FormPage page;
  page.block({{"See", {511, 51, 524, 58}}, {"instructions.", {527, 51, 573, 58}}});
  page.field(kCheckBox, "deceased", {374.8, 62, 382.8, 70});
  page.block({{"Deceased", {385.2, 64, 415.9, 70}},
              {"MM", {418.6, 64, 430.8, 70}},
              {"/", {433.9, 64, 436.5, 70}},
              {"DD", {441.5, 64, 451.4, 70}},
              {"/", {455.5, 64, 458.1, 70}},
              {"YYYY", {462.1, 64, 480.2, 70}}},
             docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED);
  page.field(kTextField, "month", {417.6, 60.5, 432, 71.5});
  page.field(kTextField, "day", {439.2, 60.5, 453.6, 71.5});
  page.field(kTextField, "year", {460.8, 60.5, 482.4, 71.5});
  return page;
}

void verify_a_text_box_lists_the_lettered_words_printed_in_it() {
  FormPage page = a_date_in_three_boxes();
  // A value painted into the page is in the text layer too.
  page.field(kTextField, "name", {72, 100, 200, 114}, "Ada Lovelace");
  page.cell("Ada", {75, 103, 92, 111});
  page.cell("Lovelace", {95, 103, 135, 111});

  const grparse::pdf_form::KeyingPage read =
      grparse::pdf_form::read_keying_page(
      page.document, {page.document, page.widgets.page_number}, page.widgets);

  require_equal(read.widgets.size(), size_t{5}, "one widget per field");
  require(read.widgets[0].printed.empty(), "a check box lists none");
  for (const size_t at : {size_t{1}, size_t{2}, size_t{3}}) {
    require_equal(read.widgets[at].printed.size(), size_t{1},
                  "each date box holds its own word and not the stroke beside it");
  }
  require_equal(read.widgets[1].printed[0].l, 418.6, "the month box holds MM");
  require_equal(read.widgets[3].printed[0].r, 480.2, "the year box holds YYYY");
  require(read.widgets[4].printed.empty(), "a field's own value is not printed on the form");
}

void verify_the_boxes_of_a_date_are_named_by_the_text_across_them() {
  FormPage page = a_date_in_three_boxes();

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=deceased kind=check_box\n"
                "    field_key \"Deceased MM / DD / YYYY\"\n"
                "    checkbox_unselected \"\"\n"
                "  field name=month kind=text\n"
                "    field_key \"Deceased MM / DD / YYYY\"\n"
                "    field_value \"\"\n"
                "  field name=day kind=text\n"
                "    field_key \"Deceased MM / DD / YYYY\"\n"
                "    field_value \"\"\n"
                "  field name=year kind=text\n"
                "    field_key \"Deceased MM / DD / YYYY\"\n"
                "    field_value \"\"\n"
                "text \"See instructions.\"\n",
                "every box of the date carries the date's label, and the note above none");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-printed-words-test",
      "the boxes a text is printed across are each named by it",
      {verify_a_text_box_lists_the_lettered_words_printed_in_it,
       verify_the_boxes_of_a_date_are_named_by_the_text_across_them});
}
