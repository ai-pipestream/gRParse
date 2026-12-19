// The first line of a label set around its blank is part of the label,
// through the whole fold (pdf_form_geometric.h,
// form_keying::AssignOptions::first_lines). Cases state the body tree that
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

void verify_an_amount_is_named_by_the_whole_label_set_around_it() {
  // The corner of a payment voucher: the label's first line across the
  // printed cell, two short lines under it, and the framed amount to the
  // right of the short lines. The cell is the last of its row and has no
  // rule on its right over the frame.
  FormPage page;
  page.text("Calendar year. Due Jan. 15, 2027", {430, 566.5, 574, 573.5});
  page.text("Amount of estimated tax you are paying", {430, 578.5, 552, 585.5});
  page.block({{"by check or", {430, 588.5, 465, 595.5}},
              {"money", {430, 598.5, 450, 605.5}},
              {"order.", {453, 598.5, 469, 605.5}}});
  page.field(kTextField, "amount", {482.4, 600, 574, 612});
  // The cell's rules, open to the right over the amount's frame.
  page.stroked_rectangle({417.1, 576, 576.2, 576});
  page.stroked_rectangle({79, 612, 576.2, 612});
  page.stroked_rectangle({417.6, 563.8, 417.6, 612.5});
  page.stroked_rectangle({482.4, 588, 576, 612});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "text \"Calendar year. Due Jan. 15, 2027\"\n"
                "field_region\n"
                "  field name=amount kind=text\n"
                "    field_key \"Amount of estimated tax you are paying by check or money order.\"\n"
                "    field_value \"\"\n",
                "the amount by the whole label, and the line over the cell stays a text");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-first-lines-test", "a label set around its blank names it with its first line",
      {verify_an_amount_is_named_by_the_whole_label_set_around_it});
}
