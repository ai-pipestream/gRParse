// Form areas taken apart into their printed lines (form_area_lines.h):
// which lines become blocks of their own, which join the block they are
// printed on a line with, and which items are left as they are. Each case
// states the body tree the split leaves (support/document_outline.h).

#include <format>
#include <set>
#include <string>
#include <vector>

#include "document_tree_edit.h"
#include "form_area_lines.h"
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

// Splits the page's form areas; returns the items left without text.
std::set<std::string> split(FormPage* page, bool words = true) {
  const grparse::pdf_form::PageSpace space = grparse::pdf_form::page_space(
      page->document, page->widgets.page_number, page->widgets.page_info);
  std::set<std::string> emptied;
  grparse::pdf_form::split_form_areas(
      &page->document, {page->document, page->widgets.page_number}, space,
      words ? PageWords(page->widgets.text_cells, space) : PageWords(), &emptied);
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

void verify_an_area_becomes_its_lines() {
  FormPage page;
  page.text("Application", {72, 60, 200, 80}, docv1::DOC_ITEM_LABEL_SECTION_HEADER);
  const std::string area = page.block({{"Name", {72, 100, 92, 112}},
                                       {"Date", {72, 130, 92, 142}},
                                       {"of", {96, 130, 106, 142}},
                                       {"birth", {110, 130, 135, 142}},
                                       {"Phone", {72, 160, 97, 172}}},
                                      docv1::DOC_ITEM_LABEL_FORM);
  page.base(area)->set_label_raw("form");
  page.base(area)->add_spans();
  page.text("Sign and return this form.", {72, 200, 300, 212});

  require(split(&page).empty(), "no item is left without text");

  require_equal(outline(page.document),
                "section_header \"Application\"\n"
                "text \"Name\"\n"
                "text \"Date of birth\"\n"
                "text \"Phone\"\n"
                "text \"Sign and return this form.\"\n",
                "each line is a paragraph, in the area's place and order");
  const docv1::TextItemBase& first = *page.base(area);
  require_equal(first.text(), "Name", "the first line keeps the area's reference");
  require(!first.has_label_raw(), "without the area's own label");
  require_equal(first.spans_size(), 0, "or its formatting runs");
  require_equal(spans_of(first), "0-4 ", "its piece spans its text");
  const docv1::TextItemBase& second = *page.base("#/texts/3");
  require_equal(second.self_ref(), "#/texts/3", "the other lines are new items");
  require_equal(second.parent().ref(), "#/body", "under the area's parent");
  require_equal(second.orig(), "Date of birth", "printed as they read");
  require_equal(spans_of(second), "0-4 5-7 8-13 ", "each with its own words, spans counted anew");
  require_equal(second.prov(2).bbox().l(), 110.0, "and the words' boxes");
}

void verify_a_line_joins_the_block_it_is_printed_with() {
  FormPage page;
  const std::string list =
      grparse_test::add_group(&page.document, "#/body", docv1::GROUP_LABEL_LIST);
  // The page's order: Line 1 Wages, salaries tips / Total / Amount you owe.
  page.cell("Line", {40, 100, 60, 112});
  const std::string item = page.block({{"1", {64, 100, 69, 112}},
                                       {"Wages,", {72, 100, 102, 112}},
                                       {"salaries", {106, 100, 146, 112}}},
                                      docv1::DOC_ITEM_LABEL_LIST_ITEM, true, list);
  page.base(item)->set_text("Wages, salaries");
  page.cell("tips", {150, 100, 170, 112});
  page.cell("Total", {72, 130, 97, 142});
  page.cell("Amount", {72, 160, 102, 172});
  const std::string area = page.block({{"Line", {40, 100, 60, 112}},
                                       {"tips", {150, 100, 170, 112}},
                                       {"Total", {72, 130, 97, 142}},
                                       {"Amount", {72, 160, 102, 172}}},
                                      docv1::DOC_ITEM_LABEL_KEY_VALUE_REGION, false);
  const std::string paragraph =
      page.block({{"you", {106, 160, 121, 172}}, {"owe", {125, 160, 140, 172}}});

  require(split(&page).empty(), "no item is left without text");

  require_equal(outline(page.document),
                "group\n"
                "  list_item \"Wages, salaries tips\"\n"
                "text \"Line\"\n"
                "text \"Total\"\n"
                "text \"Amount you owe\"\n",
                "a line that goes on where a block stops, or leads into a paragraph, joins it");
  const docv1::TextItemBase& joined = *page.base(item);
  require_equal(joined.orig(), "1 Wages, salaries tips", "the printed text grows too");
  require_equal(spans_of(joined), "0-1 2-8 9-17 18-22 ",
                "the added words span the end of the printed text");
  const docv1::TextItemBase& led = *page.base(paragraph);
  require_equal(led.orig(), "Amount you owe", "a line that leads in comes first");
  require_equal(spans_of(led), "0-6 7-10 11-14 ", "and the paragraph's own spans move up");
  require_equal(page.base(area)->text(), "Line",
                "a numbered item takes nothing in front of its marker");
}

void verify_a_wrapped_label_stays_one_block() {
  // A label that runs to the end of the measure and goes on in the next
  // line, a leader that ends its line, and a short line under a short line.
  FormPage page;
  const std::string area =
      page.block({{"15", {36, 544, 44, 551}},
                  {"First", {57, 544, 75, 551}},
                  {"date", {78, 544, 93, 551}},
                  {"income", {480, 544, 510, 551}},
                  {"will", {513, 544, 526, 551}},
                  {"be", {529, 544, 538, 551}},
                  {"paid", {541, 544, 557, 551}},
                  {"to", {560, 544, 568, 551}},
                  {"nonresident", {57, 555, 100, 562}},
                  {"alien", {103, 555, 120, 562}},
                  {"Total", {57, 580, 77, 587}},
                  {"taxes", {80, 580, 100, 587}},
                  {"13", {560, 580, 568, 587}},
                  {"Overpayments", {57, 591, 110, 598}},
                  {"Name", {57, 620, 77, 627}},
                  {"Title", {57, 631, 75, 638}}},
                 docv1::DOC_ITEM_LABEL_FORM);
  page.base(area)->set_label_raw("form");
  // The text layer sets the page in lines; each gap inside a line is wide.
  const std::vector<int> line_of = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 2, 2, 2, 3, 4, 5};
  for (size_t at = 0; at < page.widgets.text_cells.size(); ++at) {
    page.widgets.text_cells[at].set_line(line_of[at]);
  }

  require(split(&page).empty(), "no item is left without text");

  require_equal(outline(page.document),
                "text \"15 First date income will be paid to nonresident alien\"\n"
                "text \"Total taxes 13\"\n"
                "text \"Overpayments\"\n"
                "text \"Name\"\n"
                "text \"Title\"\n",
                "the wrapped label is one block; a line that ends in its number is whole, and "
                "a short line is not gone on by the line under it");
  require_equal(spans_of(*grparse::text_base_of(page.document.texts(0))),
                std::string("0-2 3-8 9-13 14-20 21-25 26-28 29-33 34-36 37-48 49-54 "),
                "the pieces of both lines span the joined text");
}

void verify_an_area_that_gave_every_line_is_left_empty() {
  FormPage page;
  const std::string label = page.block({{"Amount", {72, 100, 102, 112}}});
  const std::string area =
      page.block({{"due", {106, 100, 121, 112}}}, docv1::DOC_ITEM_LABEL_FORM);

  const std::set<std::string> emptied = split(&page);

  require(emptied == std::set<std::string>({area}), "the area is named for removal");
  require(page.base(area)->text().empty() && page.base(area)->prov().empty(),
          "and holds nothing any more");
  require_equal(page.base(label)->text(), "Amount due", "its line went to the block beside it");
  grparse::remove_text_items(&page.document, emptied);
  require_equal(outline(page.document), "text \"Amount due\"\n", "the caller removes it");
}

void verify_lines_join_nothing_without_the_pages_words() {
  FormPage page;
  page.block({{"Amount", {72, 100, 102, 112}}}, docv1::DOC_ITEM_LABEL_TEXT, false);
  page.block({{"due", {106, 100, 121, 112}}, {"Total", {72, 130, 97, 142}}},
             docv1::DOC_ITEM_LABEL_DOCUMENT_INDEX, false);

  require(split(&page, false).empty(), "no item is left without text");

  require_equal(outline(page.document), "text \"Amount\"\ntext \"due\"\ntext \"Total\"\n",
                "the area is still read line by line, each line a block of its own");
}

void verify_other_items_are_left_as_they_are() {
  FormPage page;
  // A paragraph of two lines is no area.
  page.block({{"Name", {72, 100, 92, 112}}, {"Phone", {72, 130, 97, 142}}});
  // An area with text on the next page, one with a child, one inside a field.
  const std::string continued = page.block(
      {{"Part", {72, 160, 92, 172}}, {"one", {72, 190, 87, 202}}}, docv1::DOC_ITEM_LABEL_FORM);
  grparse_test::add_prov(page.base(continued)->mutable_prov(), 2, 72, 60, 200, 72);
  const std::string parent = page.block(
      {{"Part", {72, 220, 92, 232}}, {"two", {72, 250, 87, 262}}}, docv1::DOC_ITEM_LABEL_FORM);
  page.base(parent)->add_children()->set_ref("#/texts/0");
  const std::string keyed = page.block(
      {{"Part", {72, 280, 92, 292}}, {"three", {72, 310, 97, 322}}}, docv1::DOC_ITEM_LABEL_FORM);
  page.base(keyed)->mutable_parent()->set_ref("#/field_items/0");
  const std::string before = page.document.SerializeAsString();

  require(split(&page).empty(), "no item is left without text");
  require(page.document.SerializeAsString() == before, "the document is as it was");

  // An area of another page is not this page's to split.
  FormPage second(1.0, 2);
  second.block({{"Name", {72, 100, 92, 112}}, {"Phone", {72, 130, 97, 142}}},
               docv1::DOC_ITEM_LABEL_FORM);
  second.widgets.page_number = 1;
  const std::string untouched = second.document.SerializeAsString();
  split(&second);
  require(second.document.SerializeAsString() == untouched, "nor is an area of another page");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-area-lines-test", "form areas are taken apart into their lines",
      {verify_an_area_becomes_its_lines,
       verify_a_line_joins_the_block_it_is_printed_with,
       verify_a_wrapped_label_stays_one_block,
       verify_an_area_that_gave_every_line_is_left_empty,
       verify_lines_join_nothing_without_the_pages_words,
       verify_other_items_are_left_as_they_are});
}
