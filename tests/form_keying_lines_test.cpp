// The printed lines of a text item (form_keying_lines.h): which pieces of an
// item are one line, in whose order, measured on whose boxes, and what a
// line says of the pieces it was made from.

#include <format>
#include <string>
#include <vector>

#include "form_keying_lines.h"
#include "pdf_form_items.h"
#include "support/check.h"
#include "support/form_page.h"

namespace {

using grparse::pdf_form::PageSpace;
using grparse::pdf_form::PageWords;
using grparse::pdf_form::PrintedLine;
using grparse_test::FormPage;
using grparse_test::require;
using grparse_test::require_equal;
namespace docv1 = ai::pipestream::document::v1;
namespace fk = grparse::form_keying;

PageSpace space_of(const FormPage& page) {
  return grparse::pdf_form::page_space(page.document, page.widgets.page_number,
                                       page.widgets.page_info);
}

// The lines of item `ref`, with the page's words or (`words` false) from the
// item's own pieces alone.
std::vector<PrintedLine> lines_of(FormPage& page, const std::string& ref, bool words = true) {
  const PageSpace space = space_of(page);
  const docv1::TextItemBase& base = *page.base(ref);
  return grparse::pdf_form::printed_lines(
      base.prov(), base.orig(), base.text(), page.widgets.page_number, space,
      words ? PageWords(page.widgets.text_cells, space) : PageWords());
}

std::string texts(const std::vector<PrintedLine>& lines) {
  std::string all;
  for (const PrintedLine& line : lines) all += "[" + line.text + "]";
  return all;
}

std::string shown(const fk::Box& box) {
  return std::format("{} {} {} {}", box.l, box.t, box.r, box.b);
}

void verify_the_space_between_two_pieces_decides() {
  FormPage page;
  // Characters five points wide: a space of up to twenty continues a line.
  const std::string row = page.block({{"Name", {72, 100, 92, 112}},
                                      {"of", {96, 100, 106, 112}},
                                      {"payer", {126, 100, 151, 112}},
                                      {"Amount", {172, 100, 202, 112}},
                                      // Set back over the word before it by more than a character.
                                      {"paid", {190, 100, 210, 112}},
                                      {"x", {208, 100, 213, 112}}});

  const std::vector<PrintedLine> lines = lines_of(page, row);

  require_equal(texts(lines), "[Name of payer][Amount][paid x]",
                "a space of four advances continues the line, a wider one and a step back "
                "of more than one advance start a new line");
  require_equal(shown(lines[0].box), "72 100 151 112", "a line's box closes around its pieces");
  require(lines[0].pieces == std::vector<int>({0, 1, 2}), "it names its pieces");
  require(lines[0].spans == std::vector<std::pair<int, int>>({{0, 4}, {5, 7}, {8, 13}}),
          "and the part of its text each covers");
  require(lines[2].pieces == std::vector<int>({4, 5}), "pieces are positions in the item's list");
}

void verify_a_leader_is_measured_by_its_own_dots() {
  FormPage page;
  // Dots two points wide and ten apart, five of their advances; the words
  // beside them have characters five points wide.
  const std::string leader = page.block({{"Wages", {72, 100, 97, 112}},
                                         {".", {107, 100, 109, 112}},
                                         {".", {119, 100, 121, 112}},
                                         {"1a", {124, 100, 134, 112}}});
  require_equal(texts(lines_of(page, leader)), "[Wages .][. 1a]",
                "the wider advance of two neighbours measures the space between them: ten "
                "points continue a word and do not continue a dot");
}

void verify_pieces_of_one_line_share_half_a_height() {
  FormPage page;
  const std::string block = page.block({{"Total", {72, 100, 97, 112}},
                                        // A raised note mark: all of it beside the word.
                                        {"2", {98, 98, 102, 104}},
                                        // The next row, a third of it beside the mark's line.
                                        {"due", {104, 108, 119, 120}}});
  require_equal(texts(lines_of(page, block)), "[Total 2][due]",
                "a piece is on the line when half of the lower of the two is beside the other");
}

void verify_spans_count_code_points_of_the_printed_text() {
  FormPage page;
  const std::string item = page.block({{"•", {72, 100, 76, 112}},
                                       {"Señor", {80, 100, 105, 112}},
                                       {"Nº", {72, 130, 82, 142}}},
                                      docv1::DOC_ITEM_LABEL_LIST_ITEM);
  // The text without its marker is shorter than what the spans count.
  page.base(item)->set_text("Señor Nº");

  const std::vector<PrintedLine> lines = lines_of(page, item);

  require_equal(texts(lines), "[• Señor][Nº]", "pieces are cut from the text as printed");
  require(lines[0].spans == std::vector<std::pair<int, int>>({{0, 1}, {2, 7}}),
          "a line's spans count characters, not bytes");

  // An item that keeps no printed text is cut from its text.
  FormPage plain;
  const std::string label = plain.block({{"Señor", {80, 100, 105, 112}}});
  plain.base(label)->clear_orig();
  require_equal(texts(lines_of(plain, label)), "[Señor]",
                "the text serves when there is no other");
  // Spans that fit the text and not the printed text.
  plain.base(label)->set_orig("Se");
  require_equal(texts(lines_of(plain, label)), "[Señor]", "and when the spans only fit the text");
}

void verify_an_item_placed_whole_is_one_line() {
  FormPage page;
  const std::string item = page.text("Sign and return", {72, 100, 200, 112});
  grparse_test::add_prov(page.base(item)->mutable_prov(), 1, 72, 114, 150, 126);
  // An entry without area, and one on another page.
  grparse_test::add_prov(page.base(item)->mutable_prov(), 1, 72, 130, 72, 142);
  grparse_test::add_prov(page.base(item)->mutable_prov(), 2, 72, 60, 150, 72);

  const std::vector<PrintedLine> lines = lines_of(page, item);

  require_equal(texts(lines), "[Sign and return]", "entries that span no text: the whole text");
  require_equal(shown(lines[0].box), "72 100 200 126", "in the box around its entries here");
  require(lines[0].pieces == std::vector<int>({0, 1}), "the entries with a box on this page");
  require(lines[0].spans.empty(), "which cover no part of it each");
  require_equal(lines[0].page_line, -1, "and are on no line of the page's words");

  fk::Box box;
  require(grparse::pdf_form::box_on_page(page.base(item)->prov(), 2, space_of(page), &box),
          "the item has a box on its other page");
  require_equal(shown(box), "72 60 150 72", "its own");
  require(!grparse::pdf_form::box_on_page(page.base(item)->prov(), 3, space_of(page), &box),
          "and none on a page it is not on");
  require(lines_of(page, page.text("   ", {72, 300, 100, 312})).empty(), "blank text has no line");
}

void verify_lines_follow_the_order_the_page_was_set_in() {
  FormPage page;
  // The item lists its pieces row by row; the page set "note" last, after
  // the row below.
  const std::string item = page.block({{"Name", {72, 100, 92, 112}},
                                       {"here", {96, 100, 116, 112}},
                                       {"note", {122, 100, 142, 112}},
                                       {"Phone", {72, 130, 97, 142}}},
                                      docv1::DOC_ITEM_LABEL_TEXT, false);
  page.cell("Name", {72, 100, 92, 112});
  page.cell("here", {96, 100, 116, 112});
  page.cell("Phone", {72, 130, 97, 142});
  page.cell("note", {122, 100, 142, 112});
  // An item that lists two words of a line the other way round.
  const std::string turned = page.block({{"owe", {96, 200, 111, 212}}, {"you", {72, 200, 87, 212}}},
                                        docv1::DOC_ITEM_LABEL_TEXT, false);
  page.cell("you", {72, 200, 87, 212});
  page.cell("owe", {96, 200, 111, 212});

  const std::vector<PrintedLine> lines = lines_of(page, item);

  require_equal(texts(lines), "[Name here][note][Phone]",
                "words are joined in the page's order, lines come as the item reaches them");
  require_equal(std::format("{} {} {}", lines[0].page_line, lines[0].first_word,
                            lines[0].last_word),
                "0 0 1", "a line names its line of the page and its first and last word there");
  require_equal(std::format("{} {} {}", lines[1].page_line, lines[1].first_word,
                            lines[1].last_word),
                "2 3 3", "the late word is a line of its own");
  require_equal(texts(lines_of(page, item, false)), "[Name here note][Phone]",
                "without the page's words the item's own order is all there is");

  const std::vector<PrintedLine> swapped = lines_of(page, turned);
  require_equal(texts(swapped), "[you owe]", "a line reads in the page's order");
  require(swapped[0].pieces == std::vector<int>({1, 0}), "whatever order the item lists it in");
  require_equal(texts(lines_of(page, turned, false)), "[owe][you]",
                "which is the only order there is without the page's words");
}

void verify_a_piece_is_measured_on_its_word_of_the_page() {
  // A page rastered at 144 DPI: the document places words on whole pixels.
  FormPage page(2.0);
  const std::string item = page.block({{"Yes", {72, 100, 90, 112}},
                                       {"Yes", {172, 100, 190, 112}},
                                       {"stamp", {300, 100, 330, 112}}},
                                      docv1::DOC_ITEM_LABEL_TEXT, false);
  page.cell("Yes", {171.75, 100.25, 189.5, 111.75});
  page.cell("Yes", {72.25, 100.25, 89.5, 111.75});
  // The same text far from where the document has it.
  page.cell("stamp", {300, 300, 330, 312});

  const std::vector<PrintedLine> lines = lines_of(page, item);

  require_equal(texts(lines), "[Yes][Yes][stamp]", "three lines");
  require_equal(shown(lines[0].box), "72.25 100.25 89.5 111.75",
                "a piece takes the box of the page's word that lies on it");
  require_equal(lines[0].first_word, 1, "the nearer of two words with the same text");
  require_equal(shown(lines[1].box), "171.75 100.25 189.5 111.75", "each piece its own");
  require_equal(shown(lines[2].box), "300 100 330 112",
                "a piece no word of the page lies on keeps the document's box");
  require_equal(lines[2].page_line, -1, "and is on no line of the page's words");

  const PageSpace space = space_of(page);
  const fk::Box box{72.25, 100.25, 89.5, 111.75};
  const docv1::BoundingBox placed = grparse::pdf_form::document_box(box, space);
  require_equal(std::format("{} {} {} {}", placed.l(), placed.t(), placed.r(), placed.b()),
                "144.5 200.5 179 223.5", "a box of the rendered page in the document's units");
  require_equal(shown(grparse::pdf_form::keying_box(placed, space)), shown(box), "and back");
}

void verify_a_line_is_cut_where_another_blocks_words_lie() {
  FormPage page;
  // One line of the page: "Line 1 Wages tips". The item has its two ends.
  const std::string item =
      page.block({{"Line", {40, 100, 60, 112}}, {"tips", {110, 100, 130, 112}}},
                 docv1::DOC_ITEM_LABEL_TEXT, false);
  page.cell("Line", {40, 100, 60, 112});
  page.cell("1", {64, 100, 69, 112});
  page.cell("Wages", {72, 100, 97, 112});
  page.cell("tips", {110, 100, 130, 112});

  const std::vector<PrintedLine> lines = lines_of(page, item);

  require_equal(texts(lines), "[Line][tips]", "the item's words on either side are two lines");
  require_equal(lines[0].page_line, lines[1].page_line, "of one line of the page");
  require_equal(lines[1].first_word, 3, "each with its own place on it");
}

void verify_recognized_pieces_do_not_join_a_line_of_the_page() {
  FormPage page;
  const std::string item = page.block({{"Name", {72, 100, 92, 112}},
                                       {"stamped", {96, 100, 131, 112}},
                                       {"here", {135, 100, 155, 112}}},
                                      docv1::DOC_ITEM_LABEL_TEXT, false);
  page.cell("Name", {72, 100, 92, 112});
  require_equal(texts(lines_of(page, item)), "[Name][stamped here]",
                "pieces the page has no word for are joined among themselves");
}

}  // namespace

void verify_the_backends_own_lines_are_taken_as_they_are() {
  FormPage page;
  // By their boxes the first dot would continue "Wages" and "1a" the last
  // dot; the backend, which saw the characters, set each apart.
  const std::string leader = page.block({{"Wages", {72, 100, 97, 112}},
                                         {".", {107, 100, 109, 112}},
                                         {".", {119, 100, 121, 112}},
                                         {"1a", {124, 100, 134, 112}}});
  // And two words a column apart that it set on one line.
  const std::string row = page.block({{"Name", {72, 200, 92, 212}}, {"Date", {300, 200, 320, 212}}});
  const std::vector<uint32_t> numbers = {0, 1, 2, 3, 7, 7};
  for (size_t at = 0; at < numbers.size(); ++at) page.widgets.text_cells[at].set_line(numbers[at]);

  require_equal(texts(lines_of(page, leader)), "[Wages][.][.][1a]",
                "cells the backend numbered apart are lines of their own");
  require_equal(texts(lines_of(page, row)), "[Name Date]",
                "cells it gave one number are one line, however far apart");

  // A cell without a number is placed by its box against the cell before,
  // on purpose where the contract would end the line there (see
  // PageWords).
  page.widgets.text_cells[1].clear_line();
  require_equal(texts(lines_of(page, leader)), "[Wages .][.][1a]",
                "a cell the backend did not number goes by the space before it");
}

void verify_the_head_of_form_1040_is_one_line() {
  FormPage page;
  // The head of Form 1040 as the PDFium backend sends it: "Form", set small
  // beside the large "1040", comes without a line number or font measures;
  // the words after it are numbered. By the contract "Form" would be a line
  // of its own and follow the number in the body; by the space before
  // "1040" it starts the line, as printed.
  const std::string head = page.block({{"Form", {34.93, 27.66, 43.1, 44}},
                                       {"1040", {43.2, 20.61, 90.84, 49.46}},
                                       {"U.S.", {97.6, 33.02, 119.92, 47.23}}});
  page.widgets.text_cells[1].set_line(0);
  page.widgets.text_cells[2].set_line(0);
  require_equal(texts(lines_of(page, head)), "[Form 1040 U.S.]",
                "the word the backend did not number starts the line it is printed on");
}

void verify_a_word_is_measured_from_its_capitals() {
  FormPage page;
  const std::string word = page.block({{"Total", {72, 100, 102, 114}}});
  auto* cell = &page.widgets.text_cells[0];
  // The page is 792 high: the box reaches from 678 to 692 on the page, the
  // baseline is 3 above its bottom, and the capitals are three quarters of
  // the ascent high.
  cell->set_baseline(681);
  cell->set_ascent(11);
  cell->set_descent(-3);
  cell->set_cap_height(8.25);

  require_equal(shown(lines_of(page, word)[0].box), "72 102.75 102 113.25",
                "from the capital height down to the same share of the descent");

  cell->clear_cap_height();
  require_equal(shown(lines_of(page, word)[0].box), "72 100 102 114",
                "a font without a capital height keeps the word's own box");
  cell->set_cap_height(8.25);
  cell->clear_baseline();
  require_equal(shown(lines_of(page, word)[0].box), "72 100 102 114",
                "and so does a word without a baseline");
}

int main() {
  return grparse_test::run_test_main(
      "form-keying-lines-test", "printed lines hold",
      {verify_the_space_between_two_pieces_decides,
       verify_a_leader_is_measured_by_its_own_dots,
       verify_pieces_of_one_line_share_half_a_height,
       verify_spans_count_code_points_of_the_printed_text,
       verify_an_item_placed_whole_is_one_line,
       verify_lines_follow_the_order_the_page_was_set_in,
       verify_a_piece_is_measured_on_its_word_of_the_page,
       verify_a_line_is_cut_where_another_blocks_words_lie,
       verify_recognized_pieces_do_not_join_a_line_of_the_page,
       verify_the_backends_own_lines_are_taken_as_they_are,
       verify_the_head_of_form_1040_is_one_line,
       verify_a_word_is_measured_from_its_capitals});
}
