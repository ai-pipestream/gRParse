// A form page's text blocks settled before keying (form_page_blocks.h):
// which lines become blocks of their own, which join the block that covers
// most of them, and which items are left as they are. Each case states the
// body tree the step leaves (support/document_outline.h).

#include <format>
#include <set>
#include <string>

#include "document_tree_edit.h"
#include "form_keying_page.h"
#include "form_page_blocks.h"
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

// Settles the page's blocks; returns the items left without text.
std::set<std::string> settle(FormPage* page, bool words = true) {
  const grparse::pdf_form::PageSpace space = grparse::pdf_form::page_space(
      page->document, page->widgets.page_number, page->widgets.page_info);
  std::set<std::string> emptied;
  grparse::pdf_form::settle_page_blocks(
      &page->document, page->widgets.page_number, space,
      words ? PageWords(page->widgets.text_cells, space) : PageWords(),
      grparse::pdf_form::keying_widgets(page->widgets, space), &emptied);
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

  require(settle(&page).empty(), "no item is left without text");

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

void verify_a_line_belongs_to_the_block_that_covers_most_of_it() {
  FormPage page;
  const std::string list =
      grparse_test::add_group(&page.document, "#/body", docv1::GROUP_LABEL_LIST);
  // The page's order: 1 Wages, salaries . . 1a / Total / Amount you owe.
  const std::string item = page.block({{"1", {64, 100, 69, 112}},
                                       {"Wages,", {72, 100, 102, 112}},
                                       {"salaries", {106, 100, 146, 112}}},
                                      docv1::DOC_ITEM_LABEL_LIST_ITEM, true, list);
  page.base(item)->set_text("Wages, salaries");
  page.base(item)->add_spans();
  page.cell(". .", {150, 100, 160, 112});
  page.cell("1a", {164, 100, 174, 112});
  page.cell("Total", {72, 130, 97, 142});
  page.cell("Amount", {72, 160, 102, 172});
  const std::string area = page.block({{". .", {150, 100, 160, 112}},
                                       {"1a", {164, 100, 174, 112}},
                                       {"Total", {72, 130, 97, 142}},
                                       {"Amount", {72, 160, 102, 172}}},
                                      docv1::DOC_ITEM_LABEL_KEY_VALUE_REGION, false);
  const std::string paragraph =
      page.block({{"you", {106, 160, 121, 172}}, {"owe", {125, 160, 140, 172}}});

  require(settle(&page).empty(), "no item is left without text");

  require_equal(outline(page.document),
                "group\n"
                "  list_item \"Wages, salaries . . 1a\"\n"
                "text \"Total\"\n"
                "text \"Amount you owe\"\n",
                "the words an area has on a block's line are the block's");
  const docv1::TextItemBase& joined = *page.base(item);
  require_equal(joined.orig(), "1 Wages, salaries . . 1a", "the printed text grows too");
  require_equal(spans_of(joined), "0-1 2-8 9-17 18-21 22-24 ",
                "the added words span the end of the printed text");
  require_equal(joined.spans_size(), 1, "an item that only went on keeps its formatting runs");
  const docv1::TextItemBase& led = *page.base(paragraph);
  require_equal(led.orig(), "Amount you owe", "a word that leads a block's line comes first");
  require_equal(spans_of(led), "0-6 7-10 11-14 ", "and the paragraph's own spans move up");
  require_equal(page.base(area)->text(), "Total",
                "the line no block is on stays, in the area's place");
}

void verify_words_before_a_marker_join_the_item() {
  FormPage page;
  const std::string list =
      grparse_test::add_group(&page.document, "#/body", docv1::GROUP_LABEL_LIST);
  page.cell("Line", {40, 100, 60, 112});
  const std::string item = page.block({{"1", {64, 100, 69, 112}},
                                       {"Wages,", {72, 100, 102, 112}},
                                       {"salaries", {106, 100, 146, 112}}},
                                      docv1::DOC_ITEM_LABEL_LIST_ITEM, true, list);
  page.base(item)->set_text("Wages, salaries");
  page.base(item)->add_spans();
  const std::string area =
      page.block({{"Line", {40, 100, 60, 112}}}, docv1::DOC_ITEM_LABEL_FORM, false);

  const std::set<std::string> emptied = settle(&page);

  require(emptied == std::set<std::string>({area}), "the area gave its only line");
  const docv1::TextItemBase& joined = *page.base(item);
  require_equal(joined.orig(), "Line 1 Wages, salaries", "the line reads as printed");
  require_equal(joined.text(), "Line 1 Wages, salaries",
                "and the marker is no longer in front of it");
  require_equal(spans_of(joined), "0-4 5-6 7-13 14-22 ", "spans counted anew");
  require_equal(joined.spans_size(), 0, "formatting runs counted the text that was");
}

void verify_a_marker_stays_out_of_the_text() {
  FormPage page;
  const std::string list =
      grparse_test::add_group(&page.document, "#/body", docv1::GROUP_LABEL_LIST);
  // Two lines; the words an area has in the middle of the first are the item's.
  const std::string item = page.block({{"a", {64, 100, 69, 112}},
                                       {"Wages", {72, 100, 102, 112}},
                                       {"paid", {150, 100, 170, 112}},
                                       {"in", {64, 116, 72, 128}},
                                       {"cash", {76, 116, 96, 128}}},
                                      docv1::DOC_ITEM_LABEL_LIST_ITEM, false, list);
  page.base(item)->set_text("Wages paid in cash");
  page.cell("a", {64, 100, 69, 112});
  page.cell("Wages", {72, 100, 102, 112});
  page.cell("and", {106, 100, 121, 112});
  page.cell("tips", {125, 100, 146, 112});
  page.cell("paid", {150, 100, 170, 112});
  page.cell("in", {64, 116, 72, 128});
  page.cell("cash", {76, 116, 96, 128});
  const std::string area =
      page.block({{"and", {106, 100, 121, 112}}, {"tips", {125, 100, 146, 112}}},
                 docv1::DOC_ITEM_LABEL_FORM, false);

  const std::set<std::string> emptied = settle(&page);

  require(emptied == std::set<std::string>({area}), "the area gave its only line");
  const docv1::TextItemBase& joined = *page.base(item);
  require_equal(joined.orig(), "a Wages and tips paid in cash", "the lines in the page's order");
  require_equal(joined.text(), "Wages and tips paid in cash", "the text without the marker");
  require_equal(spans_of(joined), "0-1 2-7 8-11 12-16 17-21 22-24 25-29 ",
                "spans count the printed text");
}

void verify_an_area_that_gave_every_line_is_left_empty() {
  FormPage page;
  const std::string label = page.block({{"Amount", {72, 100, 102, 112}}});
  const std::string area =
      page.block({{"due", {106, 100, 121, 112}}}, docv1::DOC_ITEM_LABEL_FORM);

  const std::set<std::string> emptied = settle(&page);

  require(emptied == std::set<std::string>({area}), "the area is named for removal");
  require(page.base(area)->text().empty() && page.base(area)->prov().empty(),
          "and holds nothing any more");
  require_equal(page.base(label)->text(), "Amount due", "its line went to the block beside it");
  grparse::remove_text_items(&page.document, emptied);
  require_equal(outline(page.document), "text \"Amount due\"\n", "the caller removes it");
}

void verify_blocks_sharing_a_line_split_it_by_cover() {
  FormPage page;
  // One printed line; the label covers a fifth of it, the paragraph the rest.
  const std::string label = page.block({{"7", {72, 100, 80, 112}}});
  const std::string paragraph = page.block({{"Capital", {84, 100, 114, 112}},
                                            {"gain", {118, 100, 138, 112}},
                                            {"or", {142, 100, 152, 112}},
                                            {"(loss)", {156, 100, 186, 112}}});

  const std::set<std::string> emptied = settle(&page);

  require(emptied == std::set<std::string>({label}), "the smaller block gave its words");
  require_equal(page.base(paragraph)->orig(), "7 Capital gain or (loss)",
                "the line is the block's that covers most of it");
  require_equal(spans_of(*page.base(paragraph)), "0-1 2-9 10-14 15-17 18-24 ",
                "its words in the page's order");
}

void verify_a_line_no_block_covers_is_a_block_of_its_own() {
  FormPage page;
  // Six small blocks on one line: none has more than a fifth of it.
  std::vector<std::string> items;
  for (int at = 0; at < 6; ++at) {
    const double left = 72.0 + at * 24.0;
    items.push_back(page.block({{std::format("({})", at), {left, 100, left + 20.0, 112}}}));
  }

  const std::set<std::string> emptied = settle(&page);

  require_equal(emptied.size(), size_t{6}, "every block gave its words");
  grparse::remove_text_items(&page.document, emptied);
  require_equal(outline(page.document), "text \"(0) (1) (2) (3) (4) (5)\"\n",
                "the line is one paragraph, where its first word stood");
}

void verify_a_check_box_label_reaches_its_check_box() {
  FormPage page;
  // "Yes" beside its check box, and a long label after it on the same line
  // that the layout made another block. The line as a whole lies mostly in
  // the check box block once that reaches its box.
  const std::string yes = page.block({{"Yes", {130, 100, 146, 112}}},
                                     docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED);
  const std::string area =
      page.block({{"No", {150, 100, 162, 112}}}, docv1::DOC_ITEM_LABEL_FORM);
  page.field(pdfv1::FORM_FIELD_KIND_CHECK_BOX, "c1", {100, 100, 112, 112});

  const std::set<std::string> emptied = settle(&page);

  require(emptied == std::set<std::string>({area}), "the area gave its only line");
  require_equal(page.base(yes)->text(), "Yes No", "the check box block took the line");
  require(page.base(yes)->label() == docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED,
          "and is a check box block still");
}

void verify_a_paragraph_over_two_columns_takes_nothing_between() {
  FormPage page;
  // The left column ends with the first lines of a paragraph that goes on at
  // the top of the right column, above other paragraphs: a box around the
  // whole of it would hold them all.
  page.block({{"Left", {72, 100, 92, 112}}, {"column", {96, 100, 131, 112}}});
  page.block({{"Rounding", {72, 400, 117, 412}},
              {"off", {72, 416, 87, 428}},
              {"to", {330, 100, 340, 112}},
              {"dollars", {330, 116, 365, 128}}});
  page.block({{"Right", {330, 200, 355, 212}}, {"column", {359, 200, 394, 212}}});
  page.block({{"More", {330, 300, 355, 312}}});
  const std::string before = page.document.SerializeAsString();

  require(settle(&page).empty(), "no item is left without text");
  require(page.document.SerializeAsString() == before, "the document is as it was");
}

void verify_lines_join_nothing_without_the_pages_words() {
  FormPage page;
  page.block({{"Amount", {72, 100, 102, 112}}}, docv1::DOC_ITEM_LABEL_TEXT, false);
  page.block({{"due", {106, 100, 121, 112}}, {"Total", {72, 130, 97, 142}}},
             docv1::DOC_ITEM_LABEL_DOCUMENT_INDEX, false);

  require(settle(&page, false).empty(), "no item is left without text");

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
  // A paragraph whose provenance does not place its words.
  page.text("Sign here", {72, 340, 120, 352});
  const std::string before = page.document.SerializeAsString();

  require(settle(&page).empty(), "no item is left without text");
  require(page.document.SerializeAsString() == before, "the document is as it was");

  // An area of another page is not this page's to settle.
  FormPage second(1.0, 2);
  second.block({{"Name", {72, 100, 92, 112}}, {"Phone", {72, 130, 97, 142}}},
               docv1::DOC_ITEM_LABEL_FORM);
  second.widgets.page_number = 1;
  const std::string untouched = second.document.SerializeAsString();
  settle(&second);
  require(second.document.SerializeAsString() == untouched, "nor is an area of another page");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-page-blocks-test", "a form page's text blocks are settled line by line",
      {verify_an_area_becomes_its_lines,
       verify_a_line_belongs_to_the_block_that_covers_most_of_it,
       verify_words_before_a_marker_join_the_item,
       verify_a_marker_stays_out_of_the_text,
       verify_an_area_that_gave_every_line_is_left_empty,
       verify_blocks_sharing_a_line_split_it_by_cover,
       verify_a_line_no_block_covers_is_a_block_of_its_own,
       verify_a_check_box_label_reaches_its_check_box,
       verify_a_paragraph_over_two_columns_takes_nothing_between,
       verify_lines_join_nothing_without_the_pages_words,
       verify_other_items_are_left_as_they_are});
}
