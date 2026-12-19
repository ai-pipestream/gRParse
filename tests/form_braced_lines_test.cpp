// Lines that a brace joins (form_braced_lines.h): which blocks beside a
// tall brace join the block the brace is in and which stay; and that the
// fold then names the field at the end of the row by the whole list
// (pdf_form_geometric.h). Cases state the body tree that is left
// (support/document_outline.h).

#include <set>
#include <string>
#include <vector>

#include "document_tree_edit.h"
#include "form_braced_lines.h"
#include "grparse/pdf_form_geometric.h"
#include "pdf_form_items.h"
#include "support/check.h"
#include "support/document_outline.h"
#include "support/form_page.h"

namespace {

using grparse::pdf_form::PageWords;
using grparse_test::FormPage;
using grparse_test::outline;
using grparse_test::require;
using grparse_test::require_equal;
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr auto kTextField = pdfv1::FORM_FIELD_KIND_TEXT;

// Joins the page's braced lines and removes the items left without text;
// returns those items.
std::set<std::string> join(FormPage* page) {
  const grparse::pdf_form::PageSpace space = grparse::pdf_form::page_space(
      page->document, page->widgets.page_number, page->widgets.page_info);
  std::set<std::string> emptied;
  grparse::pdf_form::join_braced_lines(&page->document,
                                       {page->document, page->widgets.page_number}, space,
                                       PageWords(page->widgets.text_cells, space), &emptied);
  grparse::remove_text_items(&page->document, emptied);
  return emptied;
}

// A worksheet line with three amounts beside a brace: the line's number
// and "Enter:" on the middle row, the brace over all three, the first
// amount on one line of the text layer with them, the other two amounts as
// blocks of their own (`second` with the label given), then the closing
// brace with its leader and the label of the amount box.
struct Row {
  std::string lead;
  std::string second;
  std::string third;
};
Row braced_row(FormPage* page, double brace_top = 470, double brace_bottom = 502,
               docv1::DocItemLabel second = docv1::DOC_ITEM_LABEL_LIST_ITEM) {
  Row row;
  row.lead = page->block({{"9", {45, 483, 50, 491}},
                          {"Enter:", {65, 483, 90, 491}},
                          {"{", {96, brace_top, 104, brace_bottom}},
                          {"•", {108, 471, 112, 479}},
                          {"$768,700", {116, 471, 150, 479}},
                          {"if", {153, 471, 159, 479}},
                          {"married", {162, 471, 192, 479}}});
  row.second = page->block({{"•", {108, 483, 112, 491}},
                            {"$640,600", {116, 483, 150, 491}},
                            {"if", {153, 483, 159, 491}},
                            {"single", {162, 483, 186, 491}}},
                           second);
  row.third = page->block({{"•", {108, 495, 112, 503}},
                           {"$384,350", {116, 495, 150, 503}},
                           {"if", {153, 495, 159, 503}},
                           {"separate", {162, 495, 196, 503}}});
  page->block(
      {{"}", {406, 470, 414, 502}}, {".", {430, 483, 432, 491}}, {".", {442, 483, 444, 491}}});
  page->block({{"9", {490, 483, 495, 491}}, {"$", {504, 483, 509, 491}}});
  // The text layer sets the lead on one line and each other block on its own.
  const std::vector<int> line_of = {0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4};
  for (size_t at = 0; at < page->widgets.text_cells.size(); ++at) {
    page->widgets.text_cells[at].set_line(line_of[at]);
  }
  return row;
}

void verify_the_lines_beside_a_brace_join_its_block() {
  FormPage page;
  const Row row = braced_row(&page);

  require(join(&page) == std::set<std::string>({row.second, row.third}),
          "the two amounts are named for removal");
  require_equal(outline(page.document),
                "text \"9 Enter: { • $768,700 if married • $640,600 if single • $384,350 if "
                "separate\"\n"
                "text \"} . .\"\n"
                "text \"9 $\"\n",
                "the amounts beside the brace are one text with what leads into it, top line "
                "first; what stands after the closing brace is not part of the list");
}

void verify_lines_no_brace_spans_stay() {
  {
    // A brace no taller than the words of its line is a character of the
    // text.
    FormPage page;
    braced_row(&page, 483, 491);
    const std::string before = page.document.SerializeAsString();
    require(join(&page).empty(), "nothing joined");
    require(page.document.SerializeAsString() == before, "a brace of one line joins nothing");
  }
  {
    // The brace spans the first two rows only.
    FormPage page;
    const Row row = braced_row(&page, 470, 492);
    require(join(&page) == std::set<std::string>({row.second}),
            "the line under the brace's foot stays");
  }
  {
    // A check box label beside the brace names its check box.
    FormPage page;
    const Row row = braced_row(&page, 470, 502, docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED);
    require(join(&page) == std::set<std::string>({row.third}), "a check box label stays");
  }
  {
    // A heading beside the brace stays a heading.
    FormPage page;
    const Row row = braced_row(&page, 470, 502, docv1::DOC_ITEM_LABEL_SECTION_HEADER);
    require(join(&page) == std::set<std::string>({row.third}), "a heading stays");
  }
}

void verify_the_field_is_named_by_the_whole_list() {
  FormPage page;
  braced_row(&page);
  page.field(kTextField, "amount", {512, 481, 576, 493});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=amount kind=text\n"
                "    field_key \"9 Enter: { • $768,700 if married • $640,600 if single • "
                "$384,350 if separate\"\n"
                "    field_value \"\"\n"
                "text \"} . .\"\n"
                "text \"9 $\"\n",
                "the amount box is named by the line with all three amounts");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-braced-lines-test", "the lines beside a tall brace are one text",
      {verify_the_lines_beside_a_brace_join_its_block, verify_lines_no_brace_spans_stay,
       verify_the_field_is_named_by_the_whole_list});
}
