// The words of a checkbox block that stay in the body when its check box
// is a widget are text, through the whole fold (pdf_form_geometric.h,
// form_keying_fold.h): the widget's field shows the box, and the box must
// not read twice. Cases state the body tree that is left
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
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr auto kCheckBox = pdfv1::FORM_FIELD_KIND_CHECK_BOX;
constexpr auto kTextField = pdfv1::FORM_FIELD_KIND_TEXT;
constexpr auto kUnselected = docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED;

std::string fold(FormPage* page) {
  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page->widgets}, "grpc-pdfium", &page->document, 10.0);
  require(warnings.empty(), "the page folds without a warning");
  return outline(page->document);
}

void verify_words_left_beside_a_box_named_by_its_line_are_text() {
  // The layout reads the box and "Check here" after it as one checkbox
  // block; the box is named by its numbered line.
  FormPage page;
  page.text("3 Federal income tax withheld from wages, tips, and other compensation",
            {45.7, 343, 330, 350.5});
  page.field(kTextField, "line3", {446.4, 336, 576, 351});
  page.text("4 If no wages, tips, and other compensation are subject to social security tax",
            {45.7, 362.5, 420, 370});
  page.field(kCheckBox, "line4", {446.4, 358.5, 456.4, 368.5});
  page.text("Check here and go to line 6.", {460.8, 362.5, 574.1, 370}, kUnselected);

  require_equal(fold(&page),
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
                "one box, the field's; the words after it are a text");
}

void verify_a_checkbox_block_that_names_its_box_is_the_key() {
  FormPage page;
  page.text("Did you have employees this quarter?", {45.7, 343, 230, 350.5});
  page.field(kCheckBox, "yes", {250, 342, 260, 352});
  page.text("Yes", {264, 343, 280, 350.5}, kUnselected);

  require_equal(fold(&page),
                "text \"Did you have employees this quarter?\"\n"
                "field name=yes kind=check_box\n"
                "  field_key \"Yes\"\n"
                "  checkbox_unselected \"\"\n",
                "the block names its box and leaves the body");
}

void verify_a_checkbox_block_without_a_widget_keeps_its_label() {
  // A box printed on the page that is not a widget: the block is the box.
  FormPage page;
  page.text("Name", {45.7, 343, 80, 350.5});
  page.field(kTextField, "name", {90, 336, 300, 351});
  page.text("Printed copy only", {45.7, 500, 140, 507.5}, kUnselected);

  const std::string body = fold(&page);
  require(body.find("checkbox_unselected \"Printed copy only\"\n") != std::string::npos,
          "a block with no widget beside it stays a checkbox: " + body);
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-checkbox-words-test",
      "the words of a checkbox block whose box is a widget are text",
      {verify_words_left_beside_a_box_named_by_its_line_are_text,
       verify_a_checkbox_block_that_names_its_box_is_the_key,
       verify_a_checkbox_block_without_a_widget_keeps_its_label});
}
