// How a page of a finished Document is read for the geometric keying
// (form_keying_page.h), and the parts of its fold that the keying seldom
// asks for on a small page, driven by a plan written by hand
// (form_keying_fold.h): a block that keeps the lines it did not give to
// keys, the blocks the fold must leave whole, and a list left without
// items.

#include <set>
#include <string>
#include <vector>

#include "form_keying/assign.h"
#include "form_keying/plan.h"
#include "form_keying_fold.h"
#include "form_keying_page.h"
#include "grparse/pdf_form_geometric.h"
#include "support/check.h"
#include "support/document_outline.h"
#include "support/form_page.h"

namespace {

using grparse::pdf_form::KeyingPage;
using grparse::pdf_form::read_keying_page;
using grparse_test::FormPage;
using grparse_test::outline;
using grparse_test::require;
using grparse_test::require_equal;
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;
namespace fk = grparse::form_keying;

std::string shown(const fk::Box& box) {
  return std::format("{} {} {} {}", box.l, box.t, box.r, box.b);
}

std::string cells_of(const fk::Region& region) {
  std::string text;
  for (const fk::TextCell& cell : region.cells) {
    text += std::format("[{}:{}]", cell.index, cell.text);
  }
  return text;
}

void verify_a_blocks_cells_are_its_printed_lines() {
  FormPage page;
  page.text("Heading", {72, 60, 200, 80}, docv1::DOC_ITEM_LABEL_SECTION_HEADER);
  // Two labels one under the other, then three words on one row.
  page.block({{"Name", {72, 100, 110, 112}},
              {"Phone", {72, 130, 110, 142}},
              {"Date", {72, 160, 96, 172}},
              {"of", {100, 160, 110, 172}},
              {"birth", {114, 160, 140, 172}}});
  // Printed on the page and in no item of the document.
  page.cell("margin", {20, 300, 60, 312});
  page.cell("   ", {72, 115, 110, 127});
  page.text("Scanned", {72, 400, 200, 412}, docv1::DOC_ITEM_LABEL_TEXT, false);

  const KeyingPage read = read_keying_page(
      page.document, {page.document, page.widgets.page_number}, page.widgets);

  require_equal(read.regions.size(), size_t{3}, "one region per text item");
  require(read.regions[0].label == fk::Label::kSectionHeader, "the heading keeps its label");
  require_equal(shown(read.regions[0].box), "72 60 200 80", "a region's box on the rendered page");
  require_equal(cells_of(read.regions[0]), "[0:Heading]", "an item placed whole is one line");
  require_equal(cells_of(read.regions[1]), "[1:Name][2:Phone][3:Date of birth]",
                "a block's cells are its printed lines, counted down the page; words of the "
                "page that are in no item go nowhere");
  require_equal(shown(read.regions[1].cells[2].box), "72 160 140 172",
                "a line's box closes around its words");
  require_equal(shown(read.regions[1].box), "72 100 140 172", "and the block's around its lines");
  require_equal(cells_of(read.regions[2]), "[4:Scanned]",
                "text only the document has is read where the document places it");
  require_equal(shown(read.regions[2].cells[0].box), "72 400 200 412", "in its own box");
  require_equal(read.refs[1], "#/texts/1", "each region names its item");
  require(read.rules.empty() && read.table_cells.empty(), "no table, no rules read");
}

// A page rastered at 144 DPI places each word on whole pixels; the lines
// are measured on the text layer's own boxes.
void verify_lines_are_measured_on_the_text_layer() {
  FormPage page(2.0);
  const std::string block = page.block({{"Total", {72, 100, 100, 112}}}, docv1::DOC_ITEM_LABEL_TEXT,
                                       false);
  page.cell("Total", {72.25, 100.25, 99.5, 111.75});
  // A form area the page layout left whole reads as a paragraph.
  page.base(block)->set_label(docv1::DOC_ITEM_LABEL_FORM);

  const KeyingPage read = read_keying_page(
      page.document, {page.document, page.widgets.page_number}, page.widgets);

  require_equal(read.regions.size(), size_t{1}, "one region");
  require(read.regions[0].label == fk::Label::kText, "a form area's text is a paragraph");
  require_equal(shown(read.regions[0].cells[0].box), "72.25 100.25 99.5 111.75",
                "the word's box is the backend's");
}

void verify_blocks_the_fold_leaves_whole_are_marked() {
  FormPage page;
  const std::string split = page.text("A paragraph a page break split", {72, 700, 400, 760});
  grparse_test::add_prov(page.base(split)->mutable_prov(), 2, 72, 60, 400, 90);
  const std::string code = grparse_test::add_code(&page.document, "#/body", "x = 1",
                                                  docv1::CODE_LANGUAGE_LABEL_PYTHON);
  auto* entry = page.document.mutable_texts(1)->mutable_code()->add_prov();
  entry->set_page_no(1);
  page.place(entry->mutable_bbox(), {72, 100, 200, 112});
  page.text("Elsewhere", {72, 60, 200, 80});
  page.base("#/texts/2")->mutable_prov(0)->set_page_no(2);
  page.text("Old key", {72, 200, 200, 212}, docv1::DOC_ITEM_LABEL_FIELD_KEY);

  const KeyingPage read = read_keying_page(
      page.document, {page.document, page.widgets.page_number}, page.widgets);

  require_equal(read.regions.size(), size_t{2},
                "an item on another page and a field's own text are not regions");
  require_equal(read.refs[0], split, "the split paragraph");
  require(read.regions[0].label == fk::Label::kOther, "is read without its label");
  require_equal(read.refs[1], code, "the code block");
  require(read.regions[1].label == fk::Label::kCode, "keeps its label");
  require(read.kept_whole == std::set<int>({0, 1}), "both are left whole");
}

void verify_tables_bring_their_cells_and_the_page_its_rules() {
  FormPage page(2.0);
  const int table = page.table({72, 100, 372, 160}, 2, 2);
  page.table_cell(table, "Item", 0, 0, {76, 108, 120, 120});
  page.table_cell(table, "Amount", 0, 1, {226, 108, 280, 120});
  page.table_cell(table, "Rent", 1, 0, {76, 138, 120, 150});
  page.stroked_rectangle({72, 100, 222, 130});
  // A filled bar two points high, and a filled block that is no rule.
  page.stroked_rectangle({72, 158, 372, 160});
  page.widgets.shapes.back().set_paint_mode(pdfv1::PATH_PAINT_MODE_FILL);
  page.stroked_rectangle({400, 100, 500, 200});
  page.widgets.shapes.back().set_paint_mode(pdfv1::PATH_PAINT_MODE_FILL);
  const std::string caption = grparse_test::add_owned_text(
      &page.document, "#/tables/0", docv1::DOC_ITEM_LABEL_CAPTION, "Table 1");
  page.place(grparse_test::add_prov(page.base(caption)->mutable_prov(), 1, 0, 0, 0, 0)
                 ->mutable_bbox(),
             {72, 84, 200, 96});
  grparse_test::add_picture(&page.document, "#/body", "");
  auto* picture = page.document.mutable_pictures(0)->add_prov();
  picture->set_page_no(1);
  page.place(picture->mutable_bbox(), {400, 300, 500, 400});
  page.field(pdfv1::FORM_FIELD_KIND_CHECK_BOX, "paid", {300, 136, 312, 148}, "Yes").set_flags(2);

  const KeyingPage read = read_keying_page(
      page.document, {page.document, page.widgets.page_number}, page.widgets);

  require_equal(read.regions.size(), size_t{3}, "the caption, the table, the picture");
  require(read.regions[0].label == fk::Label::kCaption, "text items come first");
  require_equal(read.regions[0].parent.value_or(-1), 1, "the caption is the table's child");
  require(read.regions[1].label == fk::Label::kTable, "then tables");
  require_equal(shown(read.regions[1].box), "72 100 372 160",
                "a raster page's boxes are read back in points");
  require(read.regions[2].label == fk::Label::kPicture, "then pictures");
  require(!read.regions[2].parent.has_value(), "a region of the page has no parent");
  const std::vector<fk::TableCell>& cells = read.table_cells.at(1);
  require_equal(cells.size(), size_t{3}, "the table's detected cells");
  require_equal(cells[1].text, "Amount", "with their text");
  require_equal(shown(*cells[1].box), "226 108 280 120", "their box");
  require_equal(std::format("{} {} {} {}", cells[2].start_row, cells[2].end_row,
                            cells[2].start_col, cells[2].end_col),
                "1 2 0 1", "and their place in the grid");
  require(read.table_cell_positions.at(1) == std::vector<int>({0, 1, 2}),
          "each keeps its position in the table's list");

  std::string rules;
  for (const fk::Box& rule : read.rules) rules += shown(rule) + "; ";
  require_equal(rules,
                "72 100 222 100; 222 100 222 130; 72 130 222 130; 72 100 72 130; "
                "72 158 372 160; ",
                "the four sides of the stroked rectangle, then the thin filled bar; a filled "
                "block is no rule");

  require_equal(read.widgets.size(), size_t{1}, "one widget");
  require_equal(shown(read.widgets[0].box), "300 136 312 148", "the widget's box");
  require(read.widgets[0].button, "a check box is a button");
  require_equal(read.widgets[0].text, "Yes", "its value");
  require_equal(read.widgets[0].field_name, "paid", "its name");
  require_equal(read.widgets[0].flags, 2u, "its flags");
}

// A block of three printed lines and the plan that takes the first two.
struct ThreeLines {
  ThreeLines() {
    block = page.block({{"Name", {72, 100, 110, 112}},
                        {"Phone", {72, 130, 110, 142}},
                        {"Office use only", {72, 160, 330, 172}}});
    page.base(block)->add_spans();
  }

  std::set<std::string> fold(const fk::Plan& plan) {
    const KeyingPage read = read_keying_page(
        page.document, {page.document, page.widgets.page_number}, page.widgets);
    const fk::Assignment assignment;
    const std::string engine = "grpc-pdfium";
    std::set<std::string> removed;
    require(!grparse::pdf_form::fold_keyed_page(
                 {page.widgets, read, assignment, plan, engine, &page.document}, &removed)
                 .has_value(),
            "there are no fields to place");
    return removed;
  }

  FormPage page;
  std::string block;
};

void verify_a_block_keeps_the_lines_it_did_not_give_to_keys() {
  ThreeLines lines;
  fk::Plan plan;
  plan.trimmed[0] = {0, 1};

  const std::set<std::string> removed = lines.fold(plan);

  require(removed.empty(), "a trimmed block stays");
  const docv1::TextItemBase& base = *lines.page.base(lines.block);
  require_equal(base.text(), "Office use only", "its text is the lines it kept");
  require_equal(base.orig(), "Office use only", "and so is its original text");
  require_equal(base.spans_size(), 0, "formatting runs of the old text are dropped");
  require_equal(base.prov_size(), 1, "one box on the page");
  const docv1::BoundingBox& box = base.prov(0).bbox();
  require_equal(std::format("{} {} {} {}", box.l(), box.t(), box.r(), box.b()),
                "72 160 330 172", "its box closes around them");
  require_equal(base.prov(0).charspan().end(), 15, "the box counts the kept text");
}

void verify_a_block_that_gave_everything_leaves() {
  ThreeLines lines;
  fk::Plan plan;
  plan.dropped = {0};
  require(lines.fold(plan) == std::set<std::string>({lines.block}),
          "the fold names the block for removal");
  require_equal(outline(lines.page.document), "text \"Name Phone Office use only\"\n",
                "and leaves the removal itself to its caller");
}

void verify_a_block_left_whole_is_neither_trimmed_nor_dropped() {
  for (const bool drop : {false, true}) {
    ThreeLines lines;
    // The block continues on the next page.
    grparse_test::add_prov(lines.page.base(lines.block)->mutable_prov(), 2, 72, 60, 330, 90);
    fk::Plan plan;
    if (drop) {
      plan.dropped = {0};
    } else {
      plan.trimmed[0] = {0, 1};
    }
    require(lines.fold(plan).empty(), "nothing is removed");
    require_equal(lines.page.base(lines.block)->text(), "Name Phone Office use only",
                  "the text stays as it was");
    require_equal(lines.page.base(lines.block)->prov_size(), 4,
                  "and so do its three pieces here and its part of the next page");
  }
}

void verify_a_split_paragraph_still_names_its_field() {
  FormPage page;
  const std::string split = page.text("Signature of applicant", {72, 700, 200, 712});
  grparse_test::add_prov(page.base(split)->mutable_prov(), 2, 72, 60, 400, 90);
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "signature", {210, 697, 500, 715});

  const std::vector<grparse::Warning> warnings =
      grparse::fold_pdf_form_widgets_geometric({page.widgets}, "grpc-pdfium", &page.document);

  require(warnings.empty(), "no warning");
  require_equal(outline(page.document),
                "text \"Signature of applicant\"\n"
                "field_region\n"
                "  field name=signature kind=text\n"
                "    field_key \"Signature of applicant\"\n"
                "    field_value \"\"\n",
                "the field takes the printed text as its key and the paragraph, which has "
                "more text on the next page, stays in the body");
}

void verify_a_list_that_gave_every_item_leaves() {
  FormPage page;
  const std::string list =
      grparse_test::add_group(&page.document, "#/body", docv1::GROUP_LABEL_LIST);
  page.text("Name", {72, 100, 110, 112}, docv1::DOC_ITEM_LABEL_LIST_ITEM, true, list);
  page.text("Phone", {72, 130, 110, 142}, docv1::DOC_ITEM_LABEL_LIST_ITEM, true, list);
  const std::string kept =
      grparse_test::add_group(&page.document, "#/body", docv1::GROUP_LABEL_LIST);
  page.text("Keep a copy for your records", {72, 300, 300, 312}, docv1::DOC_ITEM_LABEL_LIST_ITEM,
            true, kept);
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "name", {120, 97, 400, 115});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "phone", {120, 127, 400, 145});

  const std::vector<grparse::Warning> warnings =
      grparse::fold_pdf_form_widgets_geometric({page.widgets}, "grpc-pdfium", &page.document);

  require(warnings.empty(), "no warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=name kind=text\n"
                "    field_key \"Name\"\n"
                "    field_value \"\"\n"
                "  field name=phone kind=text\n"
                "    field_key \"Phone\"\n"
                "    field_value \"\"\n"
                "group\n"
                "  list_item \"Keep a copy for your records\"\n",
                "a list whose items all became keys is gone with them; the other list stays");
  require_equal(page.document.groups_size(), 1, "one group is left in the document");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-keying-page-test", "the page reader and the fold's hand-planned parts hold",
      {verify_a_blocks_cells_are_its_printed_lines,
       verify_lines_are_measured_on_the_text_layer,
       verify_blocks_the_fold_leaves_whole_are_marked,
       verify_tables_bring_their_cells_and_the_page_its_rules,
       verify_a_block_keeps_the_lines_it_did_not_give_to_keys,
       verify_a_block_that_gave_everything_leaves,
       verify_a_block_left_whole_is_neither_trimmed_nor_dropped,
       verify_a_split_paragraph_still_names_its_field,
       verify_a_list_that_gave_every_item_leaves});
}
