// A line the layout took for the page's footer and a leader of dots ties
// to its box, through the whole fold (pdf_form_geometric.h,
// form_keying::AssignOptions::leader_labels). Cases state the body tree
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
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr auto kTextField = pdfv1::FORM_FIELD_KIND_TEXT;

void verify_the_last_line_of_a_page_names_the_box_at_its_end() {
  // The last numbered line of a page, which the layout takes for a page
  // footer, the dots of its leader as the page's text has them, the number
  // of the line printed again before its box, and the page's real footer.
  FormPage page;
  page.text("47 Other expenses from the list above", {41.5, 724, 200, 731});
  page.field(kTextField, "other", {490.6, 720.5, 576, 731.5});
  page.text("48 Total other expenses. Enter here and on line 27b", {41.5, 736, 243.5, 743},
            docv1::DOC_ITEM_LABEL_PAGE_FOOTER, true, "#/furniture");
  for (double x = 252; x <= 444; x += 12) page.text(".", {x, 736.1, x + 2.2, 743});
  page.text(". 48", {456, 736, 483.2, 743});
  page.field(kTextField, "total", {490.6, 732.5, 576, 743.5});
  page.text("Schedule C (Form 1040) 2026", {470, 749, 576, 756}, docv1::DOC_ITEM_LABEL_PAGE_FOOTER,
            true, "#/furniture");

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  // The dots stay texts of the body, as every leader does.
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=other kind=text\n"
                "    field_key \"47 Other expenses from the list above\"\n"
                "    field_value \"\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "field_region\n"
                "  field name=total kind=text\n"
                "    field_key \"48 Total other expenses. Enter here and on line 27b\"\n"
                "    field_value \"\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \".\"\n"
                "text \". 48\"\n",
                "the box by the line its leader ends");
  require_equal(page.document.furniture().children_size(), 1,
                "the line is no longer page furniture, the page's footer still is");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-leader-labels-test", "the last line of a page names the box its leader runs to",
      {verify_the_last_line_of_a_page_names_the_box_at_its_end});
}
