// A block that goes on under the end of a label (form_leader_ends.h):
// where a dot leader reaches a field the block is cut, and where it does
// not the block stays whole; and that the fold then names the fields of
// the line by its label alone (pdf_form_geometric.h). Cases state the body
// tree that is left (support/document_outline.h).

#include <format>
#include <string>
#include <vector>

#include "form_keying_page.h"
#include "form_leader_ends.h"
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
using Pieces = std::vector<FormPage::Piece>;
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr auto kTextField = pdfv1::FORM_FIELD_KIND_TEXT;
constexpr auto kCheckBox = pdfv1::FORM_FIELD_KIND_CHECK_BOX;
constexpr auto kOption = docv1::DOC_ITEM_LABEL_CHECKBOX_UNSELECTED;

void cut(FormPage* page) {
  const grparse::pdf_form::PageSpace space = grparse::pdf_form::page_space(
      page->document, page->widgets.page_number, page->widgets.page_info);
  grparse::pdf_form::cut_leader_ends(&page->document,
                                       {page->document, page->widgets.page_number}, space,
                                     PageWords(page->widgets.text_cells, space),
                                     grparse::pdf_form::field_boxes(page->widgets, space));
}

// "start-end" of every provenance entry's span, in order.
std::string spans_of(const docv1::TextItemBase& base) {
  std::string all;
  for (const docv1::ProvenanceItem& entry : base.prov()) {
    all += std::format("{}-{} ", entry.charspan().start(), entry.charspan().end());
  }
  return all;
}

// "start-end" of every formatting run, in order.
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

// The label of an option, a leader of `dots` dots after it, and a note of
// two lines under it, as one block.
Pieces option_with_note(int dots) {
  Pieces pieces = {{"LLC.", {86, 195, 102, 201}},
                   {"Enter", {105, 195, 123, 201}},
                   {"the", {126, 195, 136, 201}},
                   {"code", {139, 195, 155, 201}}};
  for (int dot = 0; dot < dots; ++dot) {
    const double left = 372 + 12 * (4 - dots + dot);
    pieces.push_back({".", {left, 195, left + 2, 201}});
  }
  pieces.push_back({"Note:", {86, 205, 104, 211}});
  pieces.push_back({"Check", {107, 205, 127, 211}});
  pieces.push_back({"the", {130, 205, 140, 211}});
  pieces.push_back({"box", {143, 205, 155, 211}});
  pieces.push_back({"above.", {86, 213, 108, 219}});
  return pieces;
}

void verify_a_block_is_cut_where_its_leader_reaches_a_field() {
  FormPage page;
  const std::string block = page.block(option_with_note(4), kOption);
  add_run(page.base(block), 0, 4);
  add_run(page.base(block), 28, 33);
  page.field(kCheckBox, "llc", {73, 193.5, 81, 201.5});
  page.field(kTextField, "code", {417.6, 192, 446.4, 203});

  cut(&page);

  require_equal(outline(page.document),
                "checkbox_unselected \"LLC. Enter the code . . . .\"\n"
                "text \"Note: Check the box above.\"\n",
                "the label ends with its leader, and the note is a text after it");
  const docv1::TextItemBase& label = *page.base(block);
  const docv1::TextItemBase& note = page.document.texts(1).text().base();
  require_equal(spans_of(label), std::string("0-4 5-10 11-14 15-19 20-21 22-23 24-25 26-27 "),
                "the label keeps its pieces");
  require_equal(spans_of(note), std::string("0-5 6-11 12-15 16-19 20-26 "),
                "the note's pieces span its own text");
  require_equal(runs_of(label), std::string("0-4 "), "the label keeps the run in it");
  require_equal(runs_of(note), std::string("0-5 "), "and the note the run in it, counted anew");
  require_equal(note.parent().ref(), label.parent().ref(), "under the same parent");
}

void verify_a_block_stays_whole_without_a_leader_to_a_field() {
  const std::string whole =
      "checkbox_unselected \"LLC. Enter the code . . . . Note: Check the box above.\"\n";
  {
    // No field after the leader.
    FormPage page;
    page.block(option_with_note(4), kOption);
    page.field(kCheckBox, "llc", {73, 193.5, 81, 201.5});
    cut(&page);
    require_equal(outline(page.document), whole, "a leader that reaches no field ends nothing");
  }
  {
    // The field stands farther than three line heights after the last dot.
    FormPage page;
    page.block(option_with_note(4), kOption);
    page.field(kTextField, "code", {440, 192, 500, 203});
    cut(&page);
    require_equal(outline(page.document), whole, "nor one whose field is far from it");
  }
  {
    // The field is on the note's line, not on the leader's.
    FormPage page;
    page.block(option_with_note(4), kOption);
    page.field(kTextField, "code", {417.6, 203, 446.4, 213});
    cut(&page);
    require_equal(outline(page.document), whole, "nor one whose field is on another line");
  }
  {
    // The end of a sentence before a field is no leader.
    FormPage page;
    page.block(option_with_note(1), kOption);
    page.field(kTextField, "code", {417.6, 192, 446.4, 203});
    cut(&page);
    require_equal(outline(page.document),
                  "checkbox_unselected \"LLC. Enter the code . Note: Check the box above.\"\n",
                  "one dot is the end of a sentence");
  }
  {
    // The leader ends the block: nothing is printed under it.
    FormPage page;
    Pieces pieces = option_with_note(4);
    pieces.resize(8);
    page.block(pieces, kOption);
    page.field(kTextField, "code", {417.6, 192, 446.4, 203});
    cut(&page);
    require_equal(outline(page.document), "checkbox_unselected \"LLC. Enter the code . . . .\"\n",
                  "a label that ends its block is left as it is");
  }
  {
    // A list item counts its marker apart, and a heading stays a heading.
    FormPage page;
    page.block(option_with_note(4), docv1::DOC_ITEM_LABEL_LIST_ITEM);
    page.block(option_with_note(4), docv1::DOC_ITEM_LABEL_SECTION_HEADER);
    page.field(kTextField, "code", {417.6, 192, 446.4, 203});
    const std::string before = page.document.SerializeAsString();
    cut(&page);
    require(page.document.SerializeAsString() == before,
            "a list item and a heading are left whole");
  }
}

void verify_the_fields_of_a_line_are_named_by_its_label_alone() {
  // An option with an entry at the end of its leader and a note under it,
  // then an option with a blank right after its label, under the note.
  FormPage page;
  page.block(option_with_note(4), kOption);
  page.field(kCheckBox, "llc", {73, 193.5, 81, 201.5});
  page.field(kTextField, "code", {417.6, 192, 446.4, 203});
  page.block({{"Other", {86, 232, 106, 238}}, {"(specify)", {109, 232, 139, 238}}}, kOption);
  page.field(kCheckBox, "other", {73, 230, 81, 238});
  page.field(kTextField, "which", {143, 228, 446.4, 240});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {page.widgets}, "grpc-pdfium", &page.document, 10.0);

  require(warnings.empty(), "the page folds without a warning");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=llc kind=check_box\n"
                "    field_key \"LLC. Enter the code . . . .\"\n"
                "    checkbox_unselected \"\"\n"
                "  field name=code kind=text\n"
                "    field_key \"LLC. Enter the code . . . .\"\n"
                "    field_value \"\"\n"
                "text \"Note: Check the box above.\"\n"
                "field_region\n"
                "  field name=other kind=check_box\n"
                "    field_key \"Other (specify)\"\n"
                "    checkbox_unselected \"\"\n"
                "  field name=which kind=text\n"
                "    field_key \"Other (specify)\"\n"
                "    field_value \"\"\n",
                "the check box and the entry of the first line share its label, the note stays "
                "a text of the body, and the blank after the second option is its entry");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "form-leader-ends-test", "a label ends where its dot leader reaches a field",
      {verify_a_block_is_cut_where_its_leader_reaches_a_field,
       verify_a_block_stays_whole_without_a_leader_to_a_field,
       verify_the_fields_of_a_line_are_named_by_its_label_alone});
}
