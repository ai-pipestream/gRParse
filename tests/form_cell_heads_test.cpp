// A label in a ruled cell of its own over the cell it heads
// (form_cell_heads.h): which heads join the label under them and which stay
// what they are; and that the fold then names the field by both
// (pdf_form_geometric.h). Cases state the body tree that is left
// (support/document_outline.h).

#include <format>
#include <set>
#include <string>
#include <vector>

#include "document_tree_edit.h"
#include "form_cell_heads.h"
#include "form_keying_page.h"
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
using grparse_test::TopLeft;
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr auto kTextField = pdfv1::FORM_FIELD_KIND_TEXT;
constexpr auto kCheckBox = pdfv1::FORM_FIELD_KIND_CHECK_BOX;

// Joins the page's cell heads and removes the items left without text;
// returns those items.
std::set<std::string> join(FormPage* page) {
  const grparse::pdf_form::PageSpace space = grparse::pdf_form::page_space(
      page->document, page->widgets.page_number, page->widgets.page_info);
  std::set<std::string> emptied;
  grparse::pdf_form::join_cell_heads(
      &page->document, {page->document, page->widgets.page_number}, space,
      PageWords(page->widgets.text_cells, space),
      grparse::pdf_form::field_boxes(page->widgets, space),
      grparse::pdf_form::printed_rule_boxes(page->widgets, space), &emptied);
  grparse::remove_text_items(&page->document, emptied);
  return emptied;
}

// "start-end" of every provenance entry's span, in order.
std::string spans_of(const docv1::TextItemBase& base) {
  std::string all;
  for (const docv1::ProvenanceItem& entry : base.prov()) {
    all += std::format("{}-{} ", entry.charspan().start(), entry.charspan().end());
  }
  return all;
}

std::string runs_of(const docv1::TextItemBase& base) {
  std::string all;
  for (const docv1::InlineSpan& run : base.spans()) {
    all += std::format("{}-{} ", run.range().start(), run.range().end());
  }
  return all;
}

void add_run(docv1::TextItemBase* base, int start, int end) {
  docv1::InlineSpan* run = base->add_spans();
  run->mutable_range()->set_start(start);
  run->mutable_range()->set_end(end);
  run->set_font_family("Helvetica-Bold");
}

// The cell of a date: a head cell and under it the cell with the label and
// the field. Returns the head and the label.
struct Date {
  std::string head;
  std::string label;
};
Date date_cells(FormPage* page, double top = 194) {
  page->stroked_rectangle({36, top, 138, top + 12});
  page->stroked_rectangle({36, top + 12, 138, top + 42});
  Date date;
  date.head = page->block({{"Date", {42, top + 3, 58, top + 9}},
                           {"of", {61, top + 3, 67, top + 9}},
                           {"Rehire", {70, top + 3, 92, top + 9}}});
  date.label = page->block(
      {{"Date", {42, top + 15, 58, top + 21}}, {"(mm/dd/yyyy)", {61, top + 15, 101, top + 21}}});
  page->field(kTextField, "rehired", {42, top + 22, 129, top + 41});
  return date;
}

// A head cell over the cells of three fields, the box's top at `top` and
// its inner borders `shift` right of 336 and 516. `names` are the fields'.
void name_cells(FormPage* page, double top = 194, double shift = 0,
                const std::vector<std::string>& names = {"last", "first", "initial"}) {
  const double first = 336 + shift;
  const double initial = 516 + shift;
  page->stroked_rectangle({138, top, 576, top + 12});
  page->stroked_rectangle({138, top + 12, first, top + 42});
  page->stroked_rectangle({first, top + 12, initial, top + 42});
  page->stroked_rectangle({initial, top + 12, 576, top + 42});
  page->block({{"New", {140, top + 3, 154, top + 9}}, {"Name", {157, top + 3, 175, top + 9}}});
  page->block({{"Last", {144, top + 15, 158, top + 21}}, {"Name", {161, top + 15, 179, top + 21}}});
  page->field(kTextField, names[0], {144, top + 22, 335, top + 41});
  page->block(
      {{"First", {342, top + 15, 358, top + 21}}, {"Name", {361, top + 15, 379, top + 21}}});
  page->field(kTextField, names[1], {342, top + 22, 515, top + 41});
  page->block({{"Initial", {522, top + 15, 542, top + 21}}});
  page->field(kTextField, names[2], {522, top + 22, 575, top + 41});
}

void verify_a_head_over_one_cell_joins_its_label() {
  FormPage page;
  const Date date = date_cells(&page);
  add_run(page.base(date.head), 0, 14);
  add_run(page.base(date.label), 5, 17);

  require(join(&page) == std::set<std::string>({date.head}), "the head is named for removal");
  require_equal(outline(page.document), "text \"Date of Rehire Date (mm/dd/yyyy)\"\n",
                "the head is the first line of the label under it");
  const docv1::TextItemBase& label = page.document.texts(0).text().base();
  require_equal(spans_of(label), std::string("0-4 5-7 8-14 15-19 20-32 "),
                "the pieces of both span the joined text");
  require_equal(runs_of(label), std::string("0-14 20-32 "), "formatting runs move with it");
}

void verify_a_head_over_several_cells_stays() {
  FormPage page;
  name_cells(&page);
  const std::string before = page.document.SerializeAsString();
  require(join(&page).empty(), "nothing joined");
  require(page.document.SerializeAsString() == before, "the document is as it was");
}

void verify_cells_that_are_not_a_head_and_its_cell_stay() {
  {
    // A cell with its own field over a like cell: two labelled fields.
    FormPage page;
    page.stroked_rectangle({36, 100, 300, 130});
    page.stroked_rectangle({36, 130, 300, 160});
    page.block({{"Address", {42, 103, 72, 109}}});
    page.field(kTextField, "address", {42, 110, 295, 129});
    page.block({{"City", {42, 133, 56, 139}}});
    page.field(kTextField, "city", {42, 140, 295, 159});
    require(join(&page).empty(), "a cell that holds a field is no head");
  }
  {
    // The cell under the head has no field: two cells of text.
    FormPage page;
    page.stroked_rectangle({36, 194, 138, 206});
    page.stroked_rectangle({36, 206, 138, 236});
    page.block({{"Instructions", {42, 197, 90, 203}}});
    page.block({{"See", {42, 209, 56, 215}}, {"page", {59, 209, 75, 215}}});
    require(join(&page).empty(), "a cell of text alone takes no head");
  }
  {
    // The text of the lower cell is the label of a check box at its foot,
    // under a field that fills the cell.
    FormPage page;
    page.stroked_rectangle({264, 504, 576, 516});
    page.stroked_rectangle({264, 516, 576, 648});
    page.block({{"Additional", {267, 506, 307, 513}}, {"Information", {310, 506, 352, 513}}});
    page.field(kTextField, "information", {267, 517, 575, 633});
    page.field(kCheckBox, "alternative", {267, 635, 277, 645});
    page.block({{"Check", {281, 637, 303, 643}}, {"here", {306, 637, 322, 643}}},
               docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED);
    require(join(&page).empty(), "a check box label names its check box");
    // Nor a paragraph there: it does not start the cell.
    page.base("#/texts/1")->set_label(docv1::DOC_ITEM_LABEL_TEXT);
    require(join(&page).empty(), "nor does text far under the head start its cell");
  }
  {
    // A heading in a band over a cell.
    FormPage page;
    const Date date = date_cells(&page);
    page.base(date.head)->set_label(docv1::DOC_ITEM_LABEL_SECTION_HEADER);
    require(join(&page).empty(), "a heading stays a heading");
  }
  {
    // No rules around the two texts.
    FormPage page;
    page.block({{"Date", {42, 197, 58, 203}}, {"of", {61, 197, 67, 203}}});
    page.block({{"Date", {42, 209, 58, 215}}});
    page.field(kTextField, "rehired", {42, 216, 129, 235});
    require(join(&page).empty(), "nothing joins without printed cells");
  }
}

void verify_a_rule_of_another_box_bounds_nothing() {
  // The same box twice on the page, the inner borders of the first a hair
  // right of the second's: borders end with their box, so those of the
  // first do not run on through the head cell of the second and cut it to
  // the width of the cell under it.
  FormPage page;
  name_cells(&page, 194, 0.3);
  name_cells(&page, 380, 0, {"last 2", "first 2", "initial 2"});
  const std::string before = page.document.SerializeAsString();
  require(join(&page).empty(), "nothing joined in either box");
  require(page.document.SerializeAsString() == before, "the document is as it was");
}

void verify_the_field_is_named_by_the_head_and_its_label() {
  FormPage page;
  date_cells(&page);
  name_cells(&page);

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=rehired kind=text\n"
                "    field_key \"Date of Rehire Date (mm/dd/yyyy)\"\n"
                "    field_value \"\"\n"
                "text \"New Name\"\n"
                "field_region\n"
                "  field name=last kind=text\n"
                "    field_key \"Last Name\"\n"
                "    field_value \"\"\n"
                "  field name=first kind=text\n"
                "    field_key \"First Name\"\n"
                "    field_value \"\"\n"
                "  field name=initial kind=text\n"
                "    field_key \"Initial\"\n"
                "    field_value \"\"\n",
                "the date is named by its head and its label; the head over three cells "
                "stays a text and each name by its own label");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-cell-heads-test", "a head cell printed over one cell names that cell's field",
      {verify_a_head_over_one_cell_joins_its_label, verify_a_head_over_several_cells_stays,
       verify_cells_that_are_not_a_head_and_its_cell_stay,
       verify_a_rule_of_another_box_bounds_nothing,
       verify_the_field_is_named_by_the_head_and_its_label});
}
