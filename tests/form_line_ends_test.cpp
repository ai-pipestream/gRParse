// The end of a printed line that the layout made a block of its own
// (form_line_ends.h): which parts of a line join the block before them, and
// which stay apart because they belong to different fields; and that the
// fold keys a page with whole lines (pdf_form_geometric.h). Cases state the
// body tree that is left (support/document_outline.h).

#include <format>
#include <set>
#include <string>

#include "document_tree_edit.h"
#include "form_keying_page.h"
#include "form_line_ends.h"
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

// Joins the page's line ends and removes the items left without text;
// returns those items.
std::set<std::string> join(FormPage* page, bool words = true) {
  const grparse::pdf_form::PageSpace space = grparse::pdf_form::page_space(
      page->document, page->widgets.page_number, page->widgets.page_info);
  std::set<std::string> emptied;
  grparse::pdf_form::join_line_ends(
      &page->document, {page->document, page->widgets.page_number}, space,
      words ? PageWords(page->widgets.text_cells, space) : PageWords(),
      grparse::pdf_form::field_boxes(page->widgets, space), &emptied);
  return emptied;
}

// The backend set every word of the page on one printed line.
void one_line(FormPage* page) {
  for (pdfv1::TextCell& cell : page->widgets.text_cells) cell.set_line(0);
}

// "start-end" of every provenance entry's span, in order.
std::string spans_of(const docv1::TextItemBase& base) {
  std::string all;
  for (const docv1::ProvenanceItem& entry : base.prov()) {
    all += std::format("{}-{} ", entry.charspan().start(), entry.charspan().end());
  }
  return all;
}

void add_run(docv1::TextItemBase* base, int start, int end) {
  docv1::InlineSpan* run = base->add_spans();
  run->mutable_range()->set_start(start);
  run->mutable_range()->set_end(end);
  run->set_font_family("Helvetica-Bold");
}

void verify_the_label_at_the_end_of_a_line_joins_it() {
  FormPage page;
  // A numbered line, a dot leader's width of space, and the label of the
  // amount box at the right margin.
  const std::string line = page.block({{"Multiply", {72, 100, 112, 112}},
                                       {"by", {116, 100, 126, 112}},
                                       {"$2,200", {130, 100, 160, 112}}});
  const std::string amount =
      page.block({{"3(a)", {400, 100, 420, 112}}, {"$", {424, 100, 429, 112}}});
  one_line(&page);
  add_run(page.base(amount), 0, 4);
  page.field(kTextField, "amount", {432, 98, 540, 114});

  require(join(&page) == std::set<std::string>({amount}), "the label is named for removal");
  require(page.base(amount)->text().empty() && page.base(amount)->prov().empty() &&
              page.base(amount)->spans().empty(),
          "left without text, boxes or formatting runs");
  const docv1::TextItemBase& joined = *page.base(line);
  require_equal(joined.text(), "Multiply by $2,200 3(a) $", "the line reads to its end");
  require_equal(joined.orig(), "Multiply by $2,200 3(a) $", "as printed too");
  require_equal(spans_of(joined), "0-8 9-11 12-18 19-23 24-25 ",
                "the label's words span the end of the text");
  require_equal(joined.prov(3).bbox().l(), 400.0, "with their own boxes");
  require_equal(joined.spans_size(), 1, "the label's formatting run moves with it");
  require_equal(joined.spans(0).range().start(), 19, "to where its words now start");
  require_equal(joined.spans(0).range().end(), 23, "and stop");
  require_equal(joined.spans(0).font_family(), "Helvetica-Bold", "unchanged otherwise");

  grparse::remove_text_items(&page.document, {amount});
  require_equal(outline(page.document), "text \"Multiply by $2,200 3(a) $\"\n",
                "the caller removes the emptied item");
}

void verify_a_numbered_end_joins_with_its_marker() {
  FormPage page;
  // The head is a numbered item whose text leaves its marker out; so is the
  // end of the line, which the layout read as an item of its own.
  const std::string head =
      page.block({{"1", {64, 100, 69, 112}}, {"Wages", {72, 100, 102, 112}}},
                 docv1::DOC_ITEM_LABEL_LIST_ITEM);
  page.base(head)->set_text("Wages");
  const std::string end = page.block({{"1a", {400, 100, 410, 112}}, {"$", {414, 100, 419, 112}}},
                                     docv1::DOC_ITEM_LABEL_LIST_ITEM);
  page.base(end)->set_text("$");
  add_run(page.base(end), 0, 1);
  one_line(&page);

  require(join(&page) == std::set<std::string>({end}), "the end of the line joined");
  const docv1::TextItemBase& joined = *page.base(head);
  require_equal(joined.text(), "Wages 1a $", "the text takes the end as it is printed");
  require_equal(joined.orig(), "1 Wages 1a $", "and so does the printed text");
  require_equal(spans_of(joined), "0-1 2-7 8-10 11-12 ", "spans count the printed text");
  require_equal(joined.spans(0).range().start(), 9,
                "a run counts the text, past the end's own marker");
  require_equal(joined.spans(0).range().end(), 10, "one character long as it was");
}

void verify_every_part_of_a_line_joins_the_first() {
  FormPage page;
  const std::string first =
      page.block({{"Tax", {72, 100, 87, 112}}, {"liability:", {90, 100, 130, 112}}});
  const std::string second =
      page.block({{"Month", {200, 100, 228, 112}}, {"1", {231, 100, 236, 112}}});
  const std::string third = page.block({{"16a", {400, 100, 415, 112}}});
  // A block of two lines is no end of a line, wherever its first line is.
  const std::string paragraph = page.block({{"Enter", {440, 100, 465, 112}},
                                            {"the", {468, 100, 483, 112}},
                                            {"total", {72, 114, 97, 126}}});
  for (size_t at = 0; at < page.widgets.text_cells.size(); ++at) {
    page.widgets.text_cells[at].set_line(at < 7 ? 0 : 1);
  }

  require(join(&page) == std::set<std::string>({second, third}), "two parts joined");
  require_equal(page.base(first)->text(), "Tax liability: Month 1 16a",
                "each joins the part before it, in the line's order");
  require_equal(spans_of(*page.base(first)), "0-3 4-14 15-20 21-22 23-26 ", "spans in order");
  require_equal(page.base(paragraph)->text(), "Enter the total", "the paragraph is as it was");

  // The last line of a block is a line a part can join.
  const std::string after = page.block({{"7", {110, 114, 115, 126}}, {"$", {118, 114, 123, 126}}});
  page.widgets.text_cells[page.widgets.text_cells.size() - 2].set_line(1);
  page.widgets.text_cells.back().set_line(1);
  require(join(&page) == std::set<std::string>({after}), "the part after its last line joined");
  require_equal(page.base(paragraph)->text(), "Enter the total 7 $", "at its end");
}

void verify_parts_of_different_fields_stay_apart() {
  // A field between them on the line.
  FormPage between;
  between.block({{"Name", {72, 100, 97, 112}}});
  between.field(kTextField, "name", {100, 98, 200, 114});
  between.block({{"Date", {204, 100, 224, 112}}});
  between.field(kTextField, "date", {228, 98, 300, 114});
  one_line(&between);
  require(join(&between).empty(), "a field between two labels parts them");
  require_equal(outline(between.document), "text \"Name\"\ntext \"Date\"\n", "both stay");

  // Each over its own field.
  FormPage over;
  over.block({{"First", {72, 100, 94, 112}}, {"name", {97, 100, 120, 112}}});
  over.block({{"Last", {130, 100, 150, 112}}, {"name", {153, 100, 176, 112}}});
  over.field(kTextField, "first", {72, 114, 126, 130});
  over.field(kTextField, "last", {130, 114, 300, 130});
  one_line(&over);
  require(join(&over).empty(), "labels over different fields stay apart");

  // Each under its own field.
  FormPage under;
  under.field(kTextField, "city", {72, 84, 126, 98});
  under.field(kTextField, "state", {130, 84, 300, 98});
  under.block({{"City", {72, 100, 94, 112}}});
  under.block({{"State", {130, 100, 155, 112}}});
  one_line(&under);
  require(join(&under).empty(), "and labels under different fields");

  // One over a field, the next over none.
  FormPage beside;
  beside.block({{"Home", {72, 100, 97, 112}}, {"address", {100, 100, 135, 112}}});
  beside.block({{"Office", {300, 100, 328, 112}}, {"use", {331, 100, 346, 112}}});
  beside.field(kTextField, "address", {72, 114, 280, 130});
  one_line(&beside);
  require(join(&beside).empty(), "a label over a field takes no words that stand over none");

  // The words printed inside two boxes of a date.
  FormPage inside;
  inside.field(kTextField, "month", {72, 100, 100, 114});
  inside.field(kTextField, "day", {102, 100, 130, 114});
  inside.block({{"MM", {76, 102, 92, 112}}});
  inside.block({{"DD", {106, 102, 120, 112}}});
  one_line(&inside);
  require(join(&inside).empty(), "words printed inside different fields stay apart");
}

void verify_a_check_box_label_joins_nothing() {
  FormPage page;
  page.block({{"Filing", {72, 100, 100, 112}}, {"status", {103, 100, 133, 112}}});
  const std::string single = page.block({{"Single", {150, 100, 180, 112}}},
                                        docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED);
  page.block({{"Married", {200, 100, 238, 112}}});
  const std::string before = page.document.SerializeAsString();
  one_line(&page);

  require(join(&page).empty(), "nothing joined");
  require(page.document.SerializeAsString() == before,
          "a check box label is no end of another block's line, nothing joins it, and what "
          "comes after it on the line does not reach past it");
  require_equal(page.base(single)->text(), "Single", "the label is as it was");
}

void verify_other_items_are_left_as_they_are() {
  // Without the page's words no two blocks are known to share a line.
  FormPage blind;
  blind.block({{"Multiply", {72, 100, 112, 112}}}, docv1::DOC_ITEM_LABEL_TEXT, false);
  blind.block({{"3(a)", {116, 100, 136, 112}}}, docv1::DOC_ITEM_LABEL_TEXT, false);
  require(join(&blind, false).empty(), "nothing joins without the page's words");
  require(join(&blind).empty(), "or when the backend sent none for these");

  // Two lines of the page.
  FormPage lines;
  lines.block({{"Name", {72, 100, 97, 112}}});
  lines.block({{"Date", {72, 130, 92, 142}}});
  require(join(&lines).empty(), "blocks on different lines stay apart");

  // A heading is no end of a line; a caption is no block at all; an item
  // that goes on over the page break keeps to itself.
  FormPage page;
  page.block({{"Part", {72, 100, 92, 112}}});
  page.block({{"Totals", {96, 100, 126, 112}}}, docv1::DOC_ITEM_LABEL_SECTION_HEADER);
  page.block({{"Note", {72, 130, 92, 142}}}, docv1::DOC_ITEM_LABEL_CAPTION);
  page.block({{"here", {96, 130, 116, 142}}});
  page.block({{"See", {72, 160, 87, 172}}});
  const std::string split = page.block({{"page", {91, 160, 111, 172}}});
  grparse_test::add_prov(page.base(split)->mutable_prov(), 2, 0, 0, 10, 10);
  const std::string before = page.document.SerializeAsString();
  require(join(&page).empty(), "nothing joined");
  require(page.document.SerializeAsString() == before, "the document is as it was");

  // Nor is a block of another page.
  FormPage second(1.0, 2);
  second.block({{"Name", {72, 100, 97, 112}}});
  second.block({{"here", {100, 100, 120, 112}}});
  second.widgets.page_number = 1;
  const std::string untouched = second.document.SerializeAsString();
  join(&second);
  require(second.document.SerializeAsString() == untouched, "nor is a block of another page");
}

void verify_a_field_is_keyed_by_its_whole_line() {
  FormPage page;
  page.block({{"Multiply", {72, 100, 112, 112}},
              {"by", {116, 100, 126, 112}},
              {"$500", {130, 100, 150, 112}}});
  page.block({{"3(a)", {400, 100, 420, 112}}, {"$", {424, 100, 429, 112}}});
  page.field(kTextField, "children", {432, 97, 540, 115});
  page.block({{"Add", {72, 130, 90, 142}}, {"the", {93, 130, 108, 142}},
              {"amounts", {111, 130, 150, 142}}});
  page.block({{"4", {400, 130, 405, 142}}, {"$", {424, 130, 429, 142}}});
  page.field(kTextField, "total", {432, 127, 540, 145});
  for (size_t at = 0; at < page.widgets.text_cells.size(); ++at) {
    page.widgets.text_cells[at].set_line(at < 5 ? 0 : 1);
  }

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=children kind=text\n"
                "    field_key \"Multiply by $500 3(a) $\"\n"
                "    field_value \"\"\n"
                "  field name=total kind=text\n"
                "    field_key \"Add the amounts 4 $\"\n"
                "    field_value \"\"\n",
                "each amount box is named by its printed line from the start, and the line "
                "leaves the body whole");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-line-ends-test", "the parts of a printed line join unless they name different fields",
      {verify_the_label_at_the_end_of_a_line_joins_it,
       verify_a_numbered_end_joins_with_its_marker,
       verify_every_part_of_a_line_joins_the_first,
       verify_parts_of_different_fields_stay_apart,
       verify_a_check_box_label_joins_nothing,
       verify_other_items_are_left_as_they_are,
       verify_a_field_is_keyed_by_its_whole_line});
}
